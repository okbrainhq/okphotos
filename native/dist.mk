# native/dist.mk - Go-free offline package of the native Linux daemon (native/dist/README.md).
# Included by the root Makefile AFTER native/native.mk (it uses NATIVE_BIN, NATIVE_SDK, ...).
# Opt-in like native.mk: nothing in build, test, ci or dist depends on these targets. No Go,
# npm or network; the only input from outside the tree is the verified OkCore SDK (NATIVE_SDK).
#
#   make native-dist         $(BUILD)/okphotos-native-linux-x86_64.tar.gz (+ .sha256 beside it):
#                            bin/okphotos-native (stripped), bin/okphotos-native-launch (new
#                            isolated root per start, 127.0.0.1 only), notices, profiles, SHA256SUMS
#   make native-dist-check   the tarball: packaged twice (byte-identical), checksum, then a fresh
#                            extraction in a relocated scratch directory below
#                            $(BUILD)/native/dist-check, served from a synthetic marked root on
#                            127.0.0.1 and stopped (native/dist/smoke.sh)

ifeq ($(NATIVE_BIN),)
$(error native/dist.mk: include it after native/native.mk)
endif

NATIVE_DIST_NAME  := okphotos-native-linux-x86_64
NATIVE_DIST_TAR   := $(BUILD)/$(NATIVE_DIST_NAME).tar.gz
NATIVE_DIST_WORK  := $(NATIVE_OUT)/dist
NATIVE_DIST_FILES := $(sort $(wildcard native/dist/*)) $(sort $(wildcard profiles/*.json)) \
                     profiles/README.md LICENSE.md $(NATIVE_STATIC_DIR)/jetbrains-mono-OFL.txt
# The archive's mtimes: SOURCE_DATE_EPOCH, else the commit time when this tree is a git checkout.
NATIVE_DIST_EPOCH ?= $(or $(SOURCE_DATE_EPOCH),$(shell [ "$$(git rev-parse --show-toplevel 2>/dev/null)" = "$(CURDIR)" ] \
                       && git log -1 --format=%ct 2>/dev/null),0)

native_dist_env = NATIVE_DIST_ROOT=$(call native_sq,$(CURDIR)) NATIVE_DIST_BIN=$(call native_sq,$(abspath $(NATIVE_BIN))) \
  NATIVE_DIST_SDK=$(call native_sq,$(NATIVE_SDK)) NATIVE_DIST_VERSION=$(call native_sq,$(VERSION)) \
  NATIVE_DIST_EPOCH=$(call native_sq,$(NATIVE_DIST_EPOCH)) NATIVE_DIST_STATIC=$(call native_sq,$(abspath $(NATIVE_STATIC_DIR)))

.PHONY: native-dist native-dist-check

native-dist: $(NATIVE_DIST_TAR)

# Rebuilt when the binary, the SDK, the packaged files, the version or the epoch change (content).
$(NATIVE_DIST_WORK)/inputs.stamp: FORCE
	$(call native_stamp,dist $(VERSION) $(NATIVE_DIST_EPOCH),$(NATIVE_DIST_FILES) $(NATIVE_OUT)/sdk.stamp)

$(NATIVE_DIST_TAR): $(NATIVE_BIN) $(NATIVE_OUT)/sdk.stamp $(NATIVE_DIST_WORK)/inputs.stamp
	@$(native_dist_env) sh native/dist/dist.sh $(call native_sq,$(abspath $(NATIVE_DIST_WORK)/a)) $(call native_sq,$(abspath $@))

native-dist-check: $(NATIVE_DIST_TAR)
	@$(native_dist_env) sh native/dist/dist.sh $(call native_sq,$(abspath $(NATIVE_DIST_WORK)/b)) \
	  $(call native_sq,$(abspath $(NATIVE_DIST_WORK)/b/$(NATIVE_DIST_NAME).tar.gz)) >/dev/null
	@cmp $(NATIVE_DIST_TAR) $(NATIVE_DIST_WORK)/b/$(NATIVE_DIST_NAME).tar.gz || { \
	  echo "native-dist-check: packaging twice gave different bytes" >&2; exit 1; }
	@echo "native-dist-check: reproducible"
	@sh native/dist/smoke.sh $(call native_sq,$(abspath $(NATIVE_DIST_TAR))) \
	  $(call native_sq,$(abspath $(NATIVE_OUT))/dist-check) $(call native_sq,$(abspath $(NATIVE_STATIC_DIR))) \
	  $(call native_sq,$(VERSION))
