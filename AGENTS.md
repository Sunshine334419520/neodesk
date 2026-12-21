# AGENTS.md — NeoDesk

NeoDesk is a new-generation desktop / real-time collaboration space where humans and
Agent participants share control of a machine (remote control, multi-party viewing,
Agent participation). v0 targets C++ desktop + browser viewer over WebRTC P2P.

## Docs (read before changing architecture/API)

- `docs/architecture/overview.md` — overall architecture, processes, data flows, v0 scope.
- `docs/architecture/neortc.md` — NeoRtc public API, threading, build rules (authoritative).
- `docs/adr/` — accepted architecture decisions (index + template in `docs/adr/README.md`).
- `docs/contributing/git.md` — branch naming and commit message rules; read before creating a
  branch or committing.
- `ideas/` — exploratory notes, NOT specs or requirements; see `ideas/CLAUDE.md`.

## Hard technical rules

- **C++20 only.** Do not use C++23 features (e.g. `std::expected`).
- **Header suffix is `.h`**, not `.hpp`.
- **Layering**: `neobase` (shared, header-only, std-only) ← `neortc` (RTC SDK, depends only on
  `neobase` + libwebrtc, zero dependency on Neodesk modules) ← Neodesk modules (`src/core/`, `src/protocol/`, `src/platform/`, ...) ← `apps/`.
- **Public headers** (`src/neobase/include`, `src/neortc/include`) may include only the standard library
  and `neobase` headers. Never leak libwebrtc or third-party headers into public headers.
- **NeoRtc has no C ABI.** Public API is abstract C++ interfaces; libwebrtc is hidden in `src/neortc/src/`.
- **Errors**: fallible APIs return `neobase::Result<T, E>`; `neortc::Error` (`src/neortc/include/neortc/error.h`)
  is the RTC error type. No exceptions across callbacks/module boundaries.
- **Threading**: callbacks are dispatched through the injected `Executor`, never on libwebrtc
  threads; per-Session callback order is serialized; `Subscription` is RAII cancellation.
  Internal scheduling uses libwebrtc `Thread`/`TaskQueue`/`PendingTaskSafetyFlag`.
- **Third-party deps**: use CMake FetchContent with exact commit pins declared in
  `cmake/Dependencies.cmake`. Do not add Conan/vcpkg unless an ADR changes this. Do not use
  third-party libraries in `neobase`/`neortc` public headers or implementation (except libwebrtc
  in neortc).
- **WebRTC**: pinned in `src/neortc/webrtc.version`; fetched/patched/built only via
  `src/neortc/tools/bootstrap_webrtc.py` (triggered by building `neortc`). Never use a local WebRTC
  checkout, never edit `third_party/webrtc/` cache by hand. Source changes go to
  `src/neortc/patches/NNNN-*.patch` (minimal, justified, ordered by filename); prefer public
  extension points / GN args first.
- **UI**: Slint via C++ API (planned; not yet integrated).

## Build & test

```bash
# Top level (skip neortc/WebRTC while working on other targets)
cmake -S . -B build/top -G Ninja -DNEODESK_BUILD_NEORTC=OFF
cmake --build build/top --target spdlog_smoke
ctest --test-dir build/top --output-on-failure

# NeoBase
cmake -S src/neobase -B build/neobase -G Ninja
cmake --build build/neobase && ctest --test-dir build/neobase --output-on-failure

# NeoRtc (building the neortc target triggers pinned WebRTC fetch/build; slow first run, cached)
cmake -S src/neortc -B build/neortc -G Ninja -DNEORT_C_BUILD_TESTS=ON
cmake --build build/neortc --target neortc_error_result_test neortc_api_smoke_test
ctest --test-dir build/neortc --output-on-failure

# Windows: unified clang-cl (MSVC ABI + MSVC STL) + Ninja, from a VS x64 developer
# environment with LLVM's clang-cl on PATH. Slint's MSVC prebuilt package is used.
cmake -S . -B build/win -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DNEODESK_BUILD_NEORTC=OFF
cmake --build build/win --parallel
ctest --test-dir build/win --output-on-failure
```

- Header-only tests (`neortc_error_result_test`, `neortc_api_smoke_test`) don't link libwebrtc;
  `neortc_engine_loopback_test` links `libwebrtc.a` and runs a real two-Session loopback (DataChannel + H.264 video).
- Top-level `-DNEODESK_BUILD_NEORTC=ON` enables NeoRtc tests automatically; `OFF` skips WebRTC and all NeoRtc engine/lib targets.
- `neodesk-server` is a top-level target; real host/controller stack: `neodesk-server` + `neodesk-hostd --server-url ws://127.0.0.1:8080` + `neodesk --server-url ws://127.0.0.1:8080` (see `docs/architecture/remote-control.md`).
- Tests use GoogleTest (`GTest::gtest_main`, GMock available) and CTest (`gtest_discover_tests`).
- WebRTC cache details and overrides: see `docs/architecture/neortc.md` / `src/neortc/README.md`.

## Change conventions

- Architecture decisions go in `docs/adr/`; keep `docs/architecture/*.md` in sync with accepted
  decisions.
- Add or update tests (CTest) for behavior changes.
- Follow existing code style (2-space indent, `namespace neortc`/`neobase`); code comments and
  identifiers in English. Docs may be in Chinese.
