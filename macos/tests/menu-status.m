#import "AppConfig.h"
#import "MenuApp.h"
#import "MenuStatus.h"
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(predicate, message) do { if (!(predicate)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, message); return 1; } } while (0)

static BOOL writeExecutable(NSURL *url) {
    NSData *script = [@"#!/bin/sh\nexit 0\n" dataUsingEncoding:NSUTF8StringEncoding];
    if (![script writeToURL:url atomically:YES]) return NO;
    return chmod(url.fileSystemRepresentation, 0755) == 0;
}

static NSURL *makeMockBundle(NSURL *parent, BOOL includeNative, BOOL includeLegacyGo) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *app = [parent URLByAppendingPathComponent:@"OKPhotos.app" isDirectory:YES];
    NSURL *helpers = [[app URLByAppendingPathComponent:@"Contents" isDirectory:YES]
        URLByAppendingPathComponent:@"Helpers" isDirectory:YES];
    if (![fm createDirectoryAtURL:helpers withIntermediateDirectories:YES attributes:nil error:nil]) return nil;
    if (includeNative && !writeExecutable([helpers URLByAppendingPathComponent:@"okphotos-native"])) return nil;
    if (includeLegacyGo) {
        if (!writeExecutable([helpers URLByAppendingPathComponent:@"okphotosd"])) return nil;
        if (!writeExecutable([helpers URLByAppendingPathComponent:@"okphotoctl"])) return nil;
    }
    return app;
}

static int testStatusButton(void) {
    NSButton *button = [[NSButton alloc] initWithFrame:NSZeroRect];
    NSString *name = @"OKPhotos";
    OPConfigureStatusButton(button, name, OPStatusGlyphCamera);
    CHECK(button.title.length == 0 && button.imagePosition == NSImageOnly, "Status button must be icon-only");
    CHECK(button.image != nil && button.image.isTemplate, "Status icon must be a template image");
    CHECK([button.accessibilityLabel isEqualToString:name], "Status button must expose its app name to accessibility");
    CHECK([button.toolTip isEqualToString:[name stringByAppendingString:@": Stopped"]], "Initial tooltip must name the app and state");
    OPSetStatusButtonDetail(button, name, @"Running");
    CHECK([button.toolTip isEqualToString:[name stringByAppendingString:@": Running"]], "Tooltip must refresh without losing the app name");
    CHECK([button.accessibilityLabel isEqualToString:name], "A status change must preserve the accessibility label");
    NSData *buttonIcon = button.image.TIFFRepresentation;
    CHECK(buttonIcon.length > 0, "Status icon must render");
    NSImage *fallback = OPStatusImage(OPStatusGlyphCamera, NO);
    NSData *bitmap = fallback.TIFFRepresentation;
    CHECK(fallback.isTemplate && bitmap.length > 0, "Fallback glyph must also render as a template image");
    return 0;
}

