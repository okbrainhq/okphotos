# packaging/packaging.mk - Linux release targets (WP-E4), included by the root Makefile.
#
#   make dist        build/dist/okphotos-$(VERSION)-linux-<arch>.tar.gz (packaging/dist.sh)
#   make test-dist   the tarball twice (byte-identical), then install into a scratch prefix, run
#                    the installed daemon the way its systemd unit does, import a file through
#                    okphotoctl, SIGTERM within the unit's timeout, uninstall (packaging/test-dist.sh)
#   make check-libs  the shared-library gate on build/okphotosd and build/okphotoctl
#
# All three are Linux only: elsewhere they fail (dist, check-libs) or report SKIPPED (test-dist,
# so that `make ci` on a Mac shows the step as skipped instead of failed).

DIST_DIR ?= $(BUILD)/dist

.PHONY: dist test-dist check-libs

dist:
	@if [ "$$(uname -s)" != Linux ]; then \
	  echo "dist: the Linux tarball is built on Linux; on macOS use 'make macos-app'" >&2; exit 2; \
	fi
	@MAKE="$(MAKE)" GO="$(GO)" VERSION="$(VERSION)" sh packaging/dist.sh "$(DIST_DIR)"

test-dist:
	@if [ "$$(uname -s)" != Linux ]; then \
	  echo "test-dist: SKIPPED: the Linux package is tested on Linux (on macOS: make test-macos)"; \
	  if [ "$(STRICT)" = 1 ]; then echo "test-dist: FAILED: not Linux (STRICT=1)" >&2; exit 1; fi; \
	  exit 0; \
	fi
	@MAKE="$(MAKE)" GO="$(GO)" VERSION="$(VERSION)" sh packaging/test-dist.sh

check-libs: $(BUILD)/okphotosd $(CORE_CLI)
	@if [ "$$(uname -s)" != Linux ]; then \
	  echo "check-libs: Linux only; the macOS build checks with otool (Makefile, macos/bundle.sh)" >&2; exit 2; \
	fi
	@sh packaging/check-libs.sh "$(BUILD)/okphotosd" "$(CORE_CLI)"
