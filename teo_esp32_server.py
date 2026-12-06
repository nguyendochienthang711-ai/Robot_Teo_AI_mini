"""
ESP32-S3 Hardware Wi-Fi Bridge & Live AI Agent Server for Robot "Teo".

Runs an async binary-framed TCP server (default port 8766) connecting the real
ESP32-S3 hardware node (INMP441 mic, MAX98357A speaker, ST7789 LCD, TTP223 touch,
HLK-LD2410C radar, 3x TCRT5000 IR cliff sensors) directly to Teo's DeepSeek brain,
Piper VITS offline TTS, PriorityAudioBus, HITL guardrails, and State Machine.
"""

from __future__ import annotations

import argparse
import asyncio
import contextlib
import io
import json
import logging
import socket
import struct
import sys
import threading
import time
import wave
from pathlib import Path
from typing import Any

import aiohttp
import numpy as np
import pygame

import audio_io
import config
from brain import stop_speaking, stream_llm_and_speak
from config import DEEPSEEK_API_KEY, LOGS_DIR, MODEL_NAME, SAMPLE_RATE
from teo_harness import build_dynamic_user_message, state_machine
from tools.guardrails import get_pending_action, trigger_touch_confirm
from tools.secretary import restore_timers

log = logging.getLogger("teo.esp32_server")

# Binary framing opcodes: [1-byte type][4-byte big-endian uint32 length][payload]
MSG_AUDIO_IN = 0x01
MSG_EVENT_JSON = 0x02

MSG_STATE_JSON = 0x11
MSG_TTS_PCM = 0x12
MSG_TTS_END = 0x13
MSG_AUDIO_STOP = 0x14
MSG_PONG = 0x15
MSG_CONFIG_JSON = 0x16

FRAME_HEADER_FMT = "!BI"
FRAME_HEADER_SIZE = struct.calcsize(FRAME_HEADER_FMT)
MAX_FRAME_BYTES = 256 * 1024

PCM_CHUNK_BYTES = 2048  # 64 ms @ 16kHz 16-bit mono
PCM_BYTES_PER_SEC = SAMPLE_RATE * 2  # 32,000 B/s
PREBUFFER_CHUNKS = 5  # ~320 ms pre-buffer for ESP32 PSRAM ring buffer

# Server-side Auto-VAD tuning for INMP441 16kHz mono stream
VAD_IGNORE_INITIAL_SEC = 0.12
VAD_CALIBRATION_SEC = 0.40
VAD_SILENCE_HANG_SEC = 1.35
VAD_INITIAL_TIMEOUT_SEC = 6.0
VAD_MAX_RECORD_SEC = 18.0


def encode_frame(msg_type: int, payload: bytes = b"") -> bytes:
    """Encode a length-prefixed binary protocol frame."""
    return struct.pack(FRAME_HEADER_FMT, msg_type, len(payload)) + payload


async def read_frame(reader: asyncio.StreamReader) -> tuple[int, bytes] | None:
    """Read a single length-prefixed frame from the asyncio stream; return None on EOF."""
    try:
        header = await reader.readexactly(FRAME_HEADER_SIZE)
    except asyncio.IncompleteReadError:
        return None
    msg_type, length = struct.unpack(FRAME_HEADER_FMT, header)
    if length > MAX_FRAME_BYTES:
        raise ValueError(f"Incoming frame too large: {length} bytes")
    if length == 0:
        return msg_type, b""
    payload = await reader.readexactly(length)
    return msg_type, payload


def get_lan_ip() -> str:
    """Best-effort detection of the laptop's local LAN IPv4 address."""
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.168.1.1", 80))
            ip = s.getsockname()[0]
            if ip and not ip.startswith("127."):
                return ip
    except OSError:
        pass
    try:
        ip = socket.gethostbyname(socket.gethostname())
        if ip and not ip.startswith("127."):
            return ip
    except OSError:
        pass
    return "127.0.0.1"


