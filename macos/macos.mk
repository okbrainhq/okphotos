# macos/macos.mk - the macOS menu bar app (WP-E4; OKDisk's build-macos-server and test-macos
# targets, ported). Included by the root Makefile.
#
#   make macos-app            build/OKPhotos.app: launcher + okphotosd (Go) + okphotos-native (C)
#                             + okphotoctl, icon, system dylibs only (otool), signed ad hoc
#                             (included in default macOS `make build`)
#   make test-macos           macos-app, then static bundle checks (plist, icons, dylibs,
#                             signature), the menu/switching checks and the launcher lifecycle
#                             against a relocated copy with both real daemons (no app is opened)
#   make test-macos-menu      the AppKit status button and Backend submenu checks
#   make test-macos-launcher  the launcher lifecycle with stand-in helpers (no core, Go, or SDK build)
#
# Host architecture only (as OKDisk): Go, cc and clang all build for the machine they run on.
# On any other OS these targets stop with a message.

MACOS_TARGETS := macos-app test-macos test-macos-menu test-macos-launcher
.PHONY: $(MACOS_TARGETS)

ifeq ($(HOST_OS),Darwin)

MACOS_DIR     := $(BUILD)/macos
MACOS_APP     := $(BUILD)/OKPhotos.app
MACOS_APP_SIG := $(MACOS_APP)/Contents/_CodeSignature/CodeResources
MACOS_FLAGS   := -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=11.0
MACOS_RUNTIME := macos/Launcher.m macos/AppConfig.m
MACOS_HEADERS := macos/Launcher.h macos/AppConfig.h macos/AppConfigInternal.h
MACOS_MENU    := macos/MenuApp.m macos/MenuStatus.m $(MACOS_RUNTIME)
MACOS_MENU_HEADERS := macos/MenuApp.h macos/MenuStatus.h $(MACOS_HEADERS)

$(MACOS_DIR)/OKPhotos: macos/PhotosApp.m macos/PhotosConfig.m $(MACOS_MENU) $(MACOS_MENU_HEADERS) macos/macos.mk
	@mkdir -p "$(@D)"
	xcrun clang $(MACOS_FLAGS) -framework Cocoa $(filter %.m,$^) -o "$@"

$(MACOS_APP_SIG): $(MACOS_DIR)/OKPhotos $(CORE_CLI) $(BUILD)/okphotosd $(BUILD)/okphotos-native $(BUILD)/version.stamp \
                  macos/bundle.sh macos/assets/render-icon.m macos/macos.mk
	/bin/bash macos/bundle.sh "$(BUILD)" "$(MACOS_DIR)/OKPhotos" "$(CORE_CLI)" "$(BUILD)/okphotosd" "$(BUILD)/okphotos-native" "$(VERSION)"

macos-app: $(MACOS_APP_SIG)

$(MACOS_DIR)/lifecycle: macos/tests/lifecycle.m macos/PhotosConfig.m $(MACOS_MENU) $(MACOS_MENU_HEADERS) macos/macos.mk
	@mkdir -p "$(@D)"
	xcrun clang $(MACOS_FLAGS) -framework Cocoa -Imacos $(filter %.m,$^) -o "$@"

$(MACOS_DIR)/menu-status-test: macos/tests/menu-status.m macos/PhotosConfig.m $(MACOS_MENU) $(MACOS_MENU_HEADERS) macos/macos.mk
	@mkdir -p "$(@D)"
	xcrun clang $(MACOS_FLAGS) -framework Cocoa -Imacos $(filter %.m,$^) -o "$@"

test-macos-menu: $(MACOS_DIR)/menu-status-test
	"$(abspath $(MACOS_DIR))/menu-status-test"

test-macos: macos-app $(MACOS_DIR)/lifecycle test-macos-menu
	/bin/bash macos/tests/bundle-icons.sh "$(abspath $(BUILD))"
	/bin/bash macos/tests/scratch.sh integrated "$(abspath $(BUILD))" "$(abspath $(MACOS_DIR))"

test-macos-launcher: $(MACOS_DIR)/OKPhotos $(MACOS_DIR)/lifecycle
	/bin/bash macos/tests/scratch.sh stand-ins "$(abspath $(BUILD))" "$(abspath $(MACOS_DIR))"

else

$(MACOS_TARGETS):
	@echo "$@: the OKPhotos menu bar app is built on macOS (this is $(HOST_OS)); on Linux: make dist" >&2; exit 2

endif
