# OKPhotos: root build, test and run entry points (PLAN.md sections 5 and 10).
#
#   make build             C core (build/libokphoto.a, build/okphotoctl), daemon (build/okphotosd),
#                          tools (build/goldendiff), and on macOS the signed app (build/OKPhotos.app)
#   make test              QUICK BASELINE: C unit tests + `go vet` + `go test ./...` with scratch
#                          directories. Passing it does NOT mean the gates below pass.
#   make run               build, then start the daemon on 127.0.0.1:$(PORT) with state in var/
#
#   make core-asan         C core and its tests under ASan + UBSan (build/asan)
#   make core-tsan         C core and its tests under ThreadSanitizer (build/tsan)        [WP-A6]
#   make core-neon-check   compile the NEON kernels for aarch64 (clang --target)         [WP-A6]
#   make core-neon-emul    run the NEON kernel tests through a C model of the intrinsics [WP-A6]
#   make fuzz              libFuzzer targets core/tests/fuzz_*.c, FUZZ_SECONDS each (needs clang)
#   make bench             benchmarks core/tests/bench_*.c and Go benchmarks, numbers only
#   make bench-gate        the benchmarks against tests/bench/budgets.txt (PLAN 7.7): a table,
#                          non-zero exit only when an enforced budget regresses         [WP-E1]
#   make test-samples      tests that need the local RAW sample set ($(OKPHOTOS_SAMPLES)).
#                          Skips cleanly when the set is absent; STRICT=1 makes that a failure.
#   make storage-gate      crash and fault matrices, invariants I1-I8 (PLAN 6.12)      [WP-B4, E1]
#   make test-roots        storage flows on the real mounts; needs OKPHOTOS_TEST_ROOTS  [WP-B2, E1]
#   make test-ui           browser pass over the web UI; opt-in                         [WP-D1, E2]
#   make test-import-drive import from the read-only sample drive; needs OKPHOTOS_DRIVE [WP-B5]
#   make ci                build, test, storage-gate, bench-gate, test-ui (and test-roots,
#                          test-samples when configured) with one summary (tests/ci.sh) [WP-E1]
#   The gates, their variables (GATE_SEED, GATE_SCRATCH, ...) and reports: docs/GATES.md.
#
#   make dist              Linux: build/dist/okphotos-$(VERSION)-linux-<arch>.tar.gz     [WP-E4]
#   make test-dist         Linux: tarball reproducible, install to a scratch prefix, run the
#                          installed daemon as its systemd unit would, uninstall  (packaging/)
#   make macos-app         macOS: build/OKPhotos.app (menu bar launcher, signed ad hoc; also in `make build`)
#   make test-macos        macOS: bundle, icon, menu button and launcher lifecycle checks (macos/)
#
#   make okcore-pilot      opt-in: build/okphotos-grid, a read-only C thumbnail grid on the OkCore
#                          SDK (OKCORE_SDK); make okcore-run serves it, make okcore-check tests it.
#                          Not part of build, test or ci (pilot/README.md, pilot/pilot.mk)
#   make native            opt-in: build/okphotos-native, the Go-free native Linux daemon on OkCore 0.3
#                          (NATIVE_SDK); native-init ROOT=DIR, native-run, native-check (native/README.md);
#                          native-dist / native-dist-check: Go-free offline tarball (native/dist/README)
#
# How later work packages plug in WITHOUT editing this file:
#   C sources          core/src/<dir>/*.c, found by wildcard (core/core.mk)
#   C tests            core/tests/test_*.c, bench_*.c, fuzz_*.c, found by wildcard
#   Go tests           any package in the module; `make test` runs `go test ./...`
#   sample tests       Go tests named TestSamples*, using internal/samples to find the set
#   gate tests         Go tests named TestGate* that skip unless OKPHOTOS_GATE=1, which only
#                      `make storage-gate` sets (harness: internal/storage/storagetest; the
#                      invariants each one covers: tests/gate/invariants.txt)
#   perf budgets       tests/bench/budgets.txt (read by `make bench-gate`)
#   real-mount tests   Go tests named TestRoots*     (run only by `make test-roots`)
#   drive import tests Go tests named TestImportDrive* (run only by `make test-import-drive`)
#   UI tests           an executable tests/ui/run.sh (run only by `make test-ui`)
#   corpus tools       tools/corpus/corpus.mk is included when present (WP-S0 owns it)
# Opt-in tests read their environment variable and call t.Skip when it is not set, so they stay
# out of `make test`.

