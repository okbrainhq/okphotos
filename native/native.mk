# native/native.mk - the native OkPhotos C daemon, build/okphotos-native (native/README.md).
# Included by the root Makefile; opt-in: nothing in build, test or ci depends on these targets,
# and the Go daemon, its defaults and the OkCore pilot are unchanged. No Go, npm or network.
#
#   make native                  build $(BUILD)/okphotos-native (needs NATIVE_SDK, OkCore 0.4+, and
#                                libcurl >= 7.85 via pkg-config or curl-config for okdisk:// roots)
#   make native-init ROOT=DIR    create a NEW native root at DIR (DIR must not exist)
#   make native-run              create a new isolated root under $(BUILD)/native/run/ and serve
#                                it on 127.0.0.1:$(NATIVE_PORT) (0 = any); first line is the URL
#   make native-check            run native/tests/*.sh (BIN=the binary, HOOKS_BIN=the same
#                                program built with APP_TEST_HOOKS, from the repo root) against
#                                the real SDK; a no-op when nothing they depend on changed
#
# Sources: every native/*.c is compiled (one object each, recompiled only when its content, the
# native/*.h headers, the flags or the SDK change) and linked with libokphoto ($(CORE_LIB)),
# the OkCore SDK's libokcore.a, the system SQLite, zlib, libcurl (pkg-config libcurl >= 7.85: the
# OKDisk client native/od_*.c, native/OKDISK.md) and pthreads. A module file
# native/{library,develop,import,storage,backup}.c also defines APP_HAVE_<MODULE>, so main.c
# dispatches to its <module>_handle (native/app.h). The UI files are the production ones of
# internal/server/static (embedded with the SDK's ok-embed), the schema is every
# internal/catalog/migrations/*.sql (embedded with its sha256).
#
# The SDK is a verified local copy, for example
#   make -C /path/to/okcore/build/sdk fetch DEST=$(abspath build/okcore-0.4.2)

NATIVE_UNAME_S := $(shell uname -s)
NATIVE_UNAME_M := $(shell uname -m)
ifeq ($(NATIVE_UNAME_S),Darwin)
# On macOS, default to a verified sibling ../okcore/build/sdk when present, else build/okcore-0.4.2.
NATIVE_SDK    ?= $(if $(wildcard ../okcore/build/sdk/VERSION),$(abspath ../okcore/build/sdk),$(abspath build/okcore-0.4.2))
# sha256 of the SDK's SHA256SUMS (its manifest, which lists the hash of every SDK file): pinned
# for the macOS arm64 OkCore 0.4.2 SDK. Other Darwin architectures require an explicit reviewed
# NATIVE_SDK_SHA256=<64-hex> pin (never empty).
ifeq ($(NATIVE_UNAME_M),arm64)
NATIVE_SDK_SHA256 ?= cac1b725e3429540329bbb34a8c0b24b349d2217882e51c2c1ee3e63c21c8160
else
NATIVE_SDK_SHA256 ?=
endif
else
NATIVE_SDK    ?= $(abspath build/okcore-0.4.2)
# sha256 of the SDK's SHA256SUMS (its manifest, which lists the hash of every SDK file): the
# Linux OkCore 0.4.2 release this daemon was verified against. Another SDK needs a new pin here
# (or NATIVE_SDK_SHA256=<its manifest sha256> on the command line, never empty).
NATIVE_SDK_SHA256 ?= ddcb39342d7d8e947879f0b17f2596a7bf54cd25e41f10518e7ae83718dc7eb9
endif
# libcurl of the OKDisk client: pkg-config on Linux; on macOS pkg-config if present, else system
# curl-config (never a vendored copy), C build only.
NATIVE_CURL_MIN := 7.85
NATIVE_PKG_CONFIG ?= pkg-config
NATIVE_CURL_CONFIG ?= curl-config
ifeq ($(NATIVE_UNAME_S),Darwin)
NATIVE_CURL_USE_PC := $(shell $(NATIVE_PKG_CONFIG) --exists libcurl 2>/dev/null && echo 1)
ifeq ($(NATIVE_CURL_USE_PC),1)
native_curl_cflags := $(shell $(NATIVE_PKG_CONFIG) --cflags libcurl 2>/dev/null)
native_curl_libs   := $(shell $(NATIVE_PKG_CONFIG) --libs libcurl 2>/dev/null)
native_curl_ver    := $(shell $(NATIVE_PKG_CONFIG) --modversion libcurl 2>/dev/null)
else
native_curl_cflags := $(shell $(NATIVE_CURL_CONFIG) --cflags 2>/dev/null)
native_curl_libs   := $(shell $(NATIVE_CURL_CONFIG) --libs 2>/dev/null)
native_curl_ver    := $(shell $(NATIVE_CURL_CONFIG) --version 2>/dev/null | awk '{print $$2}')
endif
NATIVE_PLAT_FLAGS := -D_DARWIN_C_SOURCE
else
native_curl_cflags := $(shell $(NATIVE_PKG_CONFIG) --cflags libcurl 2>/dev/null)
native_curl_libs   := $(shell $(NATIVE_PKG_CONFIG) --libs libcurl 2>/dev/null)
native_curl_ver    := $(shell $(NATIVE_PKG_CONFIG) --modversion libcurl 2>/dev/null)
NATIVE_PLAT_FLAGS := -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
endif
NATIVE_PORT   ?= 0
NATIVE_CFLAGS ?= -O2 -g

