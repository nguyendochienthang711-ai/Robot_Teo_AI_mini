"""
Lightweight loopback WebSocket client for the Rust `teo-hw-gateway` sidecar (`ws://127.0.0.1:8765`).

Design goals:
- Zero new pip dependencies (pure Python stdlib RFC6455 framing over loopback TCP).
- Graceful fallback: returns `None` immediately when the sidecar is not running so
  `tools/system.py` and `teo_harness.py` seamlessly fall back to direct Python UDP.
- Fast negative cache (`_NEGATIVE_PROBE_TTL_SEC`) so offline unit tests incur no delay.
- Optional sidecar auto-spawn when `TEO_AUTO_SPAWN_GATEWAY=1` is set.
"""

from __future__ import annotations

import base64
import hashlib
import json
import logging
import os
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

log = logging.getLogger("teo.gateway_client")

_BASE_DIR = Path(__file__).resolve().parent
_DEFAULT_WS_HOST = "127.0.0.1"
_DEFAULT_WS_PORT = 8765
_WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
_NEGATIVE_PROBE_TTL_SEC = 5.0

_state_lock = threading.Lock()
_last_failed_probe_at: float = 0.0
_spawned_proc: subprocess.Popen[bytes] | None = None


def _resolve_ws_addr() -> tuple[str, int]:
    raw = os.getenv("TEO_GW_WS_ADDR", f"{_DEFAULT_WS_HOST}:{_DEFAULT_WS_PORT}").strip()
    if ":" in raw:
        host, port_s = raw.rsplit(":", 1)
        try:
            return host.strip() or _DEFAULT_WS_HOST, int(port_s)
        except ValueError:
            pass
    return _DEFAULT_WS_HOST, _DEFAULT_WS_PORT


def _find_gateway_binary() -> Path | None:
    exe_name = "teo-hw-gateway.exe" if sys.platform == "win32" else "teo-hw-gateway"
    candidates = [
        _BASE_DIR / "rust_core" / "target" / "release" / exe_name,
        _BASE_DIR / "rust_core" / "target" / "debug" / exe_name,
    ]
    for cand in candidates:
        if cand.is_file():
            return cand
    return None


def reset_probe_cache() -> None:
    """Clear negative availability cache (primarily for tests)."""
    global _last_failed_probe_at
    with _state_lock:
        _last_failed_probe_at = 0.0


def is_gateway_available(timeout: float = 0.05) -> bool:
    """Quickly probe whether the loopback Rust gateway TCP port is listening."""
    global _last_failed_probe_at
    now = time.monotonic()
    with _state_lock:
        if _last_failed_probe_at and (now - _last_failed_probe_at) < _NEGATIVE_PROBE_TTL_SEC:
            return False

    host, port = _resolve_ws_addr()
    try:
        with socket.create_connection((host, port), timeout=timeout):
            with _state_lock:
                _last_failed_probe_at = 0.0
            return True
    except OSError:
        with _state_lock:
            _last_failed_probe_at = time.monotonic()
        return False


def ensure_gateway_started(auto_spawn: bool | None = None, wait_sec: float = 1.5) -> bool:
    """Ensure `teo-hw-gateway` is reachable, optionally spawning the compiled sidecar."""
    if is_gateway_available():
        return True

    should_spawn = (
        auto_spawn
        if auto_spawn is not None
        else os.getenv("TEO_AUTO_SPAWN_GATEWAY", "").strip() == "1"
    )
    if not should_spawn:
        return False

    binary = _find_gateway_binary()
    if binary is None:
        log.debug("Auto-spawn requested but teo-hw-gateway binary not found")
        return False

    global _spawned_proc
    with _state_lock:
        if _spawned_proc is None or _spawned_proc.poll() is not None:
            creationflags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
            try:
                _spawned_proc = subprocess.Popen(
                    [str(binary)],
                    cwd=str(_BASE_DIR),
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    creationflags=creationflags,
                )
            except OSError as err:
                log.warning("Failed to spawn teo-hw-gateway: %s", err)
                return False

    deadline = time.monotonic() + max(0.2, wait_sec)
    while time.monotonic() < deadline:
        reset_probe_cache()
        if is_gateway_available(timeout=0.05):
            return True
        time.sleep(0.05)
    return False


def shutdown_spawned_gateway() -> None:
    """Terminate an auto-spawned gateway child process if still running."""
    global _spawned_proc
    with _state_lock:
        if _spawned_proc is not None and _spawned_proc.poll() is None:
            try:
                _spawned_proc.terminate()
                _spawned_proc.wait(timeout=1.5)
            except Exception:
                try:
                    _spawned_proc.kill()
                except Exception:
                    pass
        _spawned_proc = None


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < n:
        part = sock.recv(n - len(chunks))
        if not part:
            raise ConnectionError("WebSocket closed mid-frame")
        chunks.extend(part)
    return bytes(chunks)