GO ?= $(shell command -v go 2>/dev/null || \
        for p in /opt/homebrew/bin/go /usr/local/go/bin/go /usr/local/bin/go \
          "$$HOME/.local/go/bin/go" "$$HOME/.local/bin/go"; do \
          if [ -x "$$p" ]; then printf '%s\n' "$$p"; break; fi; \
        done)
BUILD            ?= build
STATE            ?= var/state
CACHE            ?= var/cache
PORT             ?= 8780
STRICT           ?= 0
OKPHOTOS_SAMPLES ?= $(HOME)/data/okphotos-samples
GATE_TIMEOUT     ?= 60m
# Stamped into okphotosd (GET /api/status "version", --version); packaging/version.sh.
ifeq ($(origin VERSION),undefined)
VERSION          := $(shell sh packaging/version.sh 2>/dev/null || echo 0.1.0-dev)
endif
GO_LDFLAGS       ?= -X okphotos/internal/server.Version=$(VERSION)
GO_BUILD_FLAGS   ?=

include core/core.mk

.DEFAULT_GOAL := build

HOST_OS := $(shell uname -s)
ifeq ($(filter Darwin Linux,$(HOST_OS)),)
$(error Unsupported OS: $(HOST_OS) (supported: Darwin, Linux))
endif

# cgo: the header comes from core/include, the library from $(BUILD). The stamp changes whenever
# libokphoto.a changes; Go's build cache keys on flags, not on the contents of a linked archive,
# so without it a rebuilt core would not be relinked into the daemon or the tests.
GO_ENV = CGO_ENABLED=1 \
	CGO_CFLAGS="-g -O2 -I$(abspath core/include) -DOKP_LIB_STAMP=$$(cksum < $(CORE_LIB) | tr -c '0-9\n' '_')" \
	CGO_LDFLAGS="-L$(abspath $(BUILD)) $(CORE_FRAMEWORKS)" \
	OKPHOTOS_CTL="$(abspath $(CORE_CLI))" \
	OKPHOTOS_GOLDENDIFF="$(abspath $(BUILD))/goldendiff"
GO_CHECK = @test -n "$(GO)" || { echo "Go compiler not found (set GO=/path/to/go or install Go 1.22+)" >&2; exit 1; }
GO_SRC := $(shell find cmd internal tools -type f \( -name '*.go' -o -path '*/static/*' \) -not -path 'tools/corpus/*' 2>/dev/null) go.mod

.PHONY: all build daemon tools test test-go run bench core-asan-go fuzz test-samples \
        storage-gate test-roots test-ui test-import-drive clean bench-gate ci

all: build

build: core daemon tools
ifeq ($(HOST_OS),Darwin)
build: macos-app
endif

daemon: $(BUILD)/okphotosd
tools: $(BUILD)/goldendiff

# Rewritten only when VERSION changes, so a new commit relinks the daemon with its version.
$(BUILD)/version.stamp: FORCE
	@mkdir -p "$(@D)"
	@if [ "$$(cat "$@" 2>/dev/null)" != "$(VERSION)" ]; then echo "$(VERSION)" > "$@"; fi
FORCE:

