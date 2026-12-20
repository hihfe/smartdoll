# AGENTS.md

C++23 multi-process smart-doll system. The root `CMakeLists.txt` is the only build entry; there is no package manager or workspace. Source comments, docs, and test names are Chinese—match the local language instead of translating things wholesale.

## Build

Requires Ubuntu 24.04, `g++-13` (CMake selects it when `CXX` is unset), CMake ≥ 3.20, Catch2 v3, ALSA, Boost and nlohmann/json headers.

```bash
sudo apt install -y build-essential g++-13 cmake catch2 libasound2-dev libboost-dev nlohmann-json3-dev
cmake -S . -B build
cmake --build build -j"$(nproc)"
```

- `vendor/sysroot/` supplies liburing and moodycamel headers; no network is needed for normal builds.
- There is no formatter, linter, typecheck, or codegen target. Do not invent one. The build uses `-Wall -Wextra` but not `-Werror`.
- `build/`, `build-asan/`, `build-arm64/`, `out/`, and `compile_commands.json` are generated/ignored. Do not commit them.

## Tests

```bash
# Default/CI: integration tests skip automatically
ctest --test-dir build -LE integration --output-on-failure

# One test case / one suite (CTest names are the Catch2 case names)
ctest --test-dir build -R '<name substring>' --output-on-failure

# Direct Catch2 run (useful for -s / debugger)
./build/tests/test_ai_pure '<exact TEST_CASE name>'
```

- Each normal test target is registered twice: all cases under `DOLL_DISP_BACKEND=uring`, plus a whole-target run named `<target>_epoll`. Add new targets with `doll_discover(target)` in `tests/CMakeLists.txt`; use manual `add_test` only for e2e/integration cases.
- `unit/` is for pure functions and contract checks; `mech/` is for event loops, concurrency, IPC, and cross-process behavior. Shared fixtures live in `tests/common/`.
- Follow `doc/testing.md` exactly: every `TEST_CASE` has one `struct Fx`, three named lambdas (`build_*`, `run_*`, `expect_*`), then the three calls. No Arrange/Act/Assert comments. Act records every value Assert reads; compile-time assertions belong in `expect_*`.
- Real models/network tests are labeled `integration`. Catch2 targets set `SKIP_RETURN_CODE 4` (Catch2 returns 4 when every case skips; `tests/CMakeLists.txt`), while shell e2e tests use 77; CTest turns both into SKIP. Never silently fall back to mock when integration env is configured.

## Architecture

- `include/*.h` is the application-visible contract: namespaces/free-function facades plus opaque resource aggregates. Implementation classes and library types stay in `src/`.
- `src/NN-*` implements the module documented by `doc/modules/NN-*.md`; `biz-*` is the business layer. `tools/apps/*_main.cc` are the process entrypoints; binaries land in `build/tools/`.
- `doll-hub` is a pure relay/supervisor. `doll-ai`, `doll-net`, `doll-stio`, `doll-txio`, `doll-dialog`, and `doll-bionic` are child processes, each owning its own dispatcher, IPC endpoint, and timer loop. Control messages use UDS; bulk audio uses shared memory; eventfd wakes the peer.
- Main CMake targets: `disp`, `tmr`, `ipc`, `stio`, `txio`, `net03`, `ai06`, `dlg`, `bio`, `bionic`, `doll_apps`, `doll_wav`.
- `src/07-bionic/` exists with the five services (touch/breath/temp/motion/heart) wired to 05 via an injected `txio::TxnIo`; concrete devices are mocked through `DeviceShell` until the BOM lands. `src/biz-bionic/` and `include/bionic.h` are landed and wired into the `doll-bionic` child process; hardware shells remain BOM-blocked.

## Rules that are easy to violate

