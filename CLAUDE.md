# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

Vibepollo is a standalone fork of Apollo/Sunshine — a self-hosted game-streaming host (Moonlight/Artemis compatible)
written in C++23 with a Vue 3 + TypeScript Web UI. It adds display-setting automation, WGC capture in service mode, a
bundled virtual display driver, browser-based WebRTC streaming, Playnite integration, and RTSS/NVIDIA control-panel
integration. Windows is the primary platform; Linux/macOS/FreeBSD paths are inherited from upstream Sunshine.

`architecture.md` at the repo root is the authoritative deep dive on the runtime architecture and the full WebRTC
pipeline (signaling → capture → encode → libwebrtc → browser). Read it before touching `src/webrtc_stream.cpp`,
`src/confighttp.cpp` WebRTC routes, or the browser client under `src_assets/common/assets/web/utils/webrtc/`.

## Build

The native build is CMake + Ninja. On Windows it is built in **MSYS2 UCRT64** (MinGW GCC), not MSVC — see
`docs/building.md` for the dependency list (`mingw-w64-ucrt-x86_64-{toolchain,cmake,onevpl,openssl,opus,MinHook,...}`).

```bash
cmake -B build -G Ninja -S .
cmake --build build --target all -j
```

Notable CMake options (`cmake/prep/options.cmake`):

- `SUNSHINE_ENABLE_WEBRTC=ON` — links the vendored libwebrtc wrapper. Windows only. Build libwebrtc first with
  `scripts/build_mingw_webrtc.ps1`; it caches to `%LOCALAPPDATA%\Vibepollo\deps\libwebrtc` and CMake picks it up from
  there without `-DWEBRTC_ROOT`.
- `BUILD_WERROR=ON` — what CI uses; build with it before claiming a change compiles cleanly.
- `BUILD_TESTS` is **force-set to OFF** by repository policy. The GoogleTest tree under `tests/` is not built by the
  normal build or by CI.
- `NPM=<path>` — CMake drives the Web UI build through npm; pass an explicit npm when the MSYS2 node is not wanted.

`.vscode/tasks.json` wires the local flow (`cmake: configure`, `cmake: build`) against a machine-specific MSYS2 path
(`D:/Software/MSYS2/ucrt64/bin`). Version metadata comes from the `BUILD_VERSION`/`BRANCH`/`COMMIT` env vars
(`cmake/prep/build_version.cmake`); a plain local build reports 0.0.0.

## Web UI

All frontend commands run from `src_assets/common/assets/web` (that is where `package.json` lives; the root
`vite.config.ts`/`vitest.config.ts`/`tsconfig.json` are duplicates kept for editor tooling).

```bash
cd src_assets/common/assets/web
npm ci
npm run build          # production bundle into build/assets/web
npm run dev            # debug build, watch mode
npm run lint           # eslint, --max-warnings 0
npm run typecheck      # vue-tsc --noEmit
npm run format         # prettier
npm run l10n:audit     # static localization audit (run in CI, --strict)
```

Frontend tests live in `tests/frontend/` but are executed from the web directory (its `vitest.config.ts` points
`include` back at the repo root):

```bash
cd src_assets/common/assets/web
npx vitest run                                   # all frontend tests
npx vitest run ../../../../tests/frontend/navbar.test.ts   # a single test file
```

## C++ formatting

`python scripts/update_clang_format.py` formats `src/`, `tests/`, `tools/` with the repo `.clang-format` (LLVM-based,
2-space indent). Do not edit `.clang-format` — it is centrally managed upstream.

## Architecture notes

### Processes and helpers

The daemon (`src/main.cpp`) is one process running long-lived threads: `nvhttp::start` (GameStream control plane),
`confighttp::start` (HTTPS Web UI + REST + WebRTC signaling), `rtsp_stream::start` (classic media plane), plus
per-stream capture/encode threads. Cross-thread coordination goes through the `safe::mail_raw_t` mailbox created in
`main.cpp` and per-session mailboxes.

Several things run **out of process** and talk over named pipes (`src/platform/windows/ipc/`), which is why behavior
often cannot be understood from `src/` alone — check `tools/`:

- `tools/display_settings_helper*` → the display helper (v1 and v2), driven from
  `src/platform/windows/display_helper_integration.*` and the state machine in `src/platform/windows/display_helper_v2/`.
- `tools/sunshine_wgc_capture.cpp` → Windows Graphics Capture helper used in service mode.
- `tools/sunshinesvc.cpp` → the Windows service wrapper.
- `tools/playnite_launcher/` + `plugins/playnite/SunshinePlaynite` (C# Playnite extension) ↔
  `src/platform/windows/playnite_*.{cpp,h}` and `src/config_playnite.*`.

### Mutual exclusion: RTSP vs WebRTC

WebRTC capture refuses to start while a classic RTSP session is active (`rtsp_sessions_active` in
`src/webrtc_stream.cpp`, toggled from `src/stream.cpp`). Only one of the two streaming stacks runs at a time.

### Encoders

`src/video.cpp` defines one `encoder_t` per backend (`nvenc`, `quicksync`, `amdvce`, `amdvce_legacy`, `software`,
`vaapi`, `videotoolbox`) in a single registry (`static const std::vector<encoder_t *> encoders`). Each carries
per-codec option lists (`common_options`, `sdr_options`, `hdr_options`, `sdr444_options`, `hdr444_options`,
`fallback_options`) and a capability bitset (`PASSED`, `REF_FRAMES_RESTRICT`, `DYNAMIC_RANGE`, `YUV444`,
`VUI_PARAMETERS` — see `src/video.h`). `probe_encoders()`/`validate_encoder()` decide at runtime which encoder and
which capabilities are usable; capabilities are probed against the actually selected GPU/display, so encoder work
usually touches display selection too. Vendor-specific backends live in `src/nvenc/` and `src/amf/`.

### Adding a config option

A user-visible setting is a triple, and all three parts must be updated together:

1. `src/config.h` / `src/config.cpp` — parse and default the value.
2. `src_assets/common/assets/web/configs/configFieldSchema.ts` (+ `configSelectOptions.ts`, `configs/tabs/`) — how the
   Settings UI renders it.
3. `src_assets/common/assets/web/public/assets/locale/en.json` — labels/help text. **Only `en.json` is edited by hand**;
   the other locales come from CrowdIn. `npm run l10n:audit` and `tests/frontend/l10n-static-audit.test.ts` fail on
   missing or orphaned keys.

### Web UI routing

The Vue router uses `createWebHistory('/')`; `getSpaEntry` in `src/confighttp.cpp` serves `index.html` for any
non-API/non-static route. New top-level UI paths need no backend change unless they collide with `/api`, `/assets`,
`/covers`, or `/images`.

## Conventions

- Commits follow Conventional Commits with a scope matching the touched subsystem
  (`fix(display):`, `feat(web):`, `docs(release):`, `fix(webrtc):`).
- Releases get a note file in `release_notes/<version>.md`.
- Brand names (*AMD*, *Intel*, *NVIDIA*, *Sunshine*, *LizardByte*) are never translated in localization strings.