$(BUILD)/okphotosd: $(GO_SRC) $(CORE_LIB) $(BUILD)/version.stamp
	$(GO_CHECK)
	@mkdir -p "$(BUILD)"
	$(GO_ENV) "$(GO)" build $(GO_BUILD_FLAGS) -ldflags "$(GO_LDFLAGS)" -o "$(abspath $(BUILD))/okphotosd" ./cmd/okphotosd
	@if [ "$$(uname -s)" = Darwin ]; then \
	  otool -L "$(BUILD)/okphotosd" | awk 'NR > 1 && $$1 !~ /^\/usr\/lib\// && $$1 !~ /^\/System\/Library\// { print "Non-system dylib:", $$1 > "/dev/stderr"; bad = 1 } END { exit bad }'; \
	fi

$(BUILD)/goldendiff: $(GO_SRC)
	$(GO_CHECK)
	@mkdir -p "$(BUILD)"
	CGO_ENABLED=0 "$(GO)" build -o "$(abspath $(BUILD))/goldendiff" ./tools/goldendiff

# ---- quick baseline ----------------------------------------------------------------------

test: core-test test-go

test-go: $(CORE_LIB) $(CORE_CLI) $(BUILD)/goldendiff
	$(GO_CHECK)
	@gofmt="$(dir $(GO))gofmt"; [ -x "$$gofmt" ] || gofmt=$$(command -v gofmt || true); \
	  if [ -n "$$gofmt" ]; then \
	    unformatted=$$("$$gofmt" -l cmd internal tools tests); \
	    if [ -n "$$unformatted" ]; then echo "gofmt needed on:"; echo "$$unformatted"; exit 1; fi; \
	  fi
	$(GO_ENV) "$(GO)" vet ./...
	$(GO_ENV) "$(GO)" test -count=1 ./...

# The daemon creates STATE and CACHE itself, private to the user (mode 0700).
run: build
	"$(BUILD)/okphotosd" --state "$(STATE)" --cache "$(CACHE)" --port "$(PORT)"

# ---- sanitizers, fuzzing, benchmarks -----------------------------------------------------

# core-asan (core/core.mk) covers the C core. core-asan-go runs the Go tests against the
# sanitizer build of the core, for cgo leak and overflow checks (WP-C3). Go exits without
# running C exit handlers, so LeakSanitizer's own exit check never runs: the TestMain of
# internal/imaging and internal/develop calls imaging.LeakCheck after their tests instead.
core-asan-go: core-asan
	$(GO_CHECK)
	CGO_ENABLED=1 \
	CGO_CFLAGS="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -I$(abspath core/include) -DOKP_LIB_STAMP=asan_$$(cksum < $(BUILD)/asan/libokphoto.a | tr -c '0-9\n' '_')" \
	CGO_LDFLAGS="-fsanitize=address,undefined -L$(abspath $(BUILD))/asan $(CORE_FRAMEWORKS)" \
	ASAN_OPTIONS="detect_leaks=1" \
	"$(GO)" test -count=1 -v ./internal/imaging/... ./internal/develop/... ./internal/server/... \
	  > "$(BUILD)/asan/go-test.log" 2>&1; st=$$?; \
	  grep -E '^(ok|FAIL|--- FAIL|panic)|LeakSanitizer|AddressSanitizer|runtime error' "$(BUILD)/asan/go-test.log"; \
	  echo "core-asan-go: full log in $(BUILD)/asan/go-test.log"; exit $$st

fuzz: core-fuzz

bench: core-bench
	$(GO_CHECK)
	$(GO_ENV) "$(GO)" test -count=1 -run '^$$' -bench . -benchtime 1x ./...
	@echo "bench: numbers only; make bench-gate compares them with tests/bench/budgets.txt (PLAN 7.7)"

# ---- sample set --------------------------------------------------------------------------

