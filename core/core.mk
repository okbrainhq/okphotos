# core/core.mk - the C imaging core: build/libokphoto.a, build/okphotoctl, C tests.
# Included by the root Makefile; also usable alone from the repository root:
#   make -f core/core.mk core         -> build/libokphoto.a + build/okphotoctl
#   make -f core/core.mk core-test    -> build and run every core/tests/test_*.c
#   make -f core/core.mk core-asan    -> the same under ASan + UBSan (build/asan)
#   make -f core/core.mk core-bench   -> build and run every core/tests/bench_*.c
#   make -f core/core.mk core-fuzz    -> build and run every core/tests/fuzz_*.c (needs clang)
#
# Sources are found by wildcard, so adding a file needs no edit here:
#   core/src/<dir>/*.c        library sources (core/src/cli/ is the CLI, not the library)
#   core/src/simd/*_avx2.c    compiled only on x86-64, with -mavx2 -mfma
#   core/src/simd/*_neon.c    compiled only on arm64
#   core/tests/test_*.c       one unit-test program each; exit status 0 = pass
#   core/tests/bench_*.c      one benchmark program each; exit status 0 = within budget
#   core/tests/fuzz_*.c       one libFuzzer target each (LLVMFuzzerTestOneInput)

CC      ?= cc
AR      ?= ar
BUILD   ?= build
CSTD    := -std=c11
WARN    := -Wall -Wextra -Wshadow -Wformat=2
OPT     ?= -O2 -g

CORE_UNAME_S := $(shell uname -s)
CORE_UNAME_M := $(shell uname -m)
ifeq ($(CORE_UNAME_S),Darwin)
    CORE_PLATFORM_FLAGS := -D_DARWIN_C_SOURCE
else
    CORE_PLATFORM_FLAGS := -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
endif

CPPFLAGS_CORE := $(CORE_PLATFORM_FLAGS) -Icore/include -Icore/src
CFLAGS_CORE   := $(CSTD) $(WARN) $(OPT) -fstack-protector-strong -pthread
LDLIBS_CORE   := -lm -lpthread