- Event numbers and policies are data, not branches. Add an `EventDef`/policy row in `include/policy.h` (or the owning module header) and respect the fixed segments: 0–99 disp, 100–199 IPC, 200–299 net, 300–399 timer, 400–499 device, 500–599 AI, 600–699 bionic, 1000+ business. Do not hardcode event numbers or add policy `if` chains in orchestration code.
- Mechanical actions (ticket/settle, timeout/rearm, error interception, backpressure) belong in `include/with.h` only when repeated and business-independent. Business decisions stay in the body lambda.
- Docs in `doc/modules/` are the contract source. If code and docs disagree, stop and ask before changing the contract. Contract/event-number changes are high risk.
- Keep existing style: `kPascalCase` constants/enums, trailing-underscore members, snake_case free functions, facade namespaces. Do not reformat the codebase to a generic style.

## Runtime and integration

```bash
# Mock end-to-end smoke; no models required
./build/tools/doll-hub --in data/hello.wav --out out/reply.wav --engine mock --turns 2 --once

# Force an event backend
DOLL_DISP_BACKEND=auto|uring|epoll ./build/tools/doll-hub ...
```

- `DOLL_DISP_BACKEND` defaults to `auto` (io_uring, fallback epoll). The RK3568 target has no io_uring and always uses epoll.
- sherpa-onnx is optional: CMake auto-detects `vendor/sherpa/`; if missing it compiles a stub and warns, but still builds. Models are not committed—use `tools/fetch_sherpa.sh --models` / `--kws-model`, or point `DOLL_SHERPA_ASR_DIR` / `DOLL_SHERPA_TTS_DIR` at local model dirs for real tests.
- LLM tests: `e2e_dialog_llm_wire` uses a local fake upstream and needs no network; `e2e_dialog_llm_real` needs `DOLL_LLM_URL` or `DOLL_LLM_UPSTREAM`, plus `DOLL_LLM_API_KEY`/`DOLL_LLM_MODEL` as applicable.
- Board LLM proxy: `tools/fetch_caddy.sh --arch aarch64` + `tools/package_llm_proxy.sh --arch aarch64` produces `out/llm-proxy-board/`. The old Python proxy is gone; `tools/caddy/` is the only proxy config/launcher. Caddy injects the API key, so `doll-hub` must not carry `DOLL_LLM_API_KEY` (hub forwards its whole environment to children). Regression: `ctest -R e2e_llm_proxy_caddy`.
- On the board, run `doll-*` with `LD_LIBRARY_PATH=/opt/doll/lib` for `libsherpa-onnx-c-api.so`/`libonnxruntime.so`; without it `doll-ai`/`doll-dialog` fail at startup.
- RK809 headset: `DOLL_ALSA_PLAYBACK_PATH=HP`, `DOLL_ALSA_CAPTURE_PATH='Hands Free Mic'`; for `arecord` use `-D default` (the raw `hw:0,0` capture requires ≥2 channels).
- Board voice self-test: `tools/board_voice_test.sh --turns 1 --output hp --mic headset` (same script is deployed at `/opt/doll/board_voice_test.sh`). Also exposes `--pcm <dev>` for USB sound cards (e.g. `plughw:CARD=audio,DEV=0`; default gain 1.0 for USB, 4.0 for onboard); real engine/models/proxy are defaults.
- Diagnostics: `DOLL_TRACE=1` prints pipeline timings; `DOLL_LOG_FILE=/tmp/doll.log` enables file logging (off by default).
- aarch64/RK3568 cross builds: `tools/build_arm64.sh all` → `build-arm64/`. Cross builds disable tests and use epoll. Do not use Ubuntu's `g++-13-aarch64-linux-gnu`—its libstdc++ requires glibc 2.39 symbols the board (2.35) lacks; see `cmake/toolchain-aarch64.cmake`.

## Where to start

- Overview and command examples: `README.md`.
- Process/module map: `doc/Architecture.md`.
- Policies and event segments: `doc/policy.md`; aspects: `doc/with.md`.
- Repo-local workflow skills: `.opencode/skills/doll-dev/` (implementation + tests), `.opencode/skills/code-style-audit/`, `.opencode/skills/architecture-analysis/`. Load them when implementing or reviewing code and tests.