NATIVE_OUT    := $(BUILD)/native
NATIVE_BIN    := $(BUILD)/okphotos-native
NATIVE_SRC    := $(sort $(wildcard native/*.c))
NATIVE_HDR    := $(sort $(wildcard native/*.h))
NATIVE_NAMES  := $(patsubst native/%.c,%,$(NATIVE_SRC))
NATIVE_OBJ    := $(patsubst %,$(NATIVE_OUT)/obj/%.o,$(NATIVE_NAMES))
# The same program with APP_TEST_HOOKS (crash points, driven by environment variables) for
# native-check only; build/okphotos-native never contains them.
NATIVE_HOOKS  := $(NATIVE_OUT)/okphotos-native-hooks
NATIVE_HOBJ   := $(patsubst %,$(NATIVE_OUT)/hobj/%.o,$(NATIVE_NAMES))
NATIVE_TESTS  := $(sort $(wildcard native/tests/*.sh))
NATIVE_MIG    := $(sort $(wildcard internal/catalog/migrations/*.sql))
NATIVE_GEN    := $(NATIVE_OUT)/gen/assets.h $(NATIVE_OUT)/gen/migrations.h $(NATIVE_OUT)/gen/version.h

# internal/server/static.go: every file below static/ whose name (and directories) do not start
# with "." or "_" (go:embed) and whose extension has a type (staticTypes).
NATIVE_STATIC_DIR := internal/server/static
NATIVE_STATIC_EXT := html css js mjs json svg png jpg jpeg webp gif ico woff2 woff ttf txt map
NATIVE_STATIC := $(sort $(filter $(addprefix %.,$(NATIVE_STATIC_EXT)),$(shell find $(NATIVE_STATIC_DIR) \
                   -mindepth 1 \( -name '.*' -o -name '_*' \) -prune -o -type f -print 2>/dev/null)))

native_mod = $(if $(filter native/$(1).c,$(NATIVE_SRC)),-DAPP_HAVE_$(2)=1)
NATIVE_DEFS := $(call native_mod,library,LIBRARY) $(call native_mod,develop,DEVELOP) \
               $(call native_mod,import,IMPORT) $(call native_mod,storage,STORAGE) \
               $(call native_mod,backup,BACKUP)

NATIVE_CC   = $(CC) -std=c11 $(NATIVE_PLAT_FLAGS) -Wall -Wextra -Wpedantic -Wshadow \
              -fstack-protector-strong $(NATIVE_CFLAGS) -pthread -I$(NATIVE_SDK)/include -Icore/include \
              -Inative -I$(NATIVE_OUT)/gen $(native_curl_cflags)
NATIVE_LIBS = $(CORE_LIB) $(NATIVE_SDK)/lib/libokcore.a -lsqlite3 -lz $(native_curl_libs) -lm -pthread $(CORE_FRAMEWORKS)
native_sq   = '$(subst ','\'',$(1))'
native_sha256 = { sha256sum < $(1) 2>/dev/null || shasum -a 256 < $(1); } | cut -c1-64

.PHONY: native native-init native-run native-check
.PRECIOUS: $(NATIVE_OUT)/obj/%.stamp $(NATIVE_OUT)/hobj/%.stamp

native: $(NATIVE_BIN)

# Content stamps: $(call native_stamp,TEXT,FILES) rewrites $@ only when TEXT or the contents of
# FILES change (cksum, not mtimes): an edit with an old mtime still rebuilds, an unchanged tree
# rebuilds nothing.
native_stamp = @mkdir -p $(dir $@); t=$@.tmp.$$$$; { printf '%s\n' $(call native_sq,$(1)) && cksum $(2); } \
  > $$t || { rm -f $$t; exit 1; }; if cmp -s $$t $@; then rm -f $$t; else mv -f $$t $@; fi

# The SDK: a verified 0.4+ copy with <ok/jobs.h>. Its SHA256SUMS stands for all of its files.
# libcurl is checked here too (every object depends on this stamp).
$(NATIVE_OUT)/sdk.stamp: FORCE
	@if [ "$(NATIVE_UNAME_S)" = Darwin ] && [ "$(NATIVE_CURL_USE_PC)" != 1 ]; then \
	  ver='$(native_curl_ver)'; \
	  [ -n "$$ver" ] && awk -v v="$$ver" -v m="$(NATIVE_CURL_MIN)" 'BEGIN { \
	    split(v,a,"."); split(m,b,"."); \
	    if (a[1]+0 > b[1]+0 || (a[1]+0 == b[1]+0 && a[2]+0 >= b[2]+0)) exit 0; exit 1 \
	  }' || { \
	    echo "native: libcurl >= $(NATIVE_CURL_MIN) not found by $(NATIVE_PKG_CONFIG) or $(NATIVE_CURL_CONFIG) (got '$${ver:-none}')" >&2; exit 1; }; \
	else \
	  $(NATIVE_PKG_CONFIG) --atleast-version=$(NATIVE_CURL_MIN) libcurl 2>/dev/null || { \
	    echo "native: libcurl >= $(NATIVE_CURL_MIN) development files not found by $(NATIVE_PKG_CONFIG) (okdisk:// client)" >&2; exit 1; }; \
	fi
	@test -f $(call native_sq,$(NATIVE_SDK)/VERSION) || { \
	  echo "native: no OkCore SDK at $(NATIVE_SDK) (NATIVE_SDK=... or OKCORE_SDK=...). Fetch a local copy, offline:" >&2; \
	  echo "  make -C /path/to/okcore/build/sdk fetch DEST=$(NATIVE_SDK)" >&2; exit 1; }
	@v=$$(cat $(call native_sq,$(NATIVE_SDK)/VERSION)); case "$$v" in 0.0.*|0.1.*|0.2.*|0.3.*) \
	  echo "native: $(NATIVE_SDK) is OkCore SDK $$v; okphotos-native needs 0.4.0+" >&2; exit 1;; esac
	@test -f $(call native_sq,$(NATIVE_SDK)/include/ok/jobs.h) || { \
	  echo "native: $(NATIVE_SDK) has no include/ok/jobs.h" >&2; exit 1; }
	@sh $(call native_sq,$(NATIVE_SDK)/bin/ok-sdk) verify $(call native_sq,$(NATIVE_SDK)) >/dev/null
	@want=$(call native_sq,$(NATIVE_SDK_SHA256)); printf '%s\n' "$$want" | grep -Eqx '[0-9a-f]{64}' || { \
	  echo "native: NATIVE_SDK_SHA256 must be the 64-digit sha256 of the SDK's SHA256SUMS" >&2; exit 1; }; \
	got=$$($(call native_sha256,$(call native_sq,$(NATIVE_SDK)/SHA256SUMS))); [ "$$got" = "$$want" ] || { \
	  echo "native: $(NATIVE_SDK)/SHA256SUMS has sha256 $$got, not the pinned $$want" >&2; \
	  echo "  (NATIVE_SDK_SHA256 in native/native.mk: pass NATIVE_SDK_SHA256=$$got to pin a trusted local SDK)" >&2; exit 1; }
	$(call native_stamp,$(NATIVE_CC) | $(NATIVE_LIBS) | $(NATIVE_SDK_SHA256) | curl $(native_curl_ver),$(call native_sq,$(NATIVE_SDK)/SHA256SUMS))

# Generated headers, each rewritten only when its content changes.
$(NATIVE_OUT)/gen/version.h: FORCE
	@mkdir -p $(dir $@); t=$@.tmp.$$$$; \
	printf '/* Generated by native/native.mk. */\n#define APP_VERSION "%s"\n' $(call native_sq,$(VERSION)) > $$t && \
	if cmp -s $$t $@; then rm -f $$t; else mv -f $$t $@; fi

$(NATIVE_OUT)/static.stamp: FORCE
	$(call native_stamp,$(NATIVE_STATIC),$(NATIVE_STATIC))

$(NATIVE_OUT)/gen/assets.h: $(NATIVE_OUT)/static.stamp $(NATIVE_OUT)/sdk.stamp
	@mkdir -p $(dir $@)
	@test -n "$(filter %/index.html,$(NATIVE_STATIC))" || { echo "native: no $(NATIVE_STATIC_DIR)/index.html" >&2; exit 1; }
	$(NATIVE_SDK)/bin/ok-embed $(foreach f,$(NATIVE_STATIC),/static/$(patsubst $(NATIVE_STATIC_DIR)/%,%,$(f))=$(f)) \
	  > $@.tmp && mv -f $@.tmp $@

# catalog.Migrations: NNNN_name.sql numbered 1..N without gaps; sha256 of the file bytes.
$(NATIVE_OUT)/mig.stamp: FORCE
	$(call native_stamp,migrations,$(NATIVE_MIG))

$(NATIVE_OUT)/gen/migrations.h: $(NATIVE_OUT)/mig.stamp
	@mkdir -p $(dir $@)
	@set -e; t=$@.tmp; n=0; \
	{ echo '/* Generated by native/native.mk from internal/catalog/migrations. Do not edit. */'; \
	  echo 'typedef struct app_migration { int version; const char *name; const char *sha256; const char *sql; } app_migration;'; \
	  for f in $(NATIVE_MIG); do n=$$((n + 1)); b=$${f##*/}; \
	    printf '%s\n' "$$b" | grep -Eq '^[0-9]{4}_[a-z0-9_]+\.sql$$' || { echo "native: bad migration name $$b" >&2; exit 1; }; \
	    [ "$$(printf '%s' "$$b" | cut -c1-4 | sed 's/^0*//')" = "$$n" ] || { echo "native: migration $$b out of sequence" >&2; exit 1; }; \
	    printf 'static const unsigned char app_mig_sql_%d[] = {\n' $$n; \
	    od -An -v -tx1 "$$f" | sed 's/\([0-9a-f][0-9a-f]\)/0x\1,/g'; echo '0x00};'; done; \
	  [ $$n -gt 0 ] || { echo "native: no migrations" >&2; exit 1; }; \
	  echo 'static const app_migration app_migrations[] = {'; n=0; \
	  for f in $(NATIVE_MIG); do n=$$((n + 1)); b=$${f##*/}; \
	    printf '    {%d, "%s", "%s", (const char *)app_mig_sql_%d},\n' $$n "$$b" "$$($(call native_sha256,"$$f"))" $$n; done; \
	  echo '};'; printf '#define APP_MIGRATION_COUNT %d\n' $$n; } > $$t; mv -f $$t $@

# One object per native/*.c. Only main.c sees the module list (APP_HAVE_*) and UI/version
# headers, and only go_migrate.c embeds migrations.h, so adding a module or migration recompiles
# only what depends on it.
native_main = $(if $(filter main,$(1)),$(NATIVE_DEFS))
native_gen  = $(if $(filter main,$(1)),$(NATIVE_OUT)/gen/assets.h $(NATIVE_OUT)/gen/version.h)$(if $(filter go_migrate,$(1)),$(NATIVE_OUT)/gen/migrations.h)
$(NATIVE_OUT)/obj/%.stamp: native/%.c $(NATIVE_OUT)/sdk.stamp FORCE
	$(call native_stamp,$(NATIVE_CC) $(call native_main,$*),$< $(NATIVE_HDR) $(NATIVE_OUT)/sdk.stamp $(call native_gen,$*))
$(NATIVE_OUT)/obj/main.stamp: $(NATIVE_OUT)/gen/assets.h $(NATIVE_OUT)/gen/version.h
$(NATIVE_OUT)/obj/go_migrate.stamp: $(NATIVE_OUT)/gen/migrations.h

$(NATIVE_OUT)/obj/%.o: $(NATIVE_OUT)/obj/%.stamp
	$(NATIVE_CC) $(call native_main,$*) -c -o $@ native/$*.c

$(NATIVE_OUT)/hobj/%.stamp: native/%.c $(NATIVE_OUT)/sdk.stamp FORCE
	$(call native_stamp,hooks $(NATIVE_CC) $(call native_main,$*),$< $(NATIVE_HDR) $(NATIVE_OUT)/sdk.stamp $(call native_gen,$*))
$(NATIVE_OUT)/hobj/main.stamp: $(NATIVE_OUT)/gen/assets.h $(NATIVE_OUT)/gen/version.h
$(NATIVE_OUT)/hobj/go_migrate.stamp: $(NATIVE_OUT)/gen/migrations.h

$(NATIVE_OUT)/hobj/%.o: $(NATIVE_OUT)/hobj/%.stamp
	$(NATIVE_CC) -DAPP_TEST_HOOKS=1 $(call native_main,$*) -c -o $@ native/$*.c

$(NATIVE_OUT)/link.stamp: $(NATIVE_OBJ) $(CORE_LIB) $(NATIVE_OUT)/sdk.stamp FORCE
	$(call native_stamp,link $(NATIVE_LIBS),$(NATIVE_OBJ) $(CORE_LIB) $(call native_sq,$(NATIVE_SDK)/lib/libokcore.a))

$(NATIVE_BIN): $(NATIVE_OUT)/link.stamp
	$(NATIVE_CC) -o $@.tmp $(NATIVE_OBJ) $(NATIVE_LIBS) && mv -f $@.tmp $@

$(NATIVE_OUT)/hlink.stamp: $(NATIVE_HOBJ) $(CORE_LIB) $(NATIVE_OUT)/sdk.stamp FORCE
	$(call native_stamp,hooks link $(NATIVE_LIBS),$(NATIVE_HOBJ) $(CORE_LIB) $(call native_sq,$(NATIVE_SDK)/lib/libokcore.a))

$(NATIVE_HOOKS): $(NATIVE_OUT)/hlink.stamp
	$(NATIVE_CC) -o $@.tmp $(NATIVE_HOBJ) $(NATIVE_LIBS) && mv -f $@.tmp $@

native-init: $(NATIVE_BIN)
	@test -n "$(ROOT)" || { echo "native-init: set ROOT=/path/to/new/root (it must not exist)" >&2; exit 2; }
	$(NATIVE_BIN) init --root $(call native_sq,$(ROOT))

# Always a fresh root, so a run never touches earlier state; the URL is the first stdout line.
native-run: $(NATIVE_BIN)
	@mkdir -p $(NATIVE_OUT)/run && chmod 700 $(NATIVE_OUT)/run && \
	r=$(abspath $(NATIVE_OUT))/run/root-$$(date +%Y%m%d-%H%M%S)-$$$$ && \
	$(NATIVE_BIN) init --root "$$r" >/dev/null && echo "native-run: root $$r" >&2 && \
	exec $(NATIVE_BIN) --root "$$r" --port $(NATIVE_PORT)

# Tests run again only when the binary or the tests changed (by content, above). The SDK's own
# tests are never run here. The stamp is removed first and written only after every test passed.
$(NATIVE_OUT)/tests.stamp: FORCE
	$(call native_stamp,tests,$(NATIVE_TESTS) $(wildcard native/tests/lib/*.sh))

native-check: $(NATIVE_OUT)/check.stamp

$(NATIVE_OUT)/check.stamp: $(NATIVE_BIN) $(NATIVE_HOOKS) $(NATIVE_OUT)/tests.stamp
	@rm -f $@
	@mkdir -p $(NATIVE_OUT)/tmp && chmod 700 $(NATIVE_OUT)/tmp
	@for t in $(NATIVE_TESTS); do echo "native-check: $$t"; \
	  shbin=sh; case "$$(head -n1 "$$t")" in *bash*) shbin=bash;; esac; \
	  TMPDIR=$(call native_sq,$(abspath $(NATIVE_OUT))/tmp) BIN=$(call native_sq,$(abspath $(NATIVE_BIN))) HOOKS_BIN=$(call native_sq,$(abspath $(NATIVE_HOOKS))) \
	  "$$shbin" "$$t" || exit 1; done
	@touch $@