# Runs every Go test named TestSamples* with OKPHOTOS_SAMPLES pointing at the local sample set
# (docs/SAMPLES.md). Without a manifest nothing runs and the target succeeds with a SKIPPED
# line; with STRICT=1 a missing set is a failure. The first test of the run is
# internal/samples.TestSamplesManifest, which checks every file against the manifest.
test-samples: $(CORE_LIB) $(CORE_CLI) $(BUILD)/goldendiff
	$(GO_CHECK)
	@if [ ! -f "$(OKPHOTOS_SAMPLES)/manifest.json" ]; then \
	  if [ "$(STRICT)" = 1 ]; then \
	    echo "test-samples: FAILED: no sample manifest at $(OKPHOTOS_SAMPLES)/manifest.json (STRICT=1)" >&2; exit 1; \
	  fi; \
	  echo "test-samples: SKIPPED: no sample manifest at $(OKPHOTOS_SAMPLES)/manifest.json"; \
	  echo "              (build the set with tools/corpus, or set OKPHOTOS_SAMPLES; STRICT=1 makes this a failure)"; \
	  exit 0; \
	fi; \
	OKPHOTOS_SAMPLES="$(OKPHOTOS_SAMPLES)" OKPHOTOS_SAMPLES_STRICT="$(STRICT)" \
	$(GO_ENV) "$(GO)" test -count=1 -timeout 30m -run '^TestSamples' ./...

# ---- opt-in gates ------------------------------------------------------------------------

# $(call run-named-tests,target,TestPrefix,owner work packages,timeout)
# Runs the Go tests whose names start with TestPrefix. A gate that selected no test would pass
# without checking anything, so that case is reported loudly and fails under STRICT=1.
define run-named-tests
	@names=$$($(GO_ENV) "$(GO)" test -list '^$(2)' ./... 2>/dev/null | grep -c '^$(2)' || true); \
	if [ "$$names" = 0 ]; then \
	  echo "$(1): PLACEHOLDER: no $(2)* tests exist yet; $(3) add them (see the header of this Makefile)"; \
	  if [ "$(STRICT)" = 1 ]; then echo "$(1): FAILED: nothing was tested (STRICT=1)" >&2; exit 1; fi; \
	  exit 0; \
	fi; \
	echo "$(1): running $$names $(2)* test(s)"; \
	$(GO_ENV) "$(GO)" test -count=1 -timeout $(4) -run '^$(2)' -v ./...
endef

# ---- WP-E1: the gate harness (tests/harness, docs/GATES.md) --------------------------------
# okharness runs `go test -json` in a process group of its own with scratch space under
# GATE_SCRATCH (default ~/data/okphotos-scratch), size-checked before and watched during the
# run, removed on success, failure and interrupt; it prints a summary and keeps the raw stream
# in $(BUILD)/gate/. Its variables (GATE_SEED, GATE_RUN, GATE_TIMEOUT, GATE_BUDGET,
# GATE_MIN_FREE, GATE_MAX_SCRATCH, BENCH_REPS, BENCH_ONLY, ...) pass through the environment.
HARNESS     := $(BUILD)/okharness
HARNESS_ENV  = $(GO_ENV) GO="$(GO)" BUILD="$(BUILD)" GATE_TIMEOUT="$(GATE_TIMEOUT)"

$(HARNESS): $(shell find tests/harness -name '*.go' 2>/dev/null) go.mod
	$(GO_CHECK)
	@mkdir -p "$(BUILD)"
	CGO_ENABLED=0 "$(GO)" build -o "$(abspath $(HARNESS))" ./tests/harness

# Every TestGate* in the module (OKPHOTOS_GATE=1; `make test` runs only samples of the
# matrices: internal/storage TestCrashSample, TestFaultSample) plus the tests that
# tests/gate/invariants.txt names, with the coverage of I1-I8 checked. Fails on any failure,
# on zero cases, and on an invariant without a passing test. Replay a run: GATE_SEED=<seed>.
storage-gate: build $(HARNESS)
	@$(HARNESS_ENV) "$(HARNESS)" storage-gate

