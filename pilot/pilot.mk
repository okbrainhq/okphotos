# pilot/pilot.mk - opt-in OkCore C pilot: a read-only thumbnail grid (pilot/README.md).
# Included by the root Makefile; nothing else depends on these targets.
#
#   make okcore-pilot    build $(BUILD)/okphotos-grid (needs the OkCore SDK, OKCORE_SDK)
#   make okcore-run      seed the pilot fixture if needed, run the grid on 127.0.0.1:$(OKCORE_PORT)
#                        (0 = ephemeral; the URL is the first output line); OKCORE_ROOT=DIR runs
#                        on another pilot root instead
#   make okcore-check    unit + HTTP integration tests; a no-op when nothing they depend on changed
#   make okcore-fixture  seed a fresh pilot root at OKCORE_FIXTURE=/abs/dir (must not exist) with
#                        OKCORE_ASSETS assets (default 500), e.g. for benchmarks
#
# The SDK defaults to the in-tree vendored copy under third_party/okcore/<os>-<arch>/ with its
# per-platform SHA256SUMS manifest digest pinned in third_party/okcore/sdk.mk (override with
# OKCORE_SDK=DIR and OKCORE_SDK_SHA256=<64-hex> or NATIVE_SDK_SHA256=<64-hex>).
# No Go, Python, npm or network. Needs cc, libsqlite3, and for the fixture and tests the sqlite3
# CLI, sha256sum, curl and jq.

ifeq ($(OKCORE_VERIFY_SDK),)
$(error pilot/pilot.mk: include it after third_party/okcore/sdk.mk)
endif

OKCORE_PORT   ?= 0
OKCORE_ROOT   ?=
OKCORE_ASSETS ?= 500
OKCORE_CFLAGS ?= -O2 -g