static int testMenuAndConfig(void) {
    char tmpl[] = "/tmp/okphotos-menu-test.XXXXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL, "mkdtemp scratch directory");
    NSURL *scratch = [NSURL fileURLWithFileSystemRepresentation:dir isDirectory:YES relativeToURL:nil];
    NSFileManager *fm = NSFileManager.defaultManager;
    int rc = 1;
    @try {
        // A bundle with only legacy Go helpers and no okphotos-native must fail cleanly (no Go fallback).
        NSURL *incompleteApp = makeMockBundle([scratch URLByAppendingPathComponent:@"incomplete" isDirectory:YES], NO, YES);
        CHECK(incompleteApp != nil, "Create mock incomplete bundle");
        NSString *err = nil;
        CHECK(OPPhotosConfig([NSBundle bundleWithURL:incompleteApp], @[], &err) == nil && [err hasPrefix:@"Incomplete "],
              "Missing okphotos-native must fail cleanly with no Go fallback");

        // A native-only bundle (only okphotos-native, no okphotosd/okphotoctl) must succeed.
        NSURL *mockApp = makeMockBundle([scratch URLByAppendingPathComponent:@"native" isDirectory:YES], YES, NO);
        CHECK(mockApp != nil, "Create mock native-only bundle");
        NSBundle *bundle = [NSBundle bundleWithURL:mockApp];
        NSURL *stateRoot = [scratch URLByAppendingPathComponent:@"app-root" isDirectory:YES];

        err = nil;
        OPConfig *cfg = OPPhotosConfig(bundle, @[@"--state-root", stateRoot.path, @"--port", @"18781"], &err);
        CHECK(cfg != nil && err == nil, "OPPhotosConfig must succeed on fresh --state-root");
        CHECK(cfg.port == 18781, "Parsed port must match --port");
        CHECK(![fm fileExistsAtPath:stateRoot.path], "Loading config must not create state-root");
        CHECK([cfg.command.firstObject hasSuffix:@"/Contents/Helpers/okphotos-native"],
              "Command must run bundled okphotos-native");
        CHECK([cfg.command containsObject:@"--state"] && [cfg.command containsObject:@"--cache"] &&
              [cfg.command containsObject:@"--port"],
              "Command must pass explicit --state, --cache, and --port");
        CHECK([cfg.command containsObject:@"--okdisk-mac-app"] &&
              ![cfg.command containsObject:@"--root"] && ![cfg.command containsObject:@"--okdisk"] &&
              ![cfg.command containsObject:@"--okdisk-from-config"],
              "Command must pass --okdisk-mac-app, never --root, static --okdisk, or CLI --okdisk-from-config");
        CHECK([cfg.stateURL.path isEqualToString:[stateRoot URLByAppendingPathComponent:@"state" isDirectory:YES].path] &&
              [cfg.cacheURL.path isEqualToString:[stateRoot URLByAppendingPathComponent:@"cache" isDirectory:YES].path],
              "Scratch stateURL and cacheURL must live below --state-root");

        // Leftover legacy backend preference files (go/bogus) must be ignored cleanly.
        NSURL *legacyRoot = [scratch URLByAppendingPathComponent:@"legacy-root" isDirectory:YES];
        CHECK([fm createDirectoryAtURL:legacyRoot withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions: @0700} error:nil],
              "Create legacy root");
        NSURL *legacyPref = [legacyRoot URLByAppendingPathComponent:@"backend"];
        CHECK([@"go\n" writeToURL:legacyPref atomically:YES encoding:NSUTF8StringEncoding error:nil],
              "Write legacy go preference file");
        err = nil;
        OPConfig *legacyCfg = OPPhotosConfig(bundle, @[@"--state-root", legacyRoot.path], &err);
        CHECK(legacyCfg != nil && err == nil &&
              [legacyCfg.command.firstObject hasSuffix:@"/Contents/Helpers/okphotos-native"],
              "Legacy backend preference file must be ignored and always use okphotos-native");

        NSButton *button = [[NSButton alloc] initWithFrame:NSZeroRect];
        OPConfigureStatusButton(button, @"OKPhotos", OPStatusGlyphCamera);
        OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                              openTitle:@"Open OKPhotos"
                                                                 config:cfg
                                                            configError:nil
                                                             startGrace:5
                                                              stopGrace:2
                                                                 button:button];

        for (NSMenuItem *item in ctrl.menu.itemArray) {
            CHECK(![item.title isEqualToString:@"Backend"] && item.submenu == nil,
                  "Menu must not expose any Backend submenu");
        }
        CHECK(ctrl.startItem.enabled && !ctrl.stopItem.enabled && !ctrl.openItem.enabled && !ctrl.logItem.enabled,
              "Stopped menu item enablement");
        CHECK([ctrl.statusItem.title isEqualToString:@"Stopped"], "Initial status line must be plain Stopped");
        CHECK([button.toolTip isEqualToString:@"OKPhotos: Stopped"], "Initial tooltip must be plain Stopped");
        CHECK([ctrl.launcher.command.firstObject hasSuffix:@"/Contents/Helpers/okphotos-native"],
              "Launcher command must use okphotos-native");

        // Config error must disable all controls and surface visibly in status item and tooltip.
        OPMenuController *errCtrl = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                                 openTitle:@"Open OKPhotos"
                                                                    config:nil
                                                               configError:@"Incomplete OKPhotos bundle (okphotos-native missing)"
                                                                startGrace:5
                                                                 stopGrace:2
                                                                    button:button];
        CHECK(!errCtrl.startItem.enabled && !errCtrl.stopItem.enabled &&
              !errCtrl.openItem.enabled && !errCtrl.logItem.enabled,
              "Config error must disable all controls");
        CHECK([errCtrl.statusItem.title containsString:@"okphotos-native"] &&
              [button.toolTip containsString:@"okphotos-native"],
              "Config error must appear in status line and tooltip");

        rc = 0;
    } @finally {
        chmod(scratch.fileSystemRepresentation, 0700);
        [fm removeItemAtURL:scratch error:nil];
    }
    return rc;
}

int main(void) {
    @autoreleasepool {
        umask(0077);
        // Exercise real AppKit button and menu without creating a status item or running the app.
        [NSApplication sharedApplication];
        if (testStatusButton() != 0) return 1;
        if (testMenuAndConfig() != 0) return 1;
        puts("PASS: OKPhotos status button, config, and menu controller checks");
    }
    return 0;
}
