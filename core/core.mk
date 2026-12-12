# core/core.mk - the C imaging core: build/libokphoto.a, build/okphotoctl, C tests.
# Included by the root Makefile; also usable alone from the repository root:
#   make -f core/core.mk core         -> build/libokphoto.a + build/okphotoctl
#   make -f core/core.mk core-test    -> build and run every core/tests/test_*.c
#   make -f core/core.mk core-asan    -> the same under ASan + UBSan (build/asan)
#   make -f core/core.mk core-bench   -> build and run every core/tests/bench_*.c
#   make -f core/core.mk core-fuzz    -> build and run every core/tests/fuzz_*.c (needs clang)
#   make -f core/core.mk core-tsan    -> the C tests under ThreadSanitizer (build/tsan)
#   make -f core/core.mk core-neon-check -> compile every *_neon.c for aarch64 (clang --target)
#   make -f core/core.mk core-neon-emul  -> run the NEON kernel tests through a C model of NEON
#
# Sources are found by wildcard, so adding a file needs no edit here:
#   core/src/<dir>/*.c        library sources (core/src/cli/ is the CLI, not the library)
#   core/src/<dir>/*_avx2.c   compiled only on x86-64, with -mavx2 -mfma -ffp-contract=off
#   core/src/<dir>/*_neon.c   compiled only on arm64, with -ffp-contract=off (WP-A6: SIMD
#                             kernels are bit-identical to their scalar reference, so no FMA)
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
    # Apple Clang otherwise fuses scalar multiply-adds, unlike the NEON and Metal kernels.
    CORE_PLATFORM_FLAGS := -D_DARWIN_C_SOURCE -ffp-contract=off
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

.PHONY: core core-test core-asan core-tsan core-neon-check core-neon-emul core-bench core-fuzz core-clean

core: $(CORE_LIB) $(CORE_CLI)

# One export adapter per build. Use the system Metal frameworks by default
# on Mac. Linux CUDA remains opt-in. Switching modes must relink the archive.
METAL ?= $(if $(filter Darwin,$(CORE_UNAME_S)),1,0)
CUDA ?= 0
CUDA_CLANG ?= clang++
GPU_OBJ := $(CORE_OBJDIR)/geometry/export_gpu.o
ifeq ($(METAL),1)
ifneq ($(CORE_UNAME_S),Darwin)
$(error METAL=1 requires macOS)
endif
CORE_FRAMEWORKS := -framework Metal -framework Foundation
LDLIBS_CORE += $(CORE_FRAMEWORKS)
# Embed MSL, not a file path: the CLI and daemon need no shader bundle or
# offline Metal compiler. Only this object is Objective-C.
$(GPU_OBJ): core/src/geometry/export_metal.m $(CORE_OBJDIR)/warp_metal.inc
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_CORE) -I$(CORE_OBJDIR) $(CFLAGS_CORE) $(EXTRA_CFLAGS) -MMD -MP -c $< -o $@
$(CORE_OBJDIR)/warp_metal.inc: core/src/geometry/warp.metal
	@mkdir -p $(@D)
	@xxd -i < $< > $@.tmp && mv $@.tmp $@
endif
$(GPU_OBJ): $(CORE_OBJDIR)/gpu-mode-$(CUDA)-$(METAL)
$(CORE_OBJDIR)/gpu-mode-$(CUDA)-$(METAL):
	@mkdir -p $(@D)
	@rm -f $(@D)/gpu-mode-*
	@touch $@
ifeq ($(CUDA),1)
ifneq ($(CORE_UNAME_S)-$(CORE_UNAME_M),Linux-x86_64)
$(error CUDA=1 requires x86-64 Linux)
endif
$(GPU_OBJ): CPPFLAGS_CORE += -DOKP_CUDA -I$(CORE_OBJDIR)
$(GPU_OBJ): $(CORE_OBJDIR)/warp.inc
$(CORE_OBJDIR)/warp.inc: core/src/geometry/warp.cu
	@mkdir -p $(@D)
	$(CUDA_CLANG) -x cuda --cuda-device-only --cuda-gpu-arch=sm_80 -nocudainc -nocudalib -O3 -ffp-contract=off -S $< -o $@.ptx
	@printf '\0' >> $@.ptx
	@xxd -i < $@.ptx > $@.tmp && mv $@.tmp $@
endif