PILOT_OUT    := $(BUILD)/okcore-pilot
PILOT_GRID   := $(BUILD)/okphotos-grid
PILOT_ROOT   := $(PILOT_OUT)/root
PILOT_MIG    := $(sort $(wildcard internal/catalog/migrations/*.sql))
PILOT_WEB    := pilot/web/index.html pilot/web/app.js pilot/web/app.css
PILOT_SRC    := pilot/src/grid.c pilot/src/grid.h
GRID_MARKER_NAME := OKCORE-PILOT-ROOT
GRID_MARKER_LINE := okphotos-okcore-pilot-root v1
PILOT_CC      = $(CC) -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic -Wshadow \
                $(OKCORE_CFLAGS) -I$(OKCORE_SDK)/include -Ipilot/src
PILOT_LIBS    = $(OKCORE_SDK)/lib/libokcore.a -lsqlite3 -pthread
pilot_sq      = '$(subst ','\'',$(1))'

.PHONY: okcore-pilot okcore-run okcore-check okcore-fixture

okcore-pilot: $(PILOT_GRID)

# Content stamps: $(call pilot_stamp,TEXT,FILES) rewrites $@ only when TEXT or the contents of
# FILES change (not their mtimes), so an edit that keeps an old mtime still rebuilds and retests,
# and an unchanged tree rebuilds nothing.
pilot_stamp = @mkdir -p $(PILOT_OUT); t=$@.tmp.$$$$; { printf '%s\n' $(call pilot_sq,$(1)) && cksum $(2); } \
  > $$t || { rm -f $$t; exit 1; }; if cmp -s $$t $@; then rm -f $$t; else mv -f $$t $@; fi

# Compiler, flags, SDK and sources. Verify the pinned SHA256SUMS digest and all SDK files
# BEFORE executing ok-embed or linking libokcore.a (needs OkCore SDK 0.2.0+).
$(PILOT_OUT)/build.stamp: FORCE
	@sh $(call pilot_sq,$(OKCORE_VERIFY_SDK)) \
	  --sdk $(call pilot_sq,$(OKCORE_SDK)) \
	  --sha256 $(call pilot_sq,$(OKCORE_SDK_PIN)) \
	  --min-version 0.2.0 \
	  --platform $(call pilot_sq,$(OKCORE_PLATFORM)) \
	  --host-os $(call pilot_sq,$(OKCORE_HOST_OS)) \
	  --host-arch $(call pilot_sq,$(OKCORE_HOST_ARCH)) \
	  --source $(call pilot_sq,$(OKCORE_SDK_SOURCE)) \
	  --label okcore
	$(call pilot_stamp,$(PILOT_CC) $(PILOT_LIBS) | $(OKCORE_SDK_PIN),$(call pilot_sq,$(OKCORE_SDK)/SHA256SUMS) pilot/src/main.c $(PILOT_SRC) $(PILOT_WEB))

$(PILOT_OUT)/tests.stamp: FORCE
	$(call pilot_stamp,tests,pilot/tests/unit.c pilot/tests/run.sh)

$(PILOT_OUT)/fixture.stamp: FORCE $(CORE_CLI)
	$(call pilot_stamp,fixture,pilot/fixture/seed.sh $(PILOT_MIG) $(CORE_CLI))

$(PILOT_OUT)/assets.h: $(PILOT_OUT)/build.stamp
	$(OKCORE_SDK)/bin/ok-embed /index.html=pilot/web/index.html /app.js=pilot/web/app.js \
	  /app.css=pilot/web/app.css /ok/ok.css=$(OKCORE_SDK)/web/ok.css /ok/ok.js=$(OKCORE_SDK)/web/ok.js \
	  > $@.tmp && mv -f $@.tmp $@

$(PILOT_GRID): $(PILOT_OUT)/assets.h $(PILOT_OUT)/build.stamp
	$(PILOT_CC) -I$(PILOT_OUT) -o $@ pilot/src/main.c pilot/src/grid.c $(PILOT_LIBS)

$(PILOT_OUT)/unit: $(PILOT_OUT)/build.stamp $(PILOT_OUT)/tests.stamp
	$(PILOT_CC) -o $@ pilot/tests/unit.c pilot/src/grid.c $(PILOT_LIBS)

# The managed fixture (40 assets: several /api/assets pages in the tests), reseeded from scratch
# whenever the seeder, the schema or okphotoctl change, or when the root (its marker, catalog or
# fixture.tsv) is gone, so a deleted fixture never keeps an old check.stamp. Only a real directory
# whose marker starts with the pilot line is removed; anything else at PILOT_ROOT stops the build.
PILOT_ROOT_FILES := OKCORE-PILOT-ROOT fixture.tsv state/catalog/okphotos.db
$(PILOT_OUT)/root.stamp: $(PILOT_OUT)/fixture.stamp $(if $(filter $(words $(PILOT_ROOT_FILES)),$(words \
    $(wildcard $(addprefix $(PILOT_ROOT)/,$(PILOT_ROOT_FILES))))),,FORCE)
	@r=$(call pilot_sq,$(PILOT_ROOT)); rm -f $@; \
	if [ -L "$$r" ] || { [ -e "$$r" ] && ! { [ -d "$$r" ] && [ -f "$$r/$(GRID_MARKER_NAME)" ] && \
	  [ ! -L "$$r/$(GRID_MARKER_NAME)" ] && [ "$$(head -n 1 "$$r/$(GRID_MARKER_NAME)")" = '$(GRID_MARKER_LINE)' ]; }; }; then \
	  echo "okcore: $$r is not a managed pilot root; not removing it (move it away to reseed)" >&2; exit 1; fi; \
	rm -rf "$$r"
	sh pilot/fixture/seed.sh $(CORE_CLI) internal/catalog/migrations $(call pilot_sq,$(PILOT_ROOT)) 40
	@touch $@

okcore-run: $(PILOT_GRID) $(if $(OKCORE_ROOT),,$(PILOT_OUT)/root.stamp)
	@$(PILOT_GRID) --root $(call pilot_sq,$(or $(OKCORE_ROOT),$(PILOT_ROOT))) --port $(OKCORE_PORT)

# Tests run again only when the binary, the tests or the fixture changed (by content, above). The
# C core is built (okphotoctl makes the fixture) but its tests are not run here. The stamp is
# removed first and written only after every test passed, so a failure never leaves a pass.
okcore-check: $(PILOT_OUT)/check.stamp

$(PILOT_OUT)/check.stamp: $(PILOT_GRID) $(PILOT_OUT)/unit $(PILOT_OUT)/root.stamp $(PILOT_OUT)/tests.stamp
	rm -f $@
	rm -rf $(PILOT_OUT)/scratch && mkdir -p $(PILOT_OUT)/scratch
	$(PILOT_OUT)/unit $(PILOT_ROOT) $(PILOT_OUT)/scratch
	sh pilot/tests/run.sh $(PILOT_GRID) $(PILOT_ROOT)
	rm -rf $(PILOT_OUT)/scratch
	@touch $@

okcore-fixture: $(CORE_CLI)
	@test -n "$(OKCORE_FIXTURE)" || { echo "okcore-fixture: set OKCORE_FIXTURE=/abs/new/dir" >&2; exit 2; }
	sh pilot/fixture/seed.sh $(CORE_CLI) internal/catalog/migrations $(call pilot_sq,$(OKCORE_FIXTURE)) $(OKCORE_ASSETS)