def _resample_float_mono(samples: np.ndarray, src_rate: int, dst_rate: int) -> np.ndarray:
    """Resample 1-D float32 mono samples cleanly using linear interpolation."""
    if src_rate <= 0 or len(samples) == 0 or src_rate == dst_rate:
        return samples
    dst_len = max(1, int(round(len(samples) * (float(dst_rate) / float(src_rate)))))
    x_old = np.linspace(0.0, 1.0, num=len(samples), endpoint=False)
    x_new = np.linspace(0.0, 1.0, num=dst_len, endpoint=False)
    return np.interp(x_new, x_old, samples).astype(np.float32)


def _apply_anti_pop_ramp(arr: np.ndarray, ramp_samples: int = 128) -> np.ndarray:
    """Apply an 8ms linear fade-in/fade-out at 16kHz to eliminate click/pop artifacts."""
    if len(arr) >= ramp_samples * 2:
        arr = arr.copy()
        arr[:ramp_samples] *= np.linspace(0.0, 1.0, ramp_samples, dtype=np.float32)
        arr[-ramp_samples:] *= np.linspace(1.0, 0.0, ramp_samples, dtype=np.float32)
    return arr


def convert_audio_bytes_to_pcm16k(audio_bytes: bytes) -> bytes:
    """
    Convert Piper WAV (or fallback pygame-decodable MP3/OGG) bytes into
    16kHz 16-bit signed little-endian mono PCM bytes for ESP32 MAX98357A.
    """
    if not audio_bytes:
        return b""

    if audio_bytes[:4] == b"RIFF":
        try:
            with wave.open(io.BytesIO(audio_bytes), "rb") as wf:
                nch = wf.getnchannels()
                sw = wf.getsampwidth()
                rate = wf.getframerate()
                raw = wf.readframes(wf.getnframes())
            if not raw:
                return b""
            if sw == 2:
                arr = np.frombuffer(raw, dtype="<i2").astype(np.float32)
            elif sw == 1:
                arr = (np.frombuffer(raw, dtype=np.uint8).astype(np.float32) - 128.0) * 256.0
            elif sw == 4:
                arr = (np.frombuffer(raw, dtype="<i4").astype(np.float32)) / 65536.0
            else:
                return b""

            if nch > 1:
                usable = (len(arr) // nch) * nch
                arr = arr[:usable].reshape(-1, nch).mean(axis=1)

            arr = _resample_float_mono(arr, rate, SAMPLE_RATE)
            arr = _apply_anti_pop_ramp(arr, 128)
            return np.clip(np.rint(arr), -32767, 32767).astype("<i2").tobytes()
        except Exception as e:
            log.warning("WAV to PCM16k conversion failed: %s", e)
            return b""

    # Fallback for MP3/non-WAV payloads (e.g. GoogleTTS fallback): try pygame mixer decode
    try:
        if audio_io.ensure_mixer_init():
            init_info = pygame.mixer.get_init()
            if init_info:
                mix_rate, mix_fmt, _ = init_info
                snd = pygame.mixer.Sound(io.BytesIO(audio_bytes))
                arr = pygame.sndarray.array(snd).astype(np.float32)
                if arr.ndim > 1:
                    arr = arr.mean(axis=1)
                if abs(mix_fmt) == 8:
                    arr *= 256.0
                arr = _resample_float_mono(arr, int(mix_rate), SAMPLE_RATE)
                arr = _apply_anti_pop_ramp(arr, 128)
                return np.clip(np.rint(arr), -32767, 32767).astype("<i2").tobytes()
    except Exception as e:
        log.warning("Fallback audio decode failed: %s", e)
    return b""


def generate_test_tone_wav() -> bytes:
    """Generate a loud, unmistakable 4-note 16kHz mono WAV chime for speaker hardware tests."""
    notes_hz = (523.25, 659.25, 783.99, 1046.50)
    note_dur = 0.45
    samples_per_note = int(SAMPLE_RATE * note_dur)
    fade_samples = int(SAMPLE_RATE * 0.02)
    t = np.arange(samples_per_note, dtype=np.float32) / float(SAMPLE_RATE)

    env = np.ones(samples_per_note, dtype=np.float32)
    if fade_samples > 0:
        env[:fade_samples] = np.linspace(0.0, 1.0, fade_samples, dtype=np.float32)
        env[-fade_samples:] = np.linspace(1.0, 0.0, fade_samples, dtype=np.float32)

    parts = [np.sin(2.0 * np.pi * f * t) * env * 26000.0 for f in notes_hz]
    pcm = np.clip(np.rint(np.concatenate(parts)), -32767, 32767).astype("<i2").tobytes()

    wav_io = io.BytesIO()
    with wave.open(wav_io, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(SAMPLE_RATE)
        wf.writeframes(pcm)
    return wav_io.getvalue()


class TeoEsp32Server:
    """Async TCP bridge + AI conversation orchestrator for the ESP32-S3 hardware node."""

    def __init__(self, host: str = "0.0.0.0", port: int = 8766) -> None:
        self.host = host
        self.port = port
        self._loop: asyncio.AbstractEventLoop | None = None
        self._server: asyncio.AbstractServer | None = None
        self._http_session: aiohttp.ClientSession | None = None

        self._writer: asyncio.StreamWriter | None = None
        self._writer_addr: str = ""
        self._send_lock: asyncio.Lock | None = None
        self._conn_lock = threading.Lock()
        self._stop_event = asyncio.Event()

        self._turn_task: asyncio.Task[Any] | None = None
        self._vad_watchdog_task: asyncio.Task[Any] | None = None

        # Active INMP441 recording / VAD buffer
        self._recording = False
        self._pcm_chunks: list[bytes] = []
        self._rec_start_ts = 0.0
        self._speech_detected = False
        self._last_speech_ts = 0.0
        self._noise_samples: list[float] = []
        self._noise_floor = 180.0
        self._onset_streak = 0

        self.last_telemetry: dict[str, Any] = {}
        self.last_hello: dict[str, Any] = {}

    @property
    def is_connected(self) -> bool:
        with self._conn_lock:
            return self._writer is not None and not self._writer.is_closing()

    def _on_state_change(self, new_state: str, entry: dict[str, Any]) -> None:
        """Forward TeoStateMachine state transitions to ESP32 ST7789 LCD."""
        loop = self._loop
        if not loop or loop.is_closed() or not self.is_connected:
            return
        payload = json.dumps(
            {
                "state": new_state,
                "eye_mood": entry.get("eye_mood", ""),
                "text": entry.get("detail", ""),
            },
            ensure_ascii=False,
        ).encode("utf-8")

        def _dispatch() -> None:
            asyncio.create_task(self.send_frame(MSG_STATE_JSON, payload))

        try:
            running_loop = asyncio.get_running_loop()
            if running_loop is loop:
                _dispatch()
                return
        except RuntimeError:
            pass
        loop.call_soon_threadsafe(_dispatch)

    async def send_frame(self, msg_type: int, payload: bytes = b"") -> bool:
        """Send a framed binary packet safely to the active ESP32-S3 writer."""
        writer = self._writer
        if writer is None or writer.is_closing():
            return False
        if self._send_lock is None:
            self._send_lock = asyncio.Lock()
        frame = encode_frame(msg_type, payload)
        async with self._send_lock:
            writer = self._writer
            if writer is None or writer.is_closing():
                return False
            try:
                writer.write(frame)
                await writer.drain()
                return True
            except OSError as e:
                log.warning("Failed sending frame 0x%02x: %s", msg_type, e)
                return False

    def _send_frame_from_thread(self, msg_type: int, payload: bytes = b"", wait: bool = True) -> bool:
        """Thread-safe wrapper for sending frames from AudioBus playback threads."""
        loop = self._loop
        if not loop or loop.is_closed() or not self.is_connected:
            return False
        fut = asyncio.run_coroutine_threadsafe(self.send_frame(msg_type, payload), loop)
        if not wait:
            return True
        try:
            return bool(fut.result(timeout=2.0))
        except Exception:
            return False

    def esp32_audio_sink(self, audio_bytes: bytes, abort_event: threading.Event | None = None) -> None:
        """
        External audio sink callback registered on `audio_io.set_external_audio_sink`.
        Streams 16kHz PCM chunks over TCP to the ESP32-S3 speaker with wall-clock pacing,
        falling back to local laptop speakers when the ESP32-S3 is offline.
        """
        if not self.is_connected:
            audio_io._play_pygame_bytes_sync(audio_bytes, abort_event)
            return

        pcm = convert_audio_bytes_to_pcm16k(audio_bytes)
        if not pcm:
            return

        chunks = [pcm[i : i + PCM_CHUNK_BYTES] for i in range(0, len(pcm), PCM_CHUNK_BYTES)]
        total_sent = 0
        t_start: float | None = None

        for idx, chunk in enumerate(chunks):
            if abort_event is not None and abort_event.is_set():
                self._send_frame_from_thread(MSG_AUDIO_STOP, b"", wait=False)
                return

            if not self._send_frame_from_thread(MSG_TTS_PCM, chunk, wait=True):
                return
            total_sent += len(chunk)

            if idx + 1 >= PREBUFFER_CHUNKS:
                if t_start is None:
                    t_start = time.monotonic()
                target_elapsed = max(0.0, (total_sent / PCM_BYTES_PER_SEC) - 0.26)
                while True:
                    if abort_event is not None and abort_event.is_set():
                        self._send_frame_from_thread(MSG_AUDIO_STOP, b"", wait=False)
                        return
                    remaining = (t_start + target_elapsed) - time.monotonic()
                    if remaining <= 0.0:
                        break
                    time.sleep(min(0.015, remaining))

        if abort_event is not None and abort_event.is_set():
            self._send_frame_from_thread(MSG_AUDIO_STOP, b"", wait=False)
            return

        self._send_frame_from_thread(MSG_TTS_END, b"", wait=True)

        # Allow remaining ~240ms ESP32 ring + DMA tail to drain cleanly unless interrupted
        tail_deadline = time.monotonic() + 0.24
        while time.monotonic() < tail_deadline:
            if abort_event is not None and abort_event.is_set():
                self._send_frame_from_thread(MSG_AUDIO_STOP, b"", wait=False)
                return
            time.sleep(0.015)

    def esp32_audio_stop(self) -> None:
        """Immediate barge-in audio stop callback for `audio_io.stop_audio_playback()`."""
        if self.is_connected:
            self._send_frame_from_thread(MSG_AUDIO_STOP, b"", wait=False)

    def _start_listening(self, source: str = "esp32_touch") -> None:
        """Reset mic buffer and switch state machine to LISTENING."""
        now = time.monotonic()
        self._recording = True
        self._pcm_chunks = []
        self._rec_start_ts = now
        self._speech_detected = False
        self._last_speech_ts = now
        self._noise_samples = []
        self._noise_floor = 180.0
        self._onset_streak = 0
        state_machine.set_state("LISTENING", detail=source)
        print("\n🎙️ [ESP32 INMP441 ĐANG NGHE... Sếp nói tự nhiên nhé!]")

    def _cancel_listening(self) -> None:
        self._recording = False
        self._pcm_chunks = []
        self._speech_detected = False
        self._onset_streak = 0

    def _finish_recording(self, reason: str) -> None:
        """Finalize captured PCM chunks and spawn ASR -> DeepSeek -> TTS turn."""
        if not self._recording:
            return
        self._recording = False
        chunks = self._pcm_chunks
        self._pcm_chunks = []
        speech_found = self._speech_detected
        self._speech_detected = False

        if not chunks:
            state_machine.set_state("IDLE", detail="esp32_mic_empty")
            print("⚠️ Chưa nhận được dữ liệu âm thanh từ ESP32-S3.")
            return

        if not speech_found and reason == "initial_silence_timeout":
            state_machine.set_state("IDLE", detail="esp32_silence_timeout")
            print("⚠️ Hết thời gian chờ nói (im lặng), Tèo quay về chờ lệnh.")
            return

        pcm_bytes = b"".join(chunks)
        arr = np.frombuffer(pcm_bytes, dtype="<i2").astype(np.float32)
        dur = len(arr) / float(SAMPLE_RATE)
        gain = 1.0
        peak = 0.0
        if len(arr) > 0:
            arr = arr - float(np.mean(arr))
            peak = float(np.max(np.abs(arr)))
            if peak > 200.0:
                gain = min(6.0, 24000.0 / peak)
                arr = arr * gain
            pcm_bytes = np.clip(np.rint(arr), -32767, 32767).astype("<i2").tobytes()
        print(f"🎙️ [Thu âm xong: {dur:.2f}s | peak={peak:.0f} -> gain={gain:.1f}x | reason={reason}]")

        wav_path = config.CACHE_DIR / "esp32_mic_input.wav"
        with wave.open(str(wav_path), "wb") as wf:
            wf.setnchannels(1)
            wf.setsampwidth(2)
            wf.setframerate(SAMPLE_RATE)
            wf.writeframes(pcm_bytes)

        self._launch_turn(self._run_voice_turn(wav_path))

    def _launch_turn(self, coro: Any) -> None:
        if self._turn_task and not self._turn_task.done():
            self._turn_task.cancel()
        self._turn_task = asyncio.create_task(coro)

    async def _run_voice_turn(self, wav_path: Path) -> None:
        try:
            state_machine.set_state("THINKING", detail="esp32_asr")
            from audio_io import speech_to_text

            user_text = await asyncio.to_thread(speech_to_text, str(wav_path))
            if not user_text:
                state_machine.set_state("IDLE", detail="asr_empty")
                return
            await self._run_text_turn(user_text)
        except asyncio.CancelledError:
            log.info("Voice turn cancelled (barge-in)")
        except Exception as e:
            state_machine.set_state("IDLE", detail="voice_turn_error")
            print(f"❌ Lỗi xử lý giọng nói: {e}")

    async def _run_text_turn(self, user_text: str) -> None:
        if not self._http_session:
            return
        try:
            now_str = time.strftime("%H:%M ngày %d/%m/%Y")
            user_msg = build_dynamic_user_message(user_text, now_str=now_str)
            await stream_llm_and_speak(self._http_session, user_message=user_msg)
        except asyncio.CancelledError:
            log.info("AI turn cancelled (barge-in)")
        except Exception as e:
            state_machine.set_state("IDLE", detail="turn_error")
            print(f"❌ Lỗi AI Agent: {e}")

    async def _handle_touch_event(self) -> None:
        """Handle TTP223B touch events: HITL confirm, barge-in, early VAD stop, or wake."""
        if get_pending_action() is not None or state_machine.state == "HITL_CONFIRM":
            self._cancel_listening()
            trigger_touch_confirm()
            print("🖐️ [TTP223B Chạm đầu] Xác nhận HITL -> Thực thi lệnh đang chờ!")
            self._launch_turn(self._run_text_turn("OK em"))
            return

        if self._turn_task and not self._turn_task.done():
            print("🖐️ [TTP223B Chạm đầu] Ngắt lời (Barge-in) -> Lắng nghe lượt mới!")
            stop_speaking()
            await self.send_frame(MSG_AUDIO_STOP, b"")
            self._turn_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._turn_task
            self._turn_task = None
            self._start_listening(source="esp32_barge_in")
            return

        if self._recording:
            print("🖐️ [TTP223B Chạm đầu] Dừng thu sớm -> Nhận diện ngay!")
            self._finish_recording(reason="touch_end")
            return

        self._start_listening(source="esp32_touch")

    def _handle_audio_chunk(self, payload: bytes) -> None:
        """Ingest 16kHz mono PCM chunks and run dual-threshold hysteresis Auto-VAD."""
        if not self._recording or not payload:
            return

        now = time.monotonic()
        self._pcm_chunks.append(payload)

        samples = np.frombuffer(payload, dtype="<i2").astype(np.float32)
        if len(samples) == 0:
            return
        rms = float(np.sqrt(np.mean(samples * samples)))

        elapsed = now - self._rec_start_ts
        if elapsed <= VAD_IGNORE_INITIAL_SEC:
            return

        if elapsed <= VAD_CALIBRATION_SEC:
            self._noise_samples.append(rms)
            p25 = float(np.percentile(self._noise_samples, 25))
            self._noise_floor = min(550.0, max(80.0, p25))

        start_thr = max(650.0, self._noise_floor * 2.4)
        keep_thr = max(420.0, self._noise_floor * 1.55)

        if not self._speech_detected:
            if rms > start_thr * 1.35:
                self._onset_streak += 2
            elif rms > start_thr:
                self._onset_streak += 1
            else:
                self._onset_streak = 0

            if self._onset_streak >= 2:
                self._speech_detected = True
                self._last_speech_ts = now
                print(
                    f"   🗣️ (Bắt được giọng nói | RMS={rms:.0f}, floor={self._noise_floor:.0f}, "
                    f"start={start_thr:.0f}, keep={keep_thr:.0f})"
                )
            elif elapsed >= VAD_INITIAL_TIMEOUT_SEC:
                self._finish_recording(reason="initial_silence_timeout")
                return
        else:
            if rms > keep_thr:
                self._last_speech_ts = now
            elif (now - self._last_speech_ts) >= VAD_SILENCE_HANG_SEC:
                self._finish_recording(reason="vad_end_of_speech")
                return

        if elapsed >= VAD_MAX_RECORD_SEC:
            self._finish_recording(reason="max_duration")

    async def _vad_watchdog_loop(self) -> None:
        """Safety watchdog ensuring initial silence/max timeouts fire even if UDP/TCP stalls."""
        try:
            while not self._stop_event.is_set():
                await asyncio.sleep(0.15)
                if not self._recording:
                    continue
                now = time.monotonic()
                elapsed = now - self._rec_start_ts
                if elapsed >= VAD_MAX_RECORD_SEC:
                    self._finish_recording(reason="max_duration")
                elif self._speech_detected and (now - self._last_speech_ts) >= VAD_SILENCE_HANG_SEC:
                    self._finish_recording(reason="vad_end_of_speech")
                elif not self._speech_detected and elapsed >= VAD_INITIAL_TIMEOUT_SEC:
                    self._finish_recording(reason="initial_silence_timeout")
        except asyncio.CancelledError:
            pass

    async def _handle_event_json(self, payload: bytes) -> None:
        try:
            evt = json.loads(payload.decode("utf-8"))
        except Exception:
            return
        if not isinstance(evt, dict):
            return
        kind = str(evt.get("event", "")).lower()
        if kind == "ping":
            await self.send_frame(MSG_PONG, b"")
        elif kind == "hello":
            self.last_hello = evt
            print(f"🤝 [ESP32-S3 Kết nối]: {json.dumps(evt, ensure_ascii=False)}")
            self._on_state_change(state_machine.state, {"detail": "connected"})
            await self.send_volume(getattr(config, "ROBOT_VOLUME", 45))
        elif kind == "telemetry":
            self.last_telemetry = evt
        elif kind == "touch":
            await self._handle_touch_event()

    async def _handle_client(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        peer = writer.get_extra_info("peername")
        peer_str = f"{peer[0]}:{peer[1]}" if isinstance(peer, tuple) else str(peer)
        print(f"\n🔌 [ESP32-S3 ĐÃ KẾT NỐI] từ {peer_str}")

        old_writer: asyncio.StreamWriter | None = None
        with self._conn_lock:
            old_writer = self._writer
            self._writer = writer
            self._writer_addr = peer_str
        if old_writer is not None and not old_writer.is_closing():
            old_writer.close()

        self._cancel_listening()
        state_machine.set_state("IDLE", detail="esp32_connected")

        try:
            while not self._stop_event.is_set():
                frame = await read_frame(reader)
                if frame is None:
                    break
                msg_type, payload = frame
                if msg_type == MSG_AUDIO_IN:
                    self._handle_audio_chunk(payload)
                elif msg_type == MSG_EVENT_JSON:
                    await self._handle_event_json(payload)
        except (ConnectionResetError, BrokenPipeError, OSError):
            pass
        except Exception as e:
            log.warning("Client handler error (%s): %s", peer_str, e)
        finally:
            should_reset = False
            with self._conn_lock:
                if self._writer is writer:
                    self._writer = None
                    self._writer_addr = ""
                    should_reset = True
            if should_reset:
                self._cancel_listening()
                print(f"\n🔌 [ESP32-S3 NGẮT KẾT NỐI] ({peer_str})")
            if not writer.is_closing():
                writer.close()
                with contextlib.suppress(Exception):
                    await writer.wait_closed()

    async def send_volume(self, percent: int) -> bool:
        """Push speaker volume percentage (0..100) to the ESP32-S3 via MSG_CONFIG_JSON."""
        clamped = max(0, min(100, int(percent)))
        payload = json.dumps({"volume": clamped}).encode("utf-8")
        return await self.send_frame(MSG_CONFIG_JSON, payload)

    def on_volume_changed(self, percent: int) -> None:
        """Thread-safe callback invoked by `audio_io.apply_volume_change`."""
        loop = self._loop
        if not loop or loop.is_closed() or not self.is_connected:
            return
        clamped = max(0, min(100, int(percent)))

        def _dispatch() -> None:
            asyncio.create_task(self.send_volume(clamped))

        try:
            running_loop = asyncio.get_running_loop()
            if running_loop is loop:
                _dispatch()
                return
        except RuntimeError:
            pass
        loop.call_soon_threadsafe(_dispatch)

    async def play_test_tone(self) -> bool:
        """Play a loud 4-note test chime through the connected ESP32-S3 speaker."""
        if not self.is_connected:
            print("⚠️ ESP32-S3 chưa kết nối Wi-Fi tới server này.")
            return False
        wav_bytes = generate_test_tone_wav()
        pcm_len = max(0, len(wav_bytes) - 44)
        dur_sec = pcm_len / float(PCM_BYTES_PER_SEC)
        print(f"🔊 [TEST LOA] Đang phát 4 nốt chuông Đô-Mi-Sol-Đố ({pcm_len} bytes | {dur_sec:.2f}s) ra ESP32-S3...")
        state_machine.set_state("SPEAKING", detail="speaker_test_tone")
        try:
            await asyncio.to_thread(self.esp32_audio_sink, wav_bytes, None)
        finally:
            state_machine.set_state("IDLE", detail="speaker_test_done")
        print("✅ [TEST LOA] Đã gửi xong toàn bộ âm thanh test.")
        return True

    async def _console_loop(self) -> None:
        """Allow parallel text commands, manual listen ('t'), speaker test ('b'), status ('s'), or quit ('q')."""
        while not self._stop_event.is_set():
            try:
                cmd = await asyncio.to_thread(
                    input, "👉 Nhập câu hỏi cho Tèo ('t'=nghe ESP32, 'b'=test loa, 'v <0-100>'=âm lượng, 's'=trạng thái, 'q'=thoát): "
                )
                cmd = cmd.strip()
            except (EOFError, KeyboardInterrupt):
                self._stop_event.set()
                break

            if not cmd:
                continue
            low = cmd.lower()
            if low == "q":
                self._stop_event.set()
                break
            if low == "b":
                await self.play_test_tone()
                continue
            if low.startswith("v ") or (low.startswith("v") and low[1:].strip().isdigit()):
                arg_str = low[1:].strip()
                try:
                    pct = int(arg_str)
                    from tools.system import tool_dieu_chinh_am_luong_teo

                    msg = tool_dieu_chinh_am_luong_teo({"thao_tac": "dat_muc", "muc_phan_tram": pct})
                    print(f"🔊 {msg}")
                except ValueError:
                    print("⚠️ Nhập kiểu 'v 40' (từ 0 đến 100).")
                continue
            if low == "s":
                vol_now = getattr(config, "ROBOT_VOLUME", 45)
                bat_pct = self.last_telemetry.get("bat_pct", -1)
                bat_v = self.last_telemetry.get("bat_v", 0.0)
                bat_txt = f"{bat_pct}% ({bat_v:.2f}V)" if isinstance(bat_pct, int) and bat_pct >= 0 else "chưa gắn cầu chia áp"
                print(
                    f"📊 Trạng thái: state={state_machine.state} | vol={vol_now}% | pin={bat_txt} | "
                    f"esp32_online={self.is_connected} ({self._writer_addr or 'none'}) | telemetry={self.last_telemetry}"
                )
                continue
            if low == "t":
                if not self.is_connected:
                    print("⚠️ ESP32-S3 chưa kết nối Wi-Fi tới server này.")
                    continue
                await self._handle_touch_event()
                continue

            stop_speaking()
            if self._turn_task and not self._turn_task.done():
                self._turn_task.cancel()
                with contextlib.suppress(asyncio.CancelledError, Exception):
                    await self._turn_task
            print(f"📝 [Sếp nhắn]: \"{cmd}\"")
            self._launch_turn(self._run_text_turn(cmd))

    async def serve(self, enable_console: bool = True, test_tone_once: bool = False) -> None:
        """Start the ESP32-S3 bridge TCP server and AI Agent loop."""
        self._loop = asyncio.get_running_loop()
        self._send_lock = asyncio.Lock()
        self._stop_event.clear()

        state_machine.add_listener(self._on_state_change)
        audio_io.set_external_audio_sink(self.esp32_audio_sink, self.esp32_audio_stop)
        audio_io.set_external_volume_callback(self.on_volume_changed)

        self._server = await asyncio.start_server(self._handle_client, self.host, self.port)
        self._vad_watchdog_task = asyncio.create_task(self._vad_watchdog_loop())
        lan_ip = get_lan_ip()

        print("=== TÈO ESP32-S3 HARDWARE WI-FI BRIDGE & AI AGENT SERVER ===")
        print(f"-> Não bộ: DeepSeek ({MODEL_NAME}) | Audio Output: ESP32 MAX98357A (16kHz PCM)")
        print(f"-> Server TCP đang lắng nghe tại: {lan_ip}:{self.port} (bind {self.host}:{self.port})")
        if test_tone_once:
            print("-> Chế độ TEST LOA: Đang chờ ESP32-S3 kết nối (tối đa 20s)...\n")
        else:
            print("-> Chạm cảm biến TTP223B trên ESP32 để nói / ngắt lời / xác nhận HITL.\n")

        async with aiohttp.ClientSession() as session:
            self._http_session = session
            console_task: asyncio.Task[Any] | None = None
            if test_tone_once:
                deadline = time.monotonic() + 20.0
                while not self.is_connected and time.monotonic() < deadline and not self._stop_event.is_set():
                    await asyncio.sleep(0.1)
                if self.is_connected:
                    await asyncio.sleep(0.3)
                    await self.play_test_tone()
                else:
                    print("⚠️ Hết 20s mà ESP32-S3 chưa kết nối tới cổng 8766.")
                self._stop_event.set()
            elif enable_console:
                console_task = asyncio.create_task(self._console_loop())

            try:
                await self._stop_event.wait()
            finally:
                stop_speaking()
                audio_io.set_external_audio_sink(None, None)
                audio_io.set_external_volume_callback(None)
                if self._vad_watchdog_task:
                    self._vad_watchdog_task.cancel()
                if console_task:
                    console_task.cancel()
                if self._turn_task and not self._turn_task.done():
                    self._turn_task.cancel()
                if self._server:
                    self._server.close()
                    with contextlib.suppress(Exception):
                        await self._server.wait_closed()
                self._http_session = None


def setup_logging() -> None:
    LOGS_DIR.mkdir(parents=True, exist_ok=True)
    root = logging.getLogger("teo")
    root.setLevel(logging.INFO)
    if not root.handlers:
        from logging.handlers import RotatingFileHandler

        handler = RotatingFileHandler(
            LOGS_DIR / "teo_esp32_server.log",
            maxBytes=1_000_000,
            backupCount=3,
            encoding="utf-8",
        )
        handler.setFormatter(logging.Formatter("%(asctime)s [%(levelname)s] %(name)s: %(message)s"))
        root.addHandler(handler)


def main() -> None:
    parser = argparse.ArgumentParser(description="Teo ESP32-S3 Wi-Fi Bridge Server")
    parser.add_argument("--host", default="0.0.0.0", help="Bind host (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8766, help="TCP port (default: 8766)")
    parser.add_argument("--test-tone", action="store_true", help="Wait for ESP32-S3, play 4-note test chime, and exit")
    args = parser.parse_args()

    setup_logging()
    if not args.test_tone:
        if not DEEPSEEK_API_KEY:
            print("❌ Lỗi: Chưa tìm thấy DEEPSEEK_API_KEY trong file .env!")
            sys.exit(1)
        restore_timers()
        threading.Thread(target=audio_io.warmup_piper_default, daemon=True).start()

    srv = TeoEsp32Server(host=args.host, port=args.port)
    try:
        asyncio.run(srv.serve(enable_console=(not args.test_tone), test_tone_once=args.test_tone))
    except KeyboardInterrupt:
        print("\nTèo chào sếp, đã tắt ESP32 Wi-Fi Server!")


if __name__ == "__main__":
    main()
