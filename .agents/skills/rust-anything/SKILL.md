---
name: rust-anything
description: >-
  Tailored Rust migration & verification skill for Robot AI "Tèo" (teo_sim_AI).
  Supports spec-first Rust sidecar binaries (new-app.md) and PyO3 Python-to-Rust
  porting/parity gating (languages/python.md) via the rust-anything CLI.
---

# Rust Anything for Robot AI "Tèo" (`teo_sim_AI`)

Use this skill when building or porting performance-critical / real-time components of
`teo_sim_AI` in `rust_core/` (`teo-hw-gateway`, `teo-audio-daemon`, `teo-fast-core`) while
keeping Python's intelligence tier (`brain.py`, `tools/schemas.py`, `teo_sim_runner.py`) intact.

## Workspace Scope & Invariants (`AGENTS.md`)

- **Cargo Workspace:** `rust_core/` (`teo-hw-gateway`, `teo-audio-daemon`, `teo-fast-core`).
- **Python Environment:** `C:\Users\nguye\miniconda3\envs\teo\python.exe`.
- **CLI Only:** Use the `rust-anything` CLI directly (no MCP registration required to keep tool context light).
- **Hard Invariants:**
  - Never change `config.SYSTEM_PROMPT` or exceed 14 active tool schemas in `tools/schemas.py`.
  - Keep MuJoCo `teo_walle.xml` on `integrator="implicitfast"` (`damping="0.005"`, `kv="0.05"`).
  - Never commit secrets or `.env` values; shared secret reads `TEO_WIFI_SECRET` (fallback `TEO_SHARED_SECRET`).

## Reference Guides Kept in This Skill

- **New Rust Sidecar Binaries (`teo-hw-gateway`, `teo-audio-daemon`):** Read [new-app.md](new-app.md) for spec-first binary development, `spec check`, `fmt`, `clippy -D warnings`, `cargo test`, `unsafe` audit, and stub checks.
- **Python → Rust PyO3 Ports (`teo-fast-core`):** Read [languages/python.md](languages/python.md) BEFORE writing PyO3 bindings (covers `None`, arbitrary-precision `int` / `Num`, floor division/modulo, banker's rounding, lone surrogates, `str.isalpha`, and `pytest`/`unittest` recording).

## Workflow 1: Porting a Hot Python Function/Module (`teo-fast-core`)

`rust-anything` gives ground truth by recording the Python unit and replaying every case against the Rust port (`gate` passes only when `fmt`, `clippy`, `cargo test`, `unsafe` audit, stub check, and 100% parity match pass):

```powershell
# 1. Profile & inspect candidates on the target Python script/workload
rust-anything profile -- C:\Users\nguye\miniconda3\envs\teo\python.exe <script.py>
rust-anything analyze . --lang python

# 2. Or run end-to-end steps 0..5 for the hottest portable function
rust-anything go -- C:\Users\nguye\miniconda3\envs\teo\python.exe <script.py>

# 3. Manual step-by-step flow
rust-anything bridge <target_file.py> --fn <function_name> --lang python
rust-anything record <crate> --from-tests -- C:\Users\nguye\miniconda3\envs\teo\python.exe -m unittest test_tools.py
# Implement port in src/port.rs, then verify:
rust-anything build <crate>
rust-anything diff <crate>
rust-anything bench <crate>
rust-anything gate <crate>
```

### Rules for Porting & Gating

- **Before writing Rust for Python:** Read [languages/python.md](languages/python.md).
- **Never loosen a verdict** (`--accept-known-diffs`, `--float-tolerance`, `--accept-dropped`, etc.) without explicit user approval.
- **Never swallow errors with `unwrap()`/`expect()`/`panic!()`** where Python raises an exception — return `Err("ValueError: ...")` or the Python exception path.
- **Shadow / Enable safely:** Use `rust-anything shadow <crate>` (`RUST_ANYTHING_MODE=shadow|new|old`) to validate parity before asking the user to run `rust-anything enable <crate>`.

## Workflow 2: New Spec-First Rust Binary (`teo-hw-gateway`, `teo-audio-daemon`)

Read [new-app.md](new-app.md). When writing sidecar binaries inside `rust_core/`:
- Keep every binary runnable with `--help` and non-blocking loopback/graceful fallback for Python callers.
- Enforce `cargo fmt --all -- --check`, `cargo clippy --workspace --all-targets -- -D warnings`, and `cargo test --workspace` as mandatory quality gates.
- After any Rust/Python integration change, run the full Python regression & harness gates:
  ```powershell
  C:\Users\nguye\miniconda3\envs\teo\python.exe -m unittest test_tools.py test_sim_integration.py test_agent_harness.py
  C:\Users\nguye\miniconda3\envs\teo\python.exe teo_harness.py
  ```