CORE_ALL_SRC := $(sort $(wildcard core/src/*/*.c))
CORE_CLI_SRC := $(filter core/src/cli/%,$(CORE_ALL_SRC))
CORE_SRC     := $(filter-out core/src/cli/%,$(CORE_ALL_SRC))
# Per-architecture kernels.
CORE_AVX2_SRC := $(filter %_avx2.c,$(CORE_SRC))
CORE_NEON_SRC := $(filter %_neon.c,$(CORE_SRC))
ifeq ($(filter x86_64 amd64,$(CORE_UNAME_M)),)
    CORE_SRC := $(filter-out $(CORE_AVX2_SRC),$(CORE_SRC))
endif
ifeq ($(filter arm64 aarch64,$(CORE_UNAME_M)),)
    CORE_SRC := $(filter-out $(CORE_NEON_SRC),$(CORE_SRC))
endif

CORE_OBJDIR  := $(BUILD)/core-obj
CORE_OBJ     := $(patsubst core/src/%.c,$(CORE_OBJDIR)/%.o,$(CORE_SRC))
CORE_CLI_OBJ := $(patsubst core/src/%.c,$(CORE_OBJDIR)/%.o,$(CORE_CLI_SRC))
CORE_LIB     := $(BUILD)/libokphoto.a
CORE_CLI     := $(BUILD)/okphotoctl

CORE_TEST_SRC  := $(sort $(wildcard core/tests/test_*.c))
CORE_TEST_BIN  := $(patsubst core/tests/%.c,$(BUILD)/core-tests/%,$(CORE_TEST_SRC))
CORE_BENCH_SRC := $(sort $(wildcard core/tests/bench_*.c))
CORE_BENCH_BIN := $(patsubst core/tests/%.c,$(BUILD)/core-tests/%,$(CORE_BENCH_SRC))
CORE_FUZZ_SRC  := $(sort $(wildcard core/tests/fuzz_*.c))
CORE_FUZZ_BIN  := $(patsubst core/tests/%.c,$(BUILD)/fuzz/%,$(CORE_FUZZ_SRC))
CORE_TEST_HDR  := $(wildcard core/tests/*.h)

FUZZ_CC      ?= clang
FUZZ_SECONDS ?= 30

.PHONY: core core-test core-asan core-bench core-fuzz core-clean

core: $(CORE_LIB) $(CORE_CLI)

$(CORE_OBJDIR)/simd/%_avx2.o: core/src/simd/%_avx2.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_CORE) $(CFLAGS_CORE) -mavx2 -mfma $(EXTRA_CFLAGS) -MMD -MP -c $< -o $@

$(CORE_OBJDIR)/%.o: core/src/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_CORE) $(CFLAGS_CORE) $(EXTRA_CFLAGS) -MMD -MP -c $< -o $@

$(CORE_LIB): $(CORE_OBJ)
	@mkdir -p $(@D)
	@rm -f $@
	$(AR) rcs $@ $^

$(CORE_CLI): $(CORE_CLI_OBJ) $(CORE_LIB)
	$(CC) $(CFLAGS_CORE) $(EXTRA_CFLAGS) $(CORE_CLI_OBJ) $(CORE_LIB) $(LDLIBS_CORE) -o $@

$(BUILD)/core-tests/%: core/tests/%.c $(CORE_LIB) $(CORE_TEST_HDR) core/include/okphoto.h core/src/okp_internal.h
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_CORE) -Icore/tests $(CFLAGS_CORE) $(EXTRA_CFLAGS) $< $(CORE_LIB) $(LDLIBS_CORE) -o $@

core-test: $(CORE_CLI) $(CORE_TEST_BIN)
	@if [ -z "$(CORE_TEST_BIN)" ]; then echo "core-test: no core/tests/test_*.c found" >&2; exit 1; fi
	@rc=0; for t in $(CORE_TEST_BIN); do \
	  echo "=== $$t"; \
	  OKPHOTOS_CTL="$(abspath $(CORE_CLI))" "$$t" || { rc=1; echo "FAILED: $$t"; }; \
	done; \
	if [ $$rc -eq 0 ]; then echo "core-test: all C tests passed"; fi; exit $$rc

# Sanitizer build of the library, the CLI and the C tests, in its own build directory.
core-asan:
	$(MAKE) -f core/core.mk BUILD=$(BUILD)/asan OPT="-O1 -g" \
	    EXTRA_CFLAGS="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer" \
	    core-test

core-bench: $(CORE_BENCH_BIN)
	@if [ -z "$(CORE_BENCH_BIN)" ]; then echo "core-bench: no core/tests/bench_*.c yet"; fi
	@rc=0; for t in $(CORE_BENCH_BIN); do echo "=== $$t"; "$$t" || rc=1; done; exit $$rc

# Fuzz targets are whole-program sanitizer builds (libFuzzer needs clang). Each target runs for
# FUZZ_SECONDS; seeds in core/tests/corpus/<target>/ are used when that directory exists.
# *_avx2.c kernels need -mavx2 -mfma, so they are compiled to objects of their own first.
CORE_FUZZ_SAN      := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
CORE_FUZZ_AVX2_SRC := $(filter $(CORE_AVX2_SRC),$(CORE_SRC))
CORE_FUZZ_AVX2_OBJ := $(patsubst core/src/%.c,$(BUILD)/fuzz/obj/%.o,$(CORE_FUZZ_AVX2_SRC))
$(BUILD)/fuzz/obj/%.o: core/src/%.c
	@mkdir -p $(@D)
	$(FUZZ_CC) $(CPPFLAGS_CORE) $(CSTD) $(WARN) -O1 -g -pthread -mavx2 -mfma -fsanitize=fuzzer-no-link \
	    $(CORE_FUZZ_SAN) -c $< -o $@
$(BUILD)/fuzz/%: core/tests/%.c $(CORE_SRC) $(CORE_FUZZ_AVX2_OBJ) $(CORE_TEST_HDR) core/include/okphoto.h core/src/okp_internal.h
	@mkdir -p $(@D)
	$(FUZZ_CC) $(CPPFLAGS_CORE) $(CSTD) $(WARN) -O1 -g -pthread -fsanitize=fuzzer $(CORE_FUZZ_SAN) \
	    $< $(filter-out $(CORE_FUZZ_AVX2_SRC),$(CORE_SRC)) $(CORE_FUZZ_AVX2_OBJ) $(LDLIBS_CORE) -o $@

core-fuzz:
	@command -v $(FUZZ_CC) >/dev/null 2>&1 || { echo "core-fuzz: $(FUZZ_CC) not found (libFuzzer needs clang)" >&2; exit 1; }
	@if [ -z "$(CORE_FUZZ_SRC)" ]; then echo "core-fuzz: no core/tests/fuzz_*.c found" >&2; exit 1; fi
	$(MAKE) -f core/core.mk BUILD=$(BUILD) FUZZ_CC=$(FUZZ_CC) $(CORE_FUZZ_BIN)
	@rc=0; for t in $(CORE_FUZZ_BIN); do \
	  name=$$(basename $$t); work="$(BUILD)/fuzz/corpus-$$name"; mkdir -p "$$work"; \
	  seeds="core/tests/corpus/$$name"; [ -d "$$seeds" ] || seeds=""; \
	  echo "=== $$name ($(FUZZ_SECONDS) s)"; \
	  "$$t" -max_total_time=$(FUZZ_SECONDS) -print_final_stats=1 -artifact_prefix="$(BUILD)/fuzz/$$name-" \
	      "$$work" $$seeds || { rc=1; echo "FAILED: $$name (input saved as $(BUILD)/fuzz/$$name-crash-*)"; }; \
	done; exit $$rc

core-clean:
	rm -rf "$(CORE_OBJDIR)" "$(CORE_LIB)" "$(CORE_CLI)" "$(BUILD)/core-tests" "$(BUILD)/fuzz" "$(BUILD)/asan"

# Camera profiles (WP-A3): the generated table core/src/profile/profile_table.c, its stale check
# and the profile tools.
include profiles/profiles.mk

-include $(CORE_OBJ:.o=.d) $(CORE_CLI_OBJ:.o=.d)