# Per-ISA kernels, in any directory (the shorter stem wins over the generic rule below).
CORE_AVX2_FLAGS := -mavx2 -mfma -ffp-contract=off
CORE_NEON_FLAGS := -ffp-contract=off
$(CORE_OBJDIR)/%_avx2.o: core/src/%_avx2.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_CORE) $(CFLAGS_CORE) $(CORE_AVX2_FLAGS) $(EXTRA_CFLAGS) -MMD -MP -c $< -o $@

$(CORE_OBJDIR)/%_neon.o: core/src/%_neon.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_CORE) $(CFLAGS_CORE) $(CORE_NEON_FLAGS) $(EXTRA_CFLAGS) -MMD -MP -c $< -o $@

$(CORE_OBJDIR)/%.o: core/src/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_CORE) $(CFLAGS_CORE) $(EXTRA_CFLAGS) -MMD -MP -c $< -o $@

# In particular, do not mix older contract-enabled objects with the Mac kernels.
$(CORE_OBJ) $(CORE_CLI_OBJ): core/core.mk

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

# ThreadSanitizer build of the library and the C tests (WP-A6: the worker pool and everything
# that runs on it), in its own build directory.
core-tsan:
	$(MAKE) -f core/core.mk BUILD=$(BUILD)/tsan OPT="-O1 -g" \
	    EXTRA_CFLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
	    core-test

# The NEON kernels can only run on arm64. On another machine this compiles each *_neon.c for
# aarch64 with clang (freestanding: no aarch64 C library is needed; core/tests/neon_check/
# stands in for <pthread.h>, which the kernel files never call), with -Werror, so a typo or a
# wrong intrinsic in an unexecuted path still fails the build. It proves nothing about the
# results; core/tests/test_simd.c does that on arm64.
NEON_CHECK_CC ?= clang
core-neon-check:
	@command -v $(NEON_CHECK_CC) >/dev/null 2>&1 || { echo "core-neon-check: $(NEON_CHECK_CC) not found" >&2; exit 1; }
	@mkdir -p $(BUILD)/neon-check
	@rc=0; for f in $(CORE_NEON_SRC); do \
	  echo "aarch64 $$f"; \
	  $(NEON_CHECK_CC) --target=aarch64-linux-gnu -ffreestanding -isystem core/tests/neon_check \
	      $(CPPFLAGS_CORE) $(CSTD) $(WARN) -Werror -O2 $(CORE_NEON_FLAGS) -c $$f \
	      -o $(BUILD)/neon-check/$$(basename $$f .c).o || rc=1; \
	done; exit $$rc

# The NEON kernels EXECUTED on a machine that is not arm64: each *_neon.c is compiled against
# core/tests/neon_emul/arm_neon.h, a C model of the intrinsics written from the Arm
# specification, and core/tests/test_simd.c compares them with the scalar kernels bit for bit.
# This checks the kernels' logic (lanes, blends, interleaving, tails, the order of
# operations), not an arm64 compiler or CPU. The forward DCT of WP-A8a (fdct_neon.c) uses
# intrinsics the model does not have and is left out.
CORE_NEON_EMUL_SRC := $(filter-out %/fdct_neon.c,$(filter %_neon.c,$(CORE_ALL_SRC)))
core-neon-emul: $(CORE_LIB)
	@mkdir -p $(BUILD)/neon-emul
	$(CC) $(CPPFLAGS_CORE) -Icore/tests/neon_emul -Icore/tests $(CFLAGS_CORE) $(CORE_NEON_FLAGS) $(EXTRA_CFLAGS) \
	    -DOKP_TEST_NEON_EMUL core/tests/test_simd.c $(CORE_NEON_EMUL_SRC) $(CORE_LIB) $(LDLIBS_CORE) \
	    -o $(BUILD)/neon-emul/test_simd
	$(BUILD)/neon-emul/test_simd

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
	$(FUZZ_CC) $(CPPFLAGS_CORE) $(CSTD) $(WARN) -O1 -g -pthread $(CORE_AVX2_FLAGS) -fsanitize=fuzzer-no-link \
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
	rm -rf "$(CORE_OBJDIR)" "$(CORE_LIB)" "$(CORE_CLI)" "$(BUILD)/core-tests" "$(BUILD)/fuzz" "$(BUILD)/asan" \
	    "$(BUILD)/tsan" "$(BUILD)/neon-check" "$(BUILD)/neon-emul"

# Camera profiles (WP-A3): the generated table core/src/profile/profile_table.c, its stale check
# and the profile tools.
include profiles/profiles.mk

-include $(CORE_OBJ:.o=.d) $(CORE_CLI_OBJ:.o=.d)
