# AGENTS.md — OpenRGB2

[![CI](https://github.com/danlil240/openRGB2/actions/workflows/ci.yml/badge.svg)](https://github.com/danlil240/openRGB2/actions/workflows/ci.yml)

Windows RGB application with uploaded animation playback and live-effects
modes for Lian Li SL Wireless fans, driven through the wireless-enabled
OpenRGB backend. See `IMPLEMENTATION_PLAN.md` for the full spec and
milestones.

## Layout

| Path | Contents |
| --- | --- |
| `vendor/OpenRGB/` | Wireless-enabled OpenRGB backend (imported working-tree state of the `lianli-wireless` fork; provenance in `vendor/provenance/`) |
| `src/core/` | Qt-free scene/effects/resolver core (imported Desktop Lighting Studio core) |
| `src/engine/` | Qt-free lighting engine: scene worker, delivery pipeline, device mapping, `openrgb2-engine` process |
| `src/backends/openrgb/` | Qt-free OpenRGB SDK v4 client (loopback TCP to the pinned backend) |
| `src/ipc/` | Versioned/bounded local IPC: restricted named pipes (command + read-only diagnostics), JSON framing — contract in `docs/ipc-protocol.md` |
| `src/platform/windows/` | Qt-free Win32 platform pieces: display/system power monitor (message-only window feeding `PowerLifecycle` events) |
| `src/ui/` | The `openrgb2-ui` Qt Quick process: entry point + the C++/QML IPC client bridge (`EngineWireClient` Qt-free wire session, `EngineBridge` QObject for QML) |
| `ui/` | The `OpenRGB2.UI` QML module: `theme/` design tokens, `components/` reusable controls, `pages/` the five views (Dashboard, Lighting, Layout, Devices, Settings), `Main.qml` shell |
| `tests/ui/` | UI suites (CTest label `ui`): wire-client codec tests over an in-process pipe, bridge reconnect/backoff, headless QML smoke loads |
| `tests/core/` | Qt-free offline regression suites (CTest label `core`) |
| `tests/backend/` | Offline Lian Li wireless protocol harness (CTest label `backend`) |
| `tests/engine/` | Qt-free engine + IPC suites (CTest label `engine`) |
| `tests/sdk/` | SDK-client suites over an in-process fake backend (CTest label `sdk`) |
| `tools/bench/` | Milestone 1 benchmark producer (`lianli_bench`); physical runs are opt-in, wire layer is offline-tested |
| `docs/` | Hardware profile (`hardware/daniel-pc.md`) and benchmark reports (`benchmarks/baseline.md`); open audit backlog in `audit-2026-11-28-open-findings.md` — read it before picking up new work |
| `profiles/` | Committed topology profiles (no unique IDs); `profiles/local/` is gitignored user state |

## Toolchain (pinned)

- Qt 6.8.3 at `C:\Qt\6.8.3\msvc2022_64`, jom at `C:\Qt\jom`
- MSVC 2022 BuildTools (`C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools`)
- CMake via the VS-bundled binary (`.../BuildTools/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/`); `cmake`/`ctest` are not on PATH in Git Bash

## Commands

```bash
# Configure + build + test (offline, no hardware, no elevation)
CM="/c/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
"$CM" -S . -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH=C:/Qt/6.8.3/msvc2022_64
"$CM" --build build --config Release
"$CM" -E chdir build ctest -C Release --output-on-failure   # or use ctest.exe path

# Presets (CMakePresets.json): default = the configure above (build/);
# w4 = first-party targets at /W4 /permissive- (build-w4/, no /WX);
# asan = AddressSanitizer, Qt-free, RelWithDebInfo (build-asan/)
"$CM" --preset asan && "$CM" --build --preset asan
"$(dirname "$CM")/ctest.exe" --preset asan     # from the repo root (presets resolve there)

# Backend only (its own qmake recipe, in-tree; does not touch installed OpenRGB)
cd vendor/OpenRGB && cmd //c "scripts\\build-windows.bat 6.8.3 2022 64"
```

## CI

`.github/workflows/ci.yml` (HYG-1, report-only): every push/PR builds Release on a hosted `windows-2022` runner and runs CTest labels `core|engine|sdk|backend` and `ui` (offscreen); nightly/manual runs add the qmake backend, label `packaging` and an unsigned `stage-release.ps1`.

## Releases

`powershell -File scripts\release.ps1 X.Y.Z` (on a clean, pushed `main`) bumps `project(VERSION)`, commits `release: vX.Y.Z`, tags and pushes. `.github/workflows/release.yml` then builds, runs CTest, stages, zips `OpenRGB2-X.Y.Z-win64.zip` and publishes the GitHub Release (unsigned). Installed apps see it through `UpdateController` (`src/ui/UpdateController.*`, Settings → Updates) and install it via `scripts\apply-update.ps1`. The version shown in the app is `OPENRGB2_VERSION` (= `PROJECT_VERSION`). A non-elevated UI honours `OPENRGB2_UPDATE_API=<url>` (e.g. a `file:///` feed) for testing the flow; an elevated one ignores it.

## QA automation harness

`openrgb2-ui --qa [port]` (or `OPENRGB2_QA=1` + `OPENRGB2_QA_PORT`)
opens a loopback-only JSON-lines socket (`127.0.0.1:5583` default)
exposing the live QML tree for scripted QA (refused — with a stderr
line — when the UI is elevated or launched `--managed`) — see
`src/ui/QaServer.h` for the op catalogue (`ping`, `state`, `tree`,
`find`, `click`, `set`, `get`, `geom`, `type`, `key`, `scroll`,
`shot`, `wait`, `eval`). Every request must carry the per-launch
token, printed to stderr and written to
`%LOCALAPPDATA%\OpenRGB2\qa\qa-<port>.token`; a bad token or a
malformed line closes the connection. `shot` writes `.png` files
under `$OPENRGB2_QA_OUTDIR` (default `%TEMP%\openrgb2-qa`).
`tools/qa/qa.py` is the CLI driver and reads the token file itself
(or `--token` / `OPENRGB2_QA_TOKEN`):
`qa.py click navLighting`, `qa.py shot out.png`, `qa.py tree`.
Selectors: `objectName`, `text:`, `type:`, `path:`, or a JSON
object. `tools/engine_ctl` covers the engine pipe — the QA socket
is UI-only. Regression coverage: `ui_qa_harness_test` (CTest
label `ui`).

## Rules

- Never modify `C:\Users\daniel\tools\openrgb-unified` — it is the preserved
  source of record for deferred components (output adapters, plugin/UI code,
  platform reactive inputs). Copy from it; never reset or clean it.
- Physical hardware benchmarks are opt-in and separate from CTest.
- Tests must run as ordinary executables (CTest); no Smart App Control
  per-path workarounds (see `vendor/provenance/MANIFEST.md`).
- Core tests resolve preset/fixture paths via the `DLS_EFFECT_DIR` /
  `DLS_PRESET_DIR` env vars set in `tests/core/CMakeLists.txt`.
