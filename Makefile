# OKPhotos: root build, test and run entry points (PLAN.md sections 5 and 10).
#
#   make build             C core (build/libokphoto.a, build/okphotoctl), daemon (build/okphotosd)
#                          and tools (build/goldendiff)
#   make test              QUICK BASELINE: C unit tests + `go vet` + `go test ./...` with scratch
#                          directories. Passing it does NOT mean the gates below pass.
#   make run               build, then start the daemon on 127.0.0.1:$(PORT) with state in var/
#
#   make core-asan         C core and its tests under ASan + UBSan (build/asan)
#   make fuzz              libFuzzer targets core/tests/fuzz_*.c, FUZZ_SECONDS each (needs clang)
#   make bench             benchmarks core/tests/bench_*.c and Go benchmarks (budgets: PLAN 7.7)
#   make test-samples      tests that need the local RAW sample set ($(OKPHOTOS_SAMPLES)).
#                          Skips cleanly when the set is absent; STRICT=1 makes that a failure.
#   make storage-gate      crash and fault matrices, invariants I1-I8 (PLAN 6.12)      [WP-B4, E1]
#   make test-roots        storage flows on the real mounts; needs OKPHOTOS_TEST_ROOTS  [WP-B2, E1]
#   make test-ui           browser pass over the web UI; opt-in                         [WP-D1, E2]
#   make test-import-drive import from the read-only sample drive; needs OKPHOTOS_DRIVE [WP-B5]
#
# How later work packages plug in WITHOUT editing this file:
#   C sources          core/src/<dir>/*.c, found by wildcard (core/core.mk)
#   C tests            core/tests/test_*.c, bench_*.c, fuzz_*.c, found by wildcard
#   Go tests           any package in the module; `make test` runs `go test ./...`
#   sample tests       Go tests named TestSamples*, using internal/samples to find the set
#   gate tests         Go tests named TestGate* that skip unless OKPHOTOS_GATE=1, which only
#                      `make storage-gate` sets (harness: internal/storage/storagetest)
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
	CGO_LDFLAGS="-L$(abspath $(BUILD))" \
	OKPHOTOS_CTL="$(abspath $(CORE_CLI))" \
	OKPHOTOS_GOLDENDIFF="$(abspath $(BUILD))/goldendiff"
GO_CHECK = @test -n "$(GO)" || { echo "Go compiler not found (set GO=/path/to/go or install Go 1.22+)" >&2; exit 1; }
GO_SRC := $(shell find cmd internal tools -type f \( -name '*.go' -o -path '*/static/*' \) -not -path 'tools/corpus/*' 2>/dev/null) go.mod

.PHONY: all build daemon tools test test-go run bench core-asan-go fuzz test-samples \
        storage-gate test-roots test-ui test-import-drive clean

all: build

build: core daemon tools

daemon: $(BUILD)/okphotosd
tools: $(BUILD)/goldendiff

$(BUILD)/okphotosd: $(GO_SRC) $(CORE_LIB)
	$(GO_CHECK)
	@mkdir -p "$(BUILD)"
	$(GO_ENV) "$(GO)" build -o "$(abspath $(BUILD))/okphotosd" ./cmd/okphotosd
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
	    unformatted=$$("$$gofmt" -l cmd internal tools); \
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
	CGO_LDFLAGS="-fsanitize=address,undefined -L$(abspath $(BUILD))/asan" \
	ASAN_OPTIONS="detect_leaks=1" \
	"$(GO)" test -count=1 -v ./internal/imaging/... ./internal/develop/... ./internal/server/... \
	  > "$(BUILD)/asan/go-test.log" 2>&1; st=$$?; \
	  grep -E '^(ok|FAIL|--- FAIL|panic)|LeakSanitizer|AddressSanitizer|runtime error' "$(BUILD)/asan/go-test.log"; \
	  echo "core-asan-go: full log in $(BUILD)/asan/go-test.log"; exit $$st

fuzz: core-fuzz

bench: core-bench
	$(GO_CHECK)
	$(GO_ENV) "$(GO)" test -count=1 -run '^$$' -bench . -benchtime 1x ./...
	@echo "bench: the PLAN 7.7 pass/fail budgets are added by WP-A6 (C) and WP-E1 (CI form)"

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

# The gate tests are named TestGate* and skip unless OKPHOTOS_GATE=1, so `make test` does not
# run them (it runs a sample of both matrices instead: internal/storage TestCrashSample and
# TestFaultSample). The harness is internal/storage/storagetest; WP-E1 adds its TestGate* tests
# (backup round trip) in any package and they are picked up here without editing this file.
storage-gate: export OKPHOTOS_GATE := 1
storage-gate: build
	$(GO_CHECK)
	$(call run-named-tests,storage-gate,TestGate,WP-B4 and WP-E1,$(GATE_TIMEOUT))

test-roots: build
	$(GO_CHECK)
	@if [ -z "$(OKPHOTOS_TEST_ROOTS)" ]; then \
	  echo "test-roots: needs OKPHOTOS_TEST_ROOTS=dirA,dirB,dirC: three scratch directories on the real mounts (PLAN 10)" >&2; exit 2; \
	fi
	$(call run-named-tests,test-roots,TestRoots,WP-B2 and WP-E1,$(GATE_TIMEOUT))

test-ui: build
	@if [ -x tests/ui/run.sh ]; then \
	  OKPHOTOS_DAEMON="$(abspath $(BUILD))/okphotosd" tests/ui/run.sh; \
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
