# core/tests/go_checks.mk - optional offline Go image-quality/reference checkers and goldendiff.
#
# Never required by `make build`, `make test`, `make test-macos`, `make test-sdk`, `make test-ui`,
# or `make ci`. Uses standalone Go modules under core/tests/ and tools/goldendiff/ (standard
# library only; no root go.mod, no Go backend service code).
#
#   make goldendiff       build $(BUILD)/goldendiff (tools/goldendiff)
#   make core-go-test     run unit + golden + export/jpeg/lens/cfa/helper checks (no sample set)
#   make core-go-samples  run sample-set checkers against $(OKPHOTOS_SAMPLES) (STRICT=1 fails if absent)

GO_CHECKS_SAVED_GOAL := $(.DEFAULT_GOAL)
GO_CHECKS_GO         ?= go

.PHONY: goldendiff core-go-test core-go-samples

goldendiff:
	@command -v "$(GO_CHECKS_GO)" >/dev/null 2>&1 || { echo "goldendiff: Go compiler not found (set GO_CHECKS_GO=/path/to/go)" >&2; exit 1; }
	@mkdir -p "$(BUILD)"
	cd tools/goldendiff && CGO_ENABLED=0 "$(GO_CHECKS_GO)" build -o "$(abspath $(BUILD))/goldendiff" .

core-go-test: core goldendiff
	@command -v "$(GO_CHECKS_GO)" >/dev/null 2>&1 || { echo "core-go-test: Go compiler not found (set GO_CHECKS_GO=/path/to/go)" >&2; exit 1; }
	cd tools/goldendiff && CGO_ENABLED=0 "$(GO_CHECKS_GO)" test ./...
	cd core/tests && \
	  CGO_LDFLAGS="-L$(abspath $(BUILD)) $(CORE_FRAMEWORKS)" \
	  OKPHOTOS_CTL="$(abspath $(CORE_CLI))" \
	  OKPHOTOS_GOLDENDIFF="$(abspath $(BUILD))/goldendiff" \
	  "$(GO_CHECKS_GO)" test ./...

core-go-samples: core goldendiff
	@command -v "$(GO_CHECKS_GO)" >/dev/null 2>&1 || { echo "core-go-samples: Go compiler not found (set GO_CHECKS_GO=/path/to/go)" >&2; exit 1; }
	@if [ ! -f "$(OKPHOTOS_SAMPLES)/manifest.json" ]; then \
	  if [ "$(STRICT)" = 1 ]; then \
	    echo "core-go-samples: FAILED: no sample manifest at $(OKPHOTOS_SAMPLES)/manifest.json (STRICT=1)" >&2; exit 1; \
	  fi; \
	  echo "core-go-samples: SKIPPED: no sample manifest at $(OKPHOTOS_SAMPLES)/manifest.json"; \
	else \
	  cd core/tests && \
	    CGO_LDFLAGS="-L$(abspath $(BUILD)) $(CORE_FRAMEWORKS)" \
	    OKPHOTOS_CTL="$(abspath $(CORE_CLI))" \
	    OKPHOTOS_GOLDENDIFF="$(abspath $(BUILD))/goldendiff" \
	    OKPHOTOS_SAMPLES="$(OKPHOTOS_SAMPLES)" \
	    OKPHOTOS_SAMPLES_STRICT="$(STRICT)" \
	    "$(GO_CHECKS_GO)" test -v -run '^TestSamples' ./...; \
	fi

.DEFAULT_GOAL := $(GO_CHECKS_SAVED_GOAL)