def _ws_send_text(sock: socket.socket, text: str) -> None:
    payload = text.encode("utf-8")
    mask_key = os.urandom(4)
    header = bytearray([0x81])  # FIN=1, opcode=1 (text)
    length = len(payload)
    if length < 126:
        header.append(0x80 | length)
    elif length < 65536:
        header.append(0x80 | 126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(0x80 | 127)
        header.extend(struct.pack("!Q", length))
    header.extend(mask_key)
    masked = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    sock.sendall(bytes(header) + masked)


def _ws_recv_text(sock: socket.socket) -> str | None:
    while True:
        b1, b2 = _recv_exact(sock, 2)
        opcode = b1 & 0x0F
        masked = (b2 & 0x80) != 0
        length = b2 & 0x7F
        if length == 126:
            (length,) = struct.unpack("!H", _recv_exact(sock, 2))
        elif length == 127:
            (length,) = struct.unpack("!Q", _recv_exact(sock, 8))
        mask_key = _recv_exact(sock, 4) if masked else b""
        data = _recv_exact(sock, length) if length else b""
        if masked:
            data = bytes(b ^ mask_key[i % 4] for i, b in enumerate(data))
        if opcode == 0x8:  # close
            return None
        if opcode == 0x9:  # ping -> pong
            pong = bytearray([0x8A, 0x80 | min(len(data), 125)])
            mk = os.urandom(4)
            pong.extend(mk)
            pong.extend(bytes(b ^ mk[i % 4] for i, b in enumerate(data[:125])))
            sock.sendall(bytes(pong))
            continue
        if opcode == 0xA:  # pong
            continue
        if opcode == 0x1:  # text
            return data.decode("utf-8", errors="replace")


def _ws_roundtrip(
    cmd: dict[str, Any],
    timeout: float = 0.4,
    expect_type: str | None = None,
) -> dict[str, Any] | None:
    """
    Send one JSON-RPC command over loopback WebSocket and wait for the matching reply.
    Returns `None` if gateway is unreachable so callers can cleanly fall back to Python UDP.
    """
    if not ensure_gateway_started():
        return None

    host, port = _resolve_ws_addr()
    sock: socket.socket | None = None
    try:
        sock = socket.create_connection((host, port), timeout=timeout)
        sock.settimeout(timeout)

        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET / HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        sock.sendall(req.encode("ascii"))

        buf = bytearray()
        while b"\r\n\r\n" not in buf:
            chunk = sock.recv(1024)
            if not chunk:
                return None
            buf.extend(chunk)
        header_raw = bytes(buf).split(b"\r\n\r\n", 1)[0].decode("ascii", errors="ignore")
        expected_accept = base64.b64encode(
            hashlib.sha1((key + _WS_GUID).encode("ascii")).digest()
        ).decode("ascii")
        if "101" not in header_raw.splitlines()[0] or expected_accept not in header_raw:
            return None

        _ws_send_text(sock, json.dumps(cmd, separators=(",", ":")))

        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            raw_msg = _ws_recv_text(sock)
            if raw_msg is None:
                return None
            parsed = json.loads(raw_msg)
            if not isinstance(parsed, dict):
                continue
            msg_type = parsed.get("type")
            if expect_type is None or msg_type in (expect_type, "error"):
                return parsed
        return None
    except (OSError, ValueError, ConnectionError) as err:
        log.debug("Gateway WS roundtrip unavailable (%s); using fallback", err)
        return None
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass


def send_motion_bundle(
    motion: str,
    duration: float = 3.0,
    bpm: int = 120,
    target: str = "sim",
    timeout: float = 0.4,
) -> bool | None:
    """
    Dispatch a motion bundle via `teo-hw-gateway`.
    Returns `True`/`False` when gateway handled it, or `None` when gateway is offline.
    """
    resp = _ws_roundtrip(
        {
            "type": "motion_bundle",
            "name": motion,
            "duration": float(duration),
            "bpm": int(bpm),
            "target": target,
        },
        timeout=timeout,
        expect_type="ack",
    )
    if resp is None:
        return None
    return bool(resp.get("ok", False))


def send_cmd_vel(
    vx: float,
    vy: float,
    omega: float,
    duration_ms: int = 400,
    target: str = "sim",
    timeout: float = 0.2,
) -> bool | None:
    """Send direct Kiwi Drive velocity command through `teo-hw-gateway`."""
    if not ensure_gateway_started():
        return None
    host, port = _resolve_ws_addr()
    sock: socket.socket | None = None
    try:
        sock = socket.create_connection((host, port), timeout=timeout)
        sock.settimeout(timeout)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET / HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        sock.sendall(req.encode("ascii"))
        buf = bytearray()
        while b"\r\n\r\n" not in buf:
            chunk = sock.recv(1024)
            if not chunk:
                return None
            buf.extend(chunk)
        _ws_send_text(
            sock,
            json.dumps(
                {
                    "type": "cmd_vel",
                    "vx": float(vx),
                    "vy": float(vy),
                    "omega": float(omega),
                    "duration_ms": int(duration_ms),
                    "target": target,
                },
                separators=(",", ":"),
            ),
        )
        return True
    except OSError:
        return None
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass


def send_state_sync(state_fields: dict[str, Any], target: str = "sim", timeout: float = 0.25) -> bool | None:
    """Forward ST7789 state_sync update through `teo-hw-gateway` when active."""
    cmd = {
        "type": "state_sync",
        "state": state_fields.get("state", "IDLE"),
        "eye_mood": state_fields.get("eye_mood"),
        "eye_rgba": state_fields.get("eye_rgba"),
        "arm_pose": state_fields.get("arm_pose"),
        "wheel_locked": bool(state_fields.get("wheel_locked", False)),
        "target": target,
    }
    resp = _ws_roundtrip(cmd, timeout=timeout, expect_type="ack")
    if resp is None:
        return None
    return bool(resp.get("ok", False))


def capture_frame(req_id: str = "cap_001", res: str = "vga", timeout: float = 2.0) -> dict[str, Any] | None:
    """Request an on-demand ESP32-CAM JPEG frame decoded & verified via Rust `zune-jpeg`."""
    return _ws_roundtrip(
        {"type": "capture_frame", "req_id": req_id, "res": res},
        timeout=timeout,
        expect_type="capture_result",
    )
