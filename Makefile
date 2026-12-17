# OKPhotos: root build, test and run entry points (native C backend only; no Go required).
#
#   make build             C core (build/libokphoto.a, build/okphotoctl), native C daemon
#                          (build/okphotos-native; uses vendored in-tree
#                          third_party/okcore/<os>-<arch>/ by default, override OKCORE_SDK=DIR or
#                          NATIVE_SDK=DIR), and on macOS the signed app (build/OKPhotos.app via
#                          macos-app)
#   make native            build/okphotos-native (C core library + OkCore SDK + libcurl/SQLite/zlib)
#   make core              C imaging core: build/libokphoto.a and build/okphotoctl
#   make test              C core unit tests (core-test) + native daemon tests (native-check)
#   make run               build core + native, then start build/okphotos-native on
#                          127.0.0.1:$(PORT) with STATE and CACHE (var/state, var/cache by default);
#                          OKDISK='okdisk://IP:PORT/Share ...|config' grants okdisk:// endpoints
#
#   make core-asan         C core and its tests under ASan + UBSan (build/asan)
#   make core-tsan         C core and its tests under ThreadSanitizer (build/tsan)
#   make core-neon-check   compile the NEON kernels for aarch64 (clang --target)
#   make core-neon-emul    run the NEON kernel tests through a C model of the intrinsics
#   make fuzz              libFuzzer targets core/tests/fuzz_*.c, FUZZ_SECONDS each (needs clang)
#   make bench             C core benchmarks core/tests/bench_*.c, numbers only
#   make bench-gate        C core benchmarks against tests/bench/budgets.txt (non-zero only when
#                          an enforced budget regresses)
#   make test-ui           UI unit tests + headless Chromium passes against build/okphotos-native
#   make test-sdk          isolated standalone-clone, override, unknown-platform, core-only, and
#                          negative tamper checks for third_party/okcore/ (tests/sdk/verify.sh)
#   make ci                build, test, test-sdk, bench-gate, test-ui, test-dist / test-macos
#                          with one summary (tests/ci.sh)
#
#   make dist              Linux: build/dist/okphotos-$(VERSION)-linux-<arch>.tar.gz (packaging/)
#   make test-dist         Linux: tarball reproducible, install to a scratch prefix, run the
#                          installed daemon as its systemd unit would, uninstall (packaging/)
#   make check-libs        Linux: shared-library gate on build/okphotos-native and build/okphotoctl
#   make macos-app         macOS: build/OKPhotos.app (native C menu bar app, signed ad hoc;
#                          also in default macOS `make build`)
#   make test-macos        macOS: bundle, icon, menu button and launcher lifecycle checks (macos/)
#
#   make native-init ROOT=DIR   create a NEW isolated native root at DIR (DIR must not exist)
#   make native-run             create a fresh root under build/native/run/ and serve it
#   make native-check           run native/tests/*.sh (normal + hooks binaries)
#   make native-dist            Linux x86_64: standalone offline tarball (native/dist/README)
#   make native-dist-check      Linux x86_64: reproducible + relocated extraction smoke test
#
#   make okcore-pilot      opt-in: build/okphotos-grid, read-only C thumbnail grid (pilot/README.md)
#   make okcore-run        serve the pilot fixture
#   make okcore-check      pilot unit + HTTP integration checks
#
# How components plug in without editing this file:
#   C sources          core/src/<dir>/*.c, found by wildcard (core/core.mk)
#   C tests            core/tests/test_*.c, bench_*.c, fuzz_*.c, found by wildcard
#   native sources     native/*.c, native/tests/*.sh, found by wildcard (native/native.mk)
#   UI tests           tests/ui/run.sh (run by `make test-ui`)
#   corpus tools       tools/corpus/corpus.mk is included when present (optional offline tool)

BUILD            ?= build
STATE            ?= var/state
CACHE            ?= var/cache
PORT             ?= 8780
OKDISK           ?=
STRICT           ?= 0
OKPHOTOS_SAMPLES ?= $(HOME)/data/okphotos-samples
# Stamped into okphotos-native (GET /api/status "version", --version); packaging/version.sh.
ifeq ($(origin VERSION),undefined)
VERSION          := $(shell sh packaging/version.sh 2>/dev/null || echo 0.1.0-dev)
endif

