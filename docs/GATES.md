# OKPhotos gates

How the verification checks run, what each one proves, and what it needs. The root `Makefile`
header lists every target; this page summarizes the verification gates for the native C backend.

| Target | Runs | Needs | Fails when |
|---|---|---|---|
| `make test` | C core unit tests (`core-test`) + native daemon test suite (`native-check`: `native/tests/*.sh` with normal and `APP_TEST_HOOKS` crash-point binaries) | nothing (uses vendored `third_party/okcore/`) | any C test or native daemon test fails |
| `make test-sdk` | Isolated clone build, SDK override, unknown-platform, core-only independence, and negative tamper checks (`tests/sdk/verify.sh`) | nothing | any SDK verification or tamper check fails |
| `make bench-gate` | C imaging core benchmarks (`core/tests/bench_*.c`) against `tests/bench/budgets.txt` (`tests/bench/gate.py`) | Python 3 | an `enforced` budget is over its target after re-measuring, or missing |
| `make test-ui` | Node unit tests (`tests/ui/*.test.mjs`) and headless Chromium passes (`tests/ui/*.smoke.mjs`) against `build/okphotos-native` | Node 22+ and Chromium (`SKIPPED` without them; fails if `STRICT=1`) | any UI unit or browser check fails |
| `make test-dist` | Linux release tarball built twice (byte-identical), installed into a scratch prefix, run as its systemd user unit, synthetic DNG import & preview check (`packaging/disttest.py`), `SIGTERM` within `TimeoutStopSec`, uninstalled (`packaging/test-dist.sh`) | Linux (`SKIPPED` on macOS) | tarballs differ, disallowed shared library, invalid unit/desktop entry, daemon or HTTP check fails, or uninstall leaves leftovers |
| `make test-macos` | macOS `OKPhotos.app` bundle, icons, system dylibs, ad-hoc signature, AppKit menu checks, and launcher lifecycle (`macos/`) | macOS | any bundle, menu, or lifecycle check fails |
| `make native-dist-check` | Standalone offline Linux x86_64 tarball built twice (byte-identical) and relocated smoke test (`native/dist/smoke.sh`) | Linux x86_64 | tarballs differ or relocated smoke fails |
| `make ci` | `build`, `test`, `test-sdk`, `bench-gate`, `test-ui`, and `test-dist` (Linux) or `test-macos` (macOS), with one summary (`tests/ci.sh`) | nothing (`SKIPPED` steps need missing optional tools or the other OS) | any step fails |

Additional C core and wire checks:

- `make core-asan` — C imaging core and unit tests under ASan + UBSan (`build/asan`).
- `make core-tsan` — C imaging core and unit tests under ThreadSanitizer (`build/tsan`).
- `make core-neon-check` / `make core-neon-emul` — NEON kernel freestanding cross-compile and C emulation checks.
- `make fuzz` — libFuzzer targets `core/tests/fuzz_*.c` (`FUZZ_SECONDS` each, needs clang).
- `sh native/compat/events/run.sh` — standalone C unit and HTTP/SSE checks for `native/wire_*.c`.

## `make bench-gate` and `tests/bench/budgets.txt`

`tests/bench/budgets.txt` records the C imaging core performance budgets (PLAN 7.7): render
(`render.c.*`), RAW decode (`decode.*`), preview base and lens warp (`base.*`), full-res export
(`export.*`), and JPEG encode/resize (`jpeg.*`). Each row has a target, unit, and status
(`enforced`, `expected-fail:<WP>`, or `report`).

`tests/bench/gate.py` runs `CORE_BENCH_BIN` `BENCH_REPS` times (default 3), compares the best
repetition against each target, and re-measures any over-budget enforced metric `BENCH_RETRY`
more times (default 2) to filter transient load noise. `BENCH_ONLY=render,jpeg` narrows to
matching benchmark binaries. Raw output goes to `build/gate/bench-gate.log`.

## `make ci`

`tests/ci.sh` runs the CI steps in order using plain POSIX `sh`. A failed `build` stops the run;
any later failure is recorded while the remaining steps still run. Logs are written to
`build/ci/<step>.log`. `CI_STEPS="test test-sdk"` runs a subset; `STRICT=1` turns `SKIPPED`
steps into failures.

## Retired Go-only gates

When the Go backend was removed in favor of the native C daemon, the Go `okharness` gate
targets (`storage-gate`, `test-roots`, `test-samples`, `test-import-drive`, `core-asan-go`,
and dual-backend `test-backend` / `test-backend-launch`) were retired. Native storage, crash/fault
hook, migration, restore, rebuild, policy, and OKDisk coverage runs directly in `make native-check`
(`native/tests/*.sh`).