# The real-mount suite (tests/roots, internal/fsx TestRoots*). Needs three directories:
# OKPHOTOS_TEST_ROOTS=working,picked,backup, or OKPHOTOS_TEST_ROOT_WORKING, _PICKED and
# _BACKUP, or a file named by OKPHOTOS_TEST_ROOTS_FILE; refuses (exit 2) without them. It
# works only inside an okphotos-test-<id>/ folder it creates in each and removes.
test-roots: build $(HARNESS)
	@$(HARNESS_ENV) "$(HARNESS)" test-roots

# The benchmarks against tests/bench/budgets.txt: BENCH_REPS repetitions (default 3), the best
# of them compared, an enforced budget that fails measured again before it counts.
bench-gate: build $(HARNESS) $(CORE_BENCH_BIN)
	@$(HARNESS_ENV) CORE_BENCH_BIN="$(CORE_BENCH_BIN)" "$(HARNESS)" bench-gate

# The CI entry point: plain sh, Linux and macOS (tests/ci.sh).
ci:
	@MAKE="$(MAKE)" sh tests/ci.sh

test-ui: build
	@if [ -x tests/ui/run.sh ]; then \
	  $(GO_ENV) OKPHOTOS_DAEMON="$(abspath $(BUILD))/okphotosd" tests/ui/run.sh; \
	else \
	  echo "test-ui: PLACEHOLDER: tests/ui/run.sh does not exist yet; WP-D1 (mock API) and WP-E2 (Playwright pass) add it"; \
	  if [ "$(STRICT)" = 1 ]; then echo "test-ui: FAILED: nothing was tested (STRICT=1)" >&2; exit 1; fi; \
	fi

# The drive is an import SOURCE only. tools/check-ro-mount.sh refuses to continue unless the
# mount that holds OKPHOTOS_DRIVE is read-only (PLAN 10.1 rule 2); nothing here writes to it.
# The target is opt-in: OKPHOTOS_DRIVE must be given explicitly. The default that
# tools/corpus/corpus.mk sets for its own targets does not count.
# The scratch library goes in a temporary directory below OKPHOTOS_SCRATCH (default ~/data, not
# /, which has little free space), removed afterwards; the test skips when there is not enough
# free space there (internal/ingest TestImportDriveSlice).
test-import-drive: export OKPHOTOS_SCRATCH ?= $(HOME)/data
test-import-drive: build
	$(GO_CHECK)
	@case "$(origin OKPHOTOS_DRIVE)" in \
	  environment*|command*) ;; \
	  *) echo "test-import-drive: opt-in: set OKPHOTOS_DRIVE=/path/to/the/read-only/sample/drive on the command line or in the environment (PLAN 10)" >&2; exit 2;; \
	esac; \
	if [ -z "$(OKPHOTOS_DRIVE)" ]; then echo "test-import-drive: OKPHOTOS_DRIVE is empty" >&2; exit 2; fi
	@tools/check-ro-mount.sh "$(OKPHOTOS_DRIVE)"
	$(call run-named-tests,test-import-drive,TestImportDrive,WP-B5,$(GATE_TIMEOUT))

clean:
	rm -rf "$(BUILD)"

# WP-S0's fragment: sample drive scanner, census and sample picker targets. It may use GO,
# BUILD, GO_ENV and OKPHOTOS_SAMPLES from above.
-include tools/corpus/corpus.mk

# WP-E4's fragments: the Linux tarball, systemd user unit and desktop entry (packaging/), and the
# macOS menu bar app (macos/). Each target fails with a clear message on the other OS.
include packaging/packaging.mk
include macos/macos.mk

# Opt-in OkCore C pilot (pilot/README.md): okcore-pilot, okcore-run, okcore-check, okcore-fixture.
include pilot/pilot.mk

# Opt-in native Linux daemon (native/README.md): native, native-init, native-run, native-check.
include native/native.mk

# Opt-in Go-free offline package of it (native/dist/README): native-dist, native-dist-check.
include native/dist.mk
