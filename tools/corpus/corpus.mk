# Sample corpus targets (WP-S0, PLAN.md 10.1). The root Makefile does
#   -include tools/corpus/corpus.mk
# and the fragment also works alone: make -f tools/corpus/corpus.mk corpus-verify
#
# Targets that read the drive (corpus-scan, corpus-pick, corpus-mountcheck)
# refuse to run unless it is mounted read-only. corpus-verify and corpus-test
# never touch the drive.

CORPUS_DIR := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
# Do not change the includer's default goal.
CORPUS_SAVED_GOAL := $(.DEFAULT_GOAL)
CORPUS_BUILD ?= $(CORPUS_DIR)/.build
CORPUS_GO ?= $(CORPUS_DIR)/go.sh
CORPUS_CC ?= cc
CORPUS_CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wshadow -Wformat=2
OKPHOTOS_SAMPLES ?= $(HOME)/data/okphotos-samples
OKPHOTOS_DRIVE ?= /mnt/Arunoda002
# Set to 1 to make corpus-verify re-run LibRaw on every RAW sample.
CORPUS_VERIFY_ORACLE ?= 0

CORPUS_BIN := $(CORPUS_BUILD)/okcorpus
CORPUS_ORACLE := $(CORPUS_BUILD)/okcorpus-oracle
CORPUS_GO_SRC := $(shell find $(CORPUS_DIR) -name '*.go' -not -path '*/.build/*' 2>/dev/null)
CORPUS_C_SRC := $(CORPUS_DIR)/oracle/oracle.c $(CORPUS_DIR)/oracle/sha256.c $(CORPUS_DIR)/oracle/sha256.h

.PHONY: corpus-tools corpus-test corpus-mountcheck corpus-scan corpus-summary corpus-pick \
	corpus-oracle corpus-verify corpus-clean

corpus-tools: $(CORPUS_BIN) $(CORPUS_ORACLE)

$(CORPUS_BIN): $(CORPUS_GO_SRC)
	@mkdir -p $(CORPUS_BUILD)
	$(CORPUS_GO) build -o $(abspath $@) okphotos/tools/corpus/cmd/okcorpus

# LibRaw is a development-time oracle only (PLAN.md 4); it is never linked
# into okphotos.
$(CORPUS_ORACLE): $(CORPUS_C_SRC)
	@mkdir -p $(CORPUS_BUILD)
	$(CORPUS_CC) $(CORPUS_CFLAGS) $$(pkg-config --cflags libraw) -o $@ \
		$(CORPUS_DIR)/oracle/oracle.c $(CORPUS_DIR)/oracle/sha256.c $$(pkg-config --libs libraw)

$(CORPUS_BUILD)/sha256_test: $(CORPUS_DIR)/oracle/sha256_test.c $(CORPUS_DIR)/oracle/sha256.c $(CORPUS_DIR)/oracle/sha256.h
	@mkdir -p $(CORPUS_BUILD)
	$(CORPUS_CC) $(CORPUS_CFLAGS) -o $@ $(CORPUS_DIR)/oracle/sha256_test.c $(CORPUS_DIR)/oracle/sha256.c

# Unit tests: fake mount tables, synthetic TIFFs, picker and manifest checks.
# No sample file and no drive needed.
corpus-test: $(CORPUS_BUILD)/sha256_test
	$(CORPUS_GO) vet okphotos/tools/corpus/...
	$(CORPUS_GO) test okphotos/tools/corpus/...
	$(CORPUS_BUILD)/sha256_test

corpus-mountcheck: $(CORPUS_BIN)
	$(CORPUS_BIN) mountcheck -drive $(OKPHOTOS_DRIVE)

# Header census of the whole drive -> $(OKPHOTOS_SAMPLES)/census/ (local only).
corpus-scan: $(CORPUS_BIN)
	$(CORPUS_BIN) scan -drive $(OKPHOTOS_DRIVE) -out $(OKPHOTOS_SAMPLES)/census

# Aggregate counts only; safe to quote.
corpus-summary: $(CORPUS_BIN)
	$(CORPUS_BIN) summary -census $(OKPHOTOS_SAMPLES)/census/census.jsonl

# Choose, copy and describe the sample set; writes $(OKPHOTOS_SAMPLES)/manifest.json.
corpus-pick: corpus-tools
	$(CORPUS_BIN) pick -drive $(OKPHOTOS_DRIVE) -samples $(OKPHOTOS_SAMPLES) -oracle $(CORPUS_ORACLE)

# Re-run the LibRaw oracle for every RAW sample (no drive needed).
corpus-oracle: corpus-tools
	$(CORPUS_BIN) oracle -samples $(OKPHOTOS_SAMPLES) -oracle $(CORPUS_ORACLE)

# Check the sample set against its manifest (no drive needed).
ifeq ($(CORPUS_VERIFY_ORACLE),1)
corpus-verify: corpus-tools
	$(CORPUS_BIN) verify -samples $(OKPHOTOS_SAMPLES) -oracle $(CORPUS_ORACLE)
else
corpus-verify: $(CORPUS_BIN)
	$(CORPUS_BIN) verify -samples $(OKPHOTOS_SAMPLES)
endif

corpus-clean:
	rm -rf $(CORPUS_BUILD)

.DEFAULT_GOAL := $(CORPUS_SAVED_GOAL)
