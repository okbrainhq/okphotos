# third_party/okcore/sdk.mk - tracked OkCore 0.4.2 vendored SDK resolution and SHA256SUMS pins.
# Included by the root Makefile before pilot/pilot.mk and native/native.mk.
#
# Standalone clone builds always prefer the in-tree uncompressed SDK at:
#   third_party/okcore/<os>-<arch>/
# (never a sibling ../okcore/build/sdk or a stale build/okcore-* copy).
# Explicit overrides OKCORE_SDK=DIR and NATIVE_SDK=DIR (plus NATIVE_SDK_SHA256=<64-hex> or
# OKCORE_SDK_SHA256=<64-hex> for a trusted local SDK) are supported.
#
# Unknown or unshipped platforms never fail at parse time so Go-only targets
# (`make build BACKEND=go`, `make test`, `make core`, `make daemon`) remain independent.

OKCORE_VERSION             := 0.4.2
OKCORE_SUPPORTED_PLATFORMS := darwin-arm64 darwin-x86_64 linux-x86_64 linux-aarch64
OKCORE_VENDOR_ROOT         := $(abspath third_party/okcore)
OKCORE_VERIFY_SDK          := $(OKCORE_VENDOR_ROOT)/verify-sdk.sh

# Host OS/arch detection (overrideable via OKCORE_HOST_OS / OKCORE_HOST_ARCH for testing).
OKCORE_HOST_OS   ?= $(shell uname -s)
OKCORE_HOST_ARCH ?= $(shell uname -m)

OKCORE_PLATFORM :=
ifeq ($(OKCORE_HOST_OS),Darwin)
  ifeq ($(OKCORE_HOST_ARCH),arm64)
    OKCORE_PLATFORM := darwin-arm64
  else ifeq ($(OKCORE_HOST_ARCH),x86_64)
    OKCORE_PLATFORM := darwin-x86_64
  endif
else ifeq ($(OKCORE_HOST_OS),Linux)
  ifeq ($(OKCORE_HOST_ARCH),x86_64)
    OKCORE_PLATFORM := linux-x86_64
  else ifeq ($(OKCORE_HOST_ARCH),aarch64)
    OKCORE_PLATFORM := linux-aarch64
  else ifeq ($(OKCORE_HOST_ARCH),arm64)
    OKCORE_PLATFORM := linux-aarch64
  endif
endif

# Pinned sha256 of each vendored platform's SHA256SUMS manifest.
# Checked BEFORE verifying all files and BEFORE executing anything from the SDK.
# All four platforms ship OkCore 0.4.2 (commit 77381a9); linux-x86_64 and linux-aarch64
# were cross-built with Zig cc 0.14.1 targeting gnu.2.28 glibc (not musl).
OKCORE_SDK_SHA256_darwin-arm64  := a3bbda5dab180cd0d5b63c1ae3cfb1274a16e545ca51b82f6c094c0c96c0f122
OKCORE_SDK_SHA256_darwin-x86_64 := e11fefcfeda193236134dd9816540d25b3f4b040c087eb2f7ec1bf16a925457c
OKCORE_SDK_SHA256_linux-x86_64  := d4eb1a1eae966410534d2e829985ea2d2b1f5af981b342ff13b9c187bdfa0e41
OKCORE_SDK_SHA256_linux-aarch64 := a245bb429419ff65d7e2953b90737222b032957ff51b9298809f12a558d0bffb

OKCORE_VENDOR_SDK    := $(if $(OKCORE_PLATFORM),$(OKCORE_VENDOR_ROOT)/$(OKCORE_PLATFORM),)
OKCORE_PINNED_SHA256 := $(if $(OKCORE_PLATFORM),$(OKCORE_SDK_SHA256_$(OKCORE_PLATFORM)),)

okcore_user_set = $(filter-out undefined default file override automatic,$(origin $(1)))

OKCORE_SDK_USER_SET        := $(if $(call okcore_user_set,OKCORE_SDK),1,0)
NATIVE_SDK_USER_SET        := $(if $(call okcore_user_set,NATIVE_SDK),1,0)
OKCORE_SDK_SHA256_USER_SET := $(if $(call okcore_user_set,OKCORE_SDK_SHA256),1,0)
NATIVE_SDK_SHA256_USER_SET := $(if $(call okcore_user_set,NATIVE_SDK_SHA256),1,0)

# Reject conflicting explicit overrides.
ifeq ($(OKCORE_SDK_USER_SET),1)
ifeq ($(NATIVE_SDK_USER_SET),1)
ifneq ($(if $(OKCORE_SDK),$(abspath $(OKCORE_SDK)),),$(if $(NATIVE_SDK),$(abspath $(NATIVE_SDK)),))
$(error OKCORE_SDK=$(OKCORE_SDK) and NATIVE_SDK=$(NATIVE_SDK) differ; give one of them)
endif
endif
endif

ifeq ($(OKCORE_SDK_SHA256_USER_SET),1)
ifeq ($(NATIVE_SDK_SHA256_USER_SET),1)
ifneq ($(OKCORE_SDK_SHA256),$(NATIVE_SDK_SHA256))
$(error OKCORE_SDK_SHA256=$(OKCORE_SDK_SHA256) and NATIVE_SDK_SHA256=$(NATIVE_SDK_SHA256) differ; give one of them)
endif
endif
endif

# Resolve OKCORE_SDK (used by pilot, and also selects NATIVE_SDK when given explicitly).
ifeq ($(OKCORE_SDK_USER_SET),1)
  override OKCORE_SDK := $(if $(OKCORE_SDK),$(abspath $(OKCORE_SDK)),)
  OKCORE_SDK_SOURCE   := override
else
  OKCORE_SDK          := $(OKCORE_VENDOR_SDK)
  OKCORE_SDK_SOURCE   := vendored
endif

# Resolve NATIVE_SDK (explicit NATIVE_SDK or OKCORE_SDK override, else in-tree vendored SDK).
ifeq ($(NATIVE_SDK_USER_SET),1)
  override NATIVE_SDK := $(if $(NATIVE_SDK),$(abspath $(NATIVE_SDK)),)
  NATIVE_SDK_SOURCE   := override
else ifeq ($(OKCORE_SDK_USER_SET),1)
  NATIVE_SDK          := $(OKCORE_SDK)
  NATIVE_SDK_SOURCE   := override
else
  NATIVE_SDK          := $(OKCORE_VENDOR_SDK)
  NATIVE_SDK_SOURCE   := vendored
endif

# Resolve pinned SHA256SUMS digest (explicit NATIVE_SDK_SHA256 or OKCORE_SDK_SHA256, else platform pin).
ifeq ($(NATIVE_SDK_SHA256_USER_SET),1)
  NATIVE_SDK_PIN := $(NATIVE_SDK_SHA256)
  OKCORE_SDK_PIN := $(NATIVE_SDK_SHA256)
else ifeq ($(OKCORE_SDK_SHA256_USER_SET),1)
  NATIVE_SDK_PIN := $(OKCORE_SDK_SHA256)
  OKCORE_SDK_PIN := $(OKCORE_SDK_SHA256)
else
  NATIVE_SDK_PIN := $(OKCORE_PINNED_SHA256)
  OKCORE_SDK_PIN := $(OKCORE_PINNED_SHA256)
endif
NATIVE_SDK_SHA256 ?= $(NATIVE_SDK_PIN)
OKCORE_SDK_SHA256 ?= $(OKCORE_SDK_PIN)
