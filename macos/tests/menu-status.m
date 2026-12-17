#import "AppConfig.h"
#import "MenuApp.h"
#import "MenuStatus.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(predicate, message) do { if (!(predicate)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, message); return 1; } } while (0)

static BOOL writeExecutable(NSURL *url) {
    NSData *script = [@"#!/bin/sh\nexit 0\n" dataUsingEncoding:NSUTF8StringEncoding];
    if (![script writeToURL:url atomically:YES]) return NO;
    return chmod(url.fileSystemRepresentation, 0755) == 0;
}

static NSURL *makeMockBundle(NSURL *parent, BOOL includeC) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *app = [parent URLByAppendingPathComponent:@"OKPhotos.app" isDirectory:YES];
    NSURL *helpers = [[app URLByAppendingPathComponent:@"Contents" isDirectory:YES]
        URLByAppendingPathComponent:@"Helpers" isDirectory:YES];
    if (![fm createDirectoryAtURL:helpers withIntermediateDirectories:YES attributes:nil error:nil]) return nil;
    if (!writeExecutable([helpers URLByAppendingPathComponent:@"okphotosd"])) return nil;
    if (!writeExecutable([helpers URLByAppendingPathComponent:@"okphotoctl"])) return nil;
    if (includeC && !writeExecutable([helpers URLByAppendingPathComponent:@"okphotos-native"])) return nil;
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