include core/core.mk

.DEFAULT_GOAL := build

HOST_OS := $(shell uname -s)
ifeq ($(filter Darwin Linux,$(HOST_OS)),)
$(error Unsupported OS: $(HOST_OS) (supported: Darwin, Linux))
endif

# Tracked vendored OkCore 0.4.2 SDK resolution and per-platform SHA256SUMS pins
# (in-tree third_party/okcore/<os>-<arch>/ by default; supports OKCORE_SDK and NATIVE_SDK overrides).
include third_party/okcore/sdk.mk

.PHONY: all build test run fuzz bench bench-gate test-ui test-sdk ci clean

all: build

build: core native
ifeq ($(HOST_OS),Darwin)
build: macos-app
endif

# Rewritten only when VERSION changes, so a new commit triggers version-dependent outputs.
$(BUILD)/version.stamp: FORCE
	@mkdir -p "$(@D)"
	@if [ "$$(cat "$@" 2>/dev/null)" != "$(VERSION)" ]; then echo "$(VERSION)" > "$@"; fi
FORCE:

# ---- quick baseline ----------------------------------------------------------------------

test: core-test native-check

# The daemon creates STATE and CACHE itself on first start, private to the user (mode 0700).
# OKDISK grants okdisk:// endpoints to okphotos-native, which otherwise opens no network
# connection: okdisk://IP[:PORT]/Share URIs (numeric host) and/or the word `config` (the okdisk
# roots that STATE/config.json already holds at start).
RUN_OKDISK := $(foreach g,$(OKDISK),$(if $(filter config,$(g)),--okdisk-from-config,--okdisk '$(g)'))
run: core native
	@case '$(STATE)' in '') echo "run: STATE is empty" >&2; exit 2;; esac; case '$(CACHE)' in '') echo "run: CACHE is empty" >&2; exit 2;; esac
	exec "$(BUILD)/okphotos-native" --state "$(STATE)" --cache "$(CACHE)" --port "$(PORT)" $(RUN_OKDISK)

# ---- fuzzing, benchmarks, SDK, UI, CI ----------------------------------------------------

fuzz: core-fuzz

bench: core-bench
	@echo "bench: numbers only; make bench-gate compares them with tests/bench/budgets.txt"

bench-gate: $(CORE_BENCH_BIN)
	@CORE_BENCH_BIN="$(CORE_BENCH_BIN)" BUILD="$(BUILD)" python3 tests/bench/gate.py

test-sdk:
	@MAKE="$(MAKE)" sh tests/sdk/verify.sh

test-ui: core native
	@if [ -x tests/ui/run.sh ]; then \
	  OKPHOTOS_DAEMON="$(abspath $(BUILD))/okphotos-native" OKPHOTOS_CTL="$(abspath $(CORE_CLI))" tests/ui/run.sh; \
	else \
	  echo "test-ui: SKIPPED: tests/ui/run.sh not found"; \
	  if [ "$(STRICT)" = 1 ]; then echo "test-ui: FAILED: nothing was tested (STRICT=1)" >&2; exit 1; fi; \
	fi

ci:
	@MAKE="$(MAKE)" sh tests/ci.sh

clean:
	rm -rf "$(BUILD)"

# Native C daemon (native/README.md): native, native-init, native-run, native-check.
include native/native.mk

# Standalone offline Linux x86_64 package of the native daemon (native/dist/README):
# native-dist, native-dist-check.
include native/dist.mk

# Linux release tarball, systemd user unit and desktop entry (packaging/), and macOS menu bar app
# (macos/). Each platform target fails with a clear message on the other OS.
include packaging/packaging.mk
include macos/macos.mk

# Opt-in OkCore C pilot (pilot/README.md): okcore-pilot, okcore-run, okcore-check, okcore-fixture.
include pilot/pilot.mk

# Optional offline sample-drive corpus scanner/picker and LibRaw oracle (tools/corpus/README.md).
-include tools/corpus/corpus.mk

# Optional offline Go image-quality/reference checkers and goldendiff (core/tests/go_checks.mk).
-include core/tests/go_checks.mk