static int testMenuAndPersistence(void) {
    char tmpl[] = "/tmp/okphotos-menu-test.XXXXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL, "mkdtemp scratch directory");
    NSURL *scratch = [NSURL fileURLWithFileSystemRepresentation:dir isDirectory:YES relativeToURL:nil];
    NSFileManager *fm = NSFileManager.defaultManager;
    int rc = 1;
    @try {
        NSURL *incompleteApp = makeMockBundle([scratch URLByAppendingPathComponent:@"incomplete" isDirectory:YES], NO);
        CHECK(incompleteApp != nil, "Create mock incomplete bundle");
        NSString *err = nil;
        CHECK(OPPhotosConfig([NSBundle bundleWithURL:incompleteApp], @[], &err) == nil && [err hasPrefix:@"Incomplete "],
              "Missing okphotos-native must fail cleanly");

        NSURL *mockApp = makeMockBundle([scratch URLByAppendingPathComponent:@"dual" isDirectory:YES], YES);
        CHECK(mockApp != nil, "Create mock dual-backend bundle");
        NSBundle *bundle = [NSBundle bundleWithURL:mockApp];
        NSURL *stateRoot = [scratch URLByAppendingPathComponent:@"app-root" isDirectory:YES];

        err = nil;
        OPConfig *cfg = OPPhotosConfig(bundle, @[@"--state-root", stateRoot.path, @"--port", @"18781"], &err);
        CHECK(cfg != nil && err == nil, "OPPhotosConfig must succeed on fresh --state-root");
        CHECK(cfg.initialBackend == OPBackendGo, "Default backend must be Go");
        CHECK(![fm fileExistsAtPath:stateRoot.path], "Loading default backend must not create state-root");

        NSArray<NSString *> *goCmd = [cfg commandForBackend:OPBackendGo];
        NSArray<NSString *> *cCmd = [cfg commandForBackend:OPBackendC];
        CHECK([goCmd.firstObject hasSuffix:@"/Contents/Helpers/okphotosd"], "Go command must run bundled okphotosd");
        CHECK([cCmd.firstObject hasSuffix:@"/Contents/Helpers/okphotos-native"], "C command must run bundled okphotos-native");
        CHECK([cCmd containsObject:@"--state"] && [cCmd containsObject:@"--cache"] && [cCmd containsObject:@"--port"],
              "C command must pass explicit --state, --cache, and --port");
        CHECK([cCmd containsObject:@"--okdisk-mac-app"] &&
              ![cCmd containsObject:@"--root"] && ![cCmd containsObject:@"--okdisk"] &&
              ![cCmd containsObject:@"--okdisk-from-config"],
              "C command must pass --okdisk-mac-app, never --root, static --okdisk, or CLI --okdisk-from-config");
        CHECK(![goCmd containsObject:@"--okdisk-mac-app"] && ![goCmd containsObject:@"--okdisk-from-config"],
              "Go command must not receive C-only OkDisk flags");
        CHECK([[cCmd subarrayWithRange:NSMakeRange(1, goCmd.count - 1)]
               isEqualToArray:[goCmd subarrayWithRange:NSMakeRange(1, goCmd.count - 1)]],
              "Go and C commands must share identical --state, --cache, and --port arguments");

        NSButton *button = [[NSButton alloc] initWithFrame:NSZeroRect];
        OPConfigureStatusButton(button, @"OKPhotos", OPStatusGlyphCamera);
        OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                              openTitle:@"Open OKPhotos"
                                                                 config:cfg
                                                            configError:nil
                                                             startGrace:5
                                                              stopGrace:2
                                                                 button:button];
        __block int confirms = 0;
        __block int errors = 0;
        __block NSString *lastErrDetail = nil;
        ctrl.confirmSwitch = ^BOOL(OPBackend fromBackend, OPBackend toBackend) {
            (void)fromBackend; (void)toBackend;
            confirms++;
            return YES;
        };
        ctrl.presentError = ^(NSString *title, NSString *detail) {
            (void)title;
            errors++;
            lastErrDetail = detail;
        };

        CHECK(ctrl.backendMenuItem != nil && ctrl.backendMenuItem.submenu != nil, "Backend submenu must exist");
        CHECK([ctrl.backendMenuItem.title isEqualToString:@"Backend"], "Backend submenu title");
        CHECK([ctrl.goBackendItem.title isEqualToString:@"Go"] && [ctrl.cBackendItem.title isEqualToString:@"C"],
              "Backend submenu items must be Go and C");
        CHECK(ctrl.goBackendItem.state == NSControlStateValueOn && ctrl.cBackendItem.state == NSControlStateValueOff,
              "Initial checkmark must be on Go");
        CHECK(ctrl.startItem.enabled && !ctrl.stopItem.enabled && !ctrl.openItem.enabled && ctrl.backendMenuItem.enabled,
              "Stopped menu item enablement");
        CHECK([ctrl.statusItem.title isEqualToString:@"Stopped (Go)"], "Initial status line must show Go");
        CHECK([button.toolTip isEqualToString:@"OKPhotos: Stopped (Go)"], "Initial tooltip must show Go");

        // Selecting already-selected Go while stopped is a no-op.
        [ctrl selectGoBackend:nil];
        CHECK(confirms == 0 && errors == 0 && ![fm fileExistsAtPath:stateRoot.path],
              "Selecting current backend must be a no-op");

        // Switch Go -> C while stopped: no confirmation, stays stopped, persists "c\n".
        [ctrl selectCBackend:nil];
        CHECK(confirms == 0 && errors == 0, "Stopped switch must not prompt for restart");
        CHECK(ctrl.backend == OPBackendC && ctrl.launcher.phase == OPStopped && ctrl.launcher.pid == 0,
              "Stopped switch must keep daemon stopped");
        CHECK(ctrl.goBackendItem.state == NSControlStateValueOff && ctrl.cBackendItem.state == NSControlStateValueOn,
              "Checkmark must move to C");
        CHECK([ctrl.statusItem.title isEqualToString:@"Stopped (C)"], "Status line must update to C");
        CHECK([button.toolTip isEqualToString:@"OKPhotos: Stopped (C)"], "Tooltip must update to C");
        CHECK([ctrl.launcher.command.firstObject hasSuffix:@"/Contents/Helpers/okphotos-native"],
              "Launcher command must update to okphotos-native");
        CHECK(![fm fileExistsAtPath:cfg.stateURL.path], "Persisting backend must not touch daemon STATE");

        struct stat st;
        CHECK(stat(stateRoot.fileSystemRepresentation, &st) == 0 && (st.st_mode & 0777) == 0700, "State root mode 0700");
        CHECK(lstat(cfg.backendPreferenceURL.fileSystemRepresentation, &st) == 0 &&
              S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600, "Backend pref file mode 0600");
        NSString *saved = [NSString stringWithContentsOfURL:cfg.backendPreferenceURL encoding:NSUTF8StringEncoding error:nil];
        CHECK([saved isEqualToString:@"c\n"], "Backend pref file must persist c");

        // Reloading config simulates app restart and restores C.
        err = nil;
        OPConfig *reloaded = OPPhotosConfig(bundle, @[@"--state-root", stateRoot.path, @"--port", @"18781"], &err);
        CHECK(reloaded != nil && reloaded.initialBackend == OPBackendC, "Reloaded config must restore persisted C backend");
        CHECK([reloaded.command.firstObject hasSuffix:@"/Contents/Helpers/okphotos-native"],
              "Reloaded default command must use okphotos-native");
        OPMenuController *ctrl2 = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                               openTitle:@"Open OKPhotos"
                                                                  config:reloaded
                                                             configError:nil
                                                              startGrace:5
                                                               stopGrace:2
                                                                  button:button];
        CHECK(ctrl2.backend == OPBackendC && ctrl2.cBackendItem.state == NSControlStateValueOn &&
              ctrl2.goBackendItem.state == NSControlStateValueOff, "Reloaded menu must checkmark C");
        ctrl2.presentError = ^(NSString *title, NSString *detail) {
            (void)title;
            errors++;
            lastErrDetail = detail;
        };

        // Switch C -> Go while stopped persists "go\n".
        [ctrl2 selectGoBackend:nil];
        CHECK(ctrl2.backend == OPBackendGo && ctrl2.goBackendItem.state == NSControlStateValueOn &&
              ctrl2.cBackendItem.state == NSControlStateValueOff, "Switch back to Go while stopped");
        saved = [NSString stringWithContentsOfURL:reloaded.backendPreferenceURL encoding:NSUTF8StringEncoding error:nil];
        CHECK([saved isEqualToString:@"go\n"], "Backend pref file must persist go");

        // Error case 1: corrupted preference content fails cleanly on load and surfaces in menu.
        CHECK([@"bogus\n" writeToURL:reloaded.backendPreferenceURL atomically:YES encoding:NSUTF8StringEncoding error:nil] &&
              chmod(reloaded.backendPreferenceURL.fileSystemRepresentation, 0600) == 0, "Write bogus pref");
        err = nil;
        CHECK(OPPhotosConfig(bundle, @[@"--state-root", stateRoot.path], &err) == nil && [err containsString:@"invalid"],
              "Corrupted backend preference must fail cleanly");
        OPMenuController *errCtrl = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                                 openTitle:@"Open OKPhotos"
                                                                    config:nil
                                                               configError:err
                                                                startGrace:5
                                                                 stopGrace:2
                                                                    button:button];
        CHECK(!errCtrl.startItem.enabled && !errCtrl.backendMenuItem.enabled &&
              [errCtrl.statusItem.title containsString:@"invalid"], "Config error must disable controls and show visibly");

        // Error case 2: insecure mode (0644) on preference file refused on both load and save.
        CHECK([@"go\n" writeToURL:reloaded.backendPreferenceURL atomically:YES encoding:NSUTF8StringEncoding error:nil] &&
              chmod(reloaded.backendPreferenceURL.fileSystemRepresentation, 0644) == 0, "Set mode 0644");
        err = nil;
        CHECK(OPPhotosConfig(bundle, @[@"--state-root", stateRoot.path], &err) == nil && [err containsString:@"0600"],
              "Mode 0644 preference file must be refused");
        errors = 0; lastErrDetail = nil;
        [ctrl2 selectCBackend:nil];
        CHECK(errors == 1 && [lastErrDetail containsString:@"0600"] && ctrl2.backend == OPBackendGo &&
              ctrl2.goBackendItem.state == NSControlStateValueOn, "Mode 0644 preference file must refuse save visibly");

        // Error case 3: symlinked preference file refused visibly without following it.
        unlink(reloaded.backendPreferenceURL.fileSystemRepresentation);
        NSURL *outside = [scratch URLByAppendingPathComponent:@"outside.txt"];
        CHECK([@"untouched" writeToURL:outside atomically:YES encoding:NSUTF8StringEncoding error:nil], "Create outside target");
        CHECK(symlink(outside.fileSystemRepresentation, reloaded.backendPreferenceURL.fileSystemRepresentation) == 0,
              "Create symlinked backend pref");
        errors = 0; lastErrDetail = nil;
        [ctrl2 selectCBackend:nil];
        CHECK(errors == 1 && [lastErrDetail containsString:@"regular file"] && ctrl2.backend == OPBackendGo,
              "Symlinked preference file must be refused visibly");
        CHECK([[NSString stringWithContentsOfURL:outside encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"untouched"],
              "Symlink target must remain untouched");

        // Error case 4: insecure mode (0755) on state-root refused visibly.
        unlink(reloaded.backendPreferenceURL.fileSystemRepresentation);
        CHECK(chmod(stateRoot.fileSystemRepresentation, 0755) == 0, "Set state-root 0755");
        errors = 0; lastErrDetail = nil;
        [ctrl2 selectCBackend:nil];
        CHECK(errors == 1 && [lastErrDetail containsString:@"0700"] && ctrl2.backend == OPBackendGo,
              "Insecure state-root must refuse save visibly");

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
        if (testMenuAndPersistence() != 0) return 1;
        puts("PASS: OKPhotos status button, Backend submenu, checkmarks, persistence, and error checks");
    }
    return 0;
}
