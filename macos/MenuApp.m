#import <Cocoa/Cocoa.h>
#import "Launcher.h"
#import "MenuApp.h"
#include <signal.h>
#include <sys/stat.h>

// okphotosd opens (and may migrate or recover) its catalog before it listens, and its graceful
// shutdown takes up to 30 s (jobs cancelled, requests finished) plus closing the catalog. These
// match the systemd unit (packaging/linux/okphotos.service: TimeoutStartSec, TimeoutStopSec).
static const NSTimeInterval OPStartGrace = 120, OPStopGrace = 45;

static void activateAppForAlert(void) {
#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
        [NSApp activate];
        return;
    }
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
}

@implementation OPMenuController {
    NSString *_name;
    NSString *_configError;
    OPConfig *_config;
    NSButton *_button;
    OPBackend _pendingBackend;
    BOOL _confirmingSwitch;
    BOOL _startingAfterSwitch;
    BOOL _quitting;
    BOOL _notifiedQuit;
}

- (NSMenuItem *)addItem:(NSString *)title action:(SEL)action to:(NSMenu *)menu {
    NSMenuItem *item = [menu addItemWithTitle:title action:action keyEquivalent:@""];
    item.target = self;
    return item;
}

- (instancetype)initWithName:(NSString *)name
                   openTitle:(NSString *)openTitle
                      config:(OPConfig *)config
                 configError:(NSString *)configError
                  startGrace:(NSTimeInterval)startGrace
                   stopGrace:(NSTimeInterval)stopGrace
                      button:(NSButton *)button {
    self = [super init];
    if (!self) return nil;
    _name = [name copy];
    _config = config;
    _configError = [configError copy];
    _button = button;
    _backend = config ? config.initialBackend : OPBackendGo;

    _menu = [[NSMenu alloc] initWithTitle:_name];
    _menu.autoenablesItems = NO;
    _statusItem = [self addItem:@"Stopped" action:NULL to:_menu];
    _statusItem.enabled = NO;
    [_menu addItem:NSMenuItem.separatorItem];
    _startItem = [self addItem:@"Start" action:@selector(start:) to:_menu];
    _stopItem = [self addItem:@"Stop" action:@selector(stop:) to:_menu];
    _openItem = [self addItem:openTitle action:@selector(openUI:) to:_menu];

    _backendMenuItem = [[NSMenuItem alloc] initWithTitle:@"Backend" action:NULL keyEquivalent:@""];
    NSMenu *backendMenu = [[NSMenu alloc] initWithTitle:@"Backend"];
    backendMenu.autoenablesItems = NO;
    _goBackendItem = [self addItem:OPBackendDisplayName(OPBackendGo) action:@selector(selectGoBackend:) to:backendMenu];
    _cBackendItem = [self addItem:OPBackendDisplayName(OPBackendC) action:@selector(selectCBackend:) to:backendMenu];
    _backendMenuItem.submenu = backendMenu;
    [_menu addItem:_backendMenuItem];

    _logItem = [self addItem:@"Show Service Log" action:@selector(showLog:) to:_menu];

    if (_config) {
        _launcher = [[OPLauncher alloc] initWithRoot:_config.root
                                                port:_config.port
                                             command:[_config commandForBackend:_backend]
                                          startGrace:startGrace
                                           stopGrace:stopGrace];
        __weak OPMenuController *weakSelf = self;
        _launcher.changed = ^{ [weakSelf handleLauncherChange]; };
    }
    [self refresh];
    return self;
}

- (void)startInitial {
    if (_launcher && !_quitting) [_launcher start];
}

- (void)reportErrorWithTitle:(NSString *)title detail:(NSString *)detail {
    _errorMessage = [detail copy];
    [self refresh];
    if (self.presentError) self.presentError(title, detail);
}

- (NSString *)formattedStatusTitle {
    if (!_config || !_launcher) return _configError ?: @"Configuration error";
    if (_switching) {
        return [NSString stringWithFormat:@"Switching to %@…", OPBackendDisplayName(_pendingBackend)];
    }
    NSString *backendName = OPBackendDisplayName(_backend);
    if (_errorMessage.length > 0) {
        if (_launcher.phase == OPReady) {
            return [NSString stringWithFormat:@"%@ (%@) — %@", _launcher.detail, backendName, _errorMessage];
        }
        return [NSString stringWithFormat:@"%@ (%@)", _errorMessage, backendName];
    }
    return [NSString stringWithFormat:@"%@ (%@)", _launcher.detail, backendName];
}

- (void)refresh {
    BOOL hasConfig = (_config != nil && _launcher != nil);
    OPPhase phase = hasConfig ? _launcher.phase : OPFailed;
    BOOL busy = _quitting || _switching || _confirmingSwitch || phase == OPStopping;

    NSString *statusTitle = [self formattedStatusTitle];
    _statusItem.title = statusTitle;
    if (_button) OPSetStatusButtonDetail(_button, _name, statusTitle);

    _startItem.enabled = hasConfig && !busy && (phase == OPStopped || phase == OPFailed);
    _stopItem.enabled = hasConfig && !busy && (phase == OPReady || phase == OPStarting);
    _openItem.enabled = hasConfig && !busy && phase == OPReady;
    _logItem.enabled = hasConfig && [NSFileManager.defaultManager fileExistsAtPath:_launcher.logURL.path];

    _backendMenuItem.enabled = hasConfig && !busy;
    _goBackendItem.enabled = hasConfig && !busy;
    _cBackendItem.enabled = hasConfig && !busy;
    _goBackendItem.state = (_backend == OPBackendGo) ? NSControlStateValueOn : NSControlStateValueOff;
    _cBackendItem.state = (_backend == OPBackendC) ? NSControlStateValueOn : NSControlStateValueOff;
}

- (void)handleLauncherChange {
    if (_quitting) {
        _switching = NO;
        _startingAfterSwitch = NO;
        [self refresh];
        if (_launcher.pid == 0 && !_notifiedQuit) {
            _notifiedQuit = YES;
            if (self.didFinishQuit) self.didFinishQuit();
        }
        return;
    }

    if (_switching && _launcher.pid == 0) {
        OPBackend target = _pendingBackend;
        _switching = NO;
        if (_launcher.phase != OPStopped) {
            NSString *reason = _launcher.detail ?: @"Previous service did not stop cleanly";
            [self reportErrorWithTitle:[NSString stringWithFormat:@"Could not switch to %@ backend", OPBackendDisplayName(target)]
                                detail:reason];
            return;
        }
        NSString *saveError = nil;
        if (![_config savePersistedBackend:target error:&saveError]) {
            [self reportErrorWithTitle:@"Cannot save backend preference"
                                detail:saveError ?: @"Cannot save backend preference"];
            return;
        }
        if (![_launcher setCommand:[_config commandForBackend:target]]) {
            [self reportErrorWithTitle:@"Cannot switch backend" detail:@"Service is busy; try again once stopped"];
            return;
        }
        _backend = target;
        _startingAfterSwitch = YES;
        [self refresh];
        [_launcher start];
        return;
    }

    if (_launcher.phase == OPReady) {
        _startingAfterSwitch = NO;
        _errorMessage = nil;
    } else if (_launcher.phase == OPFailed && _startingAfterSwitch) {
        _startingAfterSwitch = NO;
        NSString *detail = _launcher.detail ?: @"See service log";
        [self reportErrorWithTitle:[NSString stringWithFormat:@"%@ backend failed to start", OPBackendDisplayName(_backend)]
                            detail:detail];
        return;
    } else if (_launcher.phase == OPStopped) {
        _startingAfterSwitch = NO;
    }

    [self refresh];
}

- (void)start:(id)sender {
    (void)sender;
    if (!_launcher || _quitting || _switching || _confirmingSwitch || _launcher.phase == OPStopping) return;
    _errorMessage = nil;
    _startingAfterSwitch = NO;
    [_launcher start];
}

- (void)stop:(id)sender {
    (void)sender;
    if (!_launcher || _quitting || _switching || _confirmingSwitch) return;
    _errorMessage = nil;
    _startingAfterSwitch = NO;
    [_launcher stop];
}

- (void)openUI:(id)sender {
    (void)sender;
    if (!_launcher || _quitting || _switching || _confirmingSwitch) return;
    NSURL *url = [_launcher browserURL];
    if (url && ![NSWorkspace.sharedWorkspace openURL:url]) NSBeep();
}

- (void)showLog:(id)sender {
    (void)sender;
    if (!_launcher) return;
    [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[_launcher.logURL]];
}

- (void)selectGoBackend:(id)sender {
    (void)sender;
    [self selectBackend:OPBackendGo];
}

- (void)selectCBackend:(id)sender {
    (void)sender;
    [self selectBackend:OPBackendC];
}

- (void)selectBackend:(OPBackend)target {
    if (!_config || !_launcher || _quitting || _switching || _confirmingSwitch || _launcher.phase == OPStopping) return;
    if (target == _backend) return;

    _errorMessage = nil;
    NSString *prefError = nil;
    if (![_config validateBackendPersistence:&prefError]) {
        [self reportErrorWithTitle:@"Cannot save backend preference"
                            detail:prefError ?: @"Cannot save backend preference"];
        return;
    }

    if (_launcher.pid == 0) {
        NSString *saveError = nil;
        if (![_config savePersistedBackend:target error:&saveError]) {
            [self reportErrorWithTitle:@"Cannot save backend preference"
                                detail:saveError ?: @"Cannot save backend preference"];
            return;
        }
        if (![_launcher setCommand:[_config commandForBackend:target]]) {
            [self reportErrorWithTitle:@"Cannot switch backend" detail:@"Service is busy; try again once stopped"];
            return;
        }
        [_launcher resetToStopped];
        _backend = target;
        _startingAfterSwitch = NO;
        [self refresh];
        return;
    }

    _confirmingSwitch = YES;
    [self refresh];
    BOOL confirmed = self.confirmSwitch ? self.confirmSwitch(_backend, target) : YES;
    _confirmingSwitch = NO;

    if (!confirmed || _quitting) {
        [self refresh];
        return;
    }

    if (_launcher.phase == OPStopping) {
        [self refresh];
        return;
    }

    if (_launcher.pid == 0) {
        BOOL wasStopped = (_launcher.phase == OPStopped);
        NSString *saveError = nil;
        if (![_config savePersistedBackend:target error:&saveError]) {
            [self reportErrorWithTitle:@"Cannot save backend preference"
                                detail:saveError ?: @"Cannot save backend preference"];
            return;
        }
        if (![_launcher setCommand:[_config commandForBackend:target]]) {
            [self reportErrorWithTitle:@"Cannot switch backend" detail:@"Service is busy; try again once stopped"];
            return;
        }
        _backend = target;
        if (wasStopped) {
            [_launcher resetToStopped];
            _startingAfterSwitch = NO;
            [self refresh];
        } else {
            _startingAfterSwitch = YES;
            [self refresh];
            [_launcher start];
        }
        return;
    }

    _switching = YES;
    _pendingBackend = target;
    _startingAfterSwitch = NO;
    [self refresh];
    [_launcher stop];
}

- (BOOL)beginQuit {
    if (!_launcher || !_launcher.pid) return YES;
    _quitting = YES;
    _switching = NO;
    _startingAfterSwitch = NO;
    [_launcher stop];
    [self refresh];
    return _launcher.pid == 0;
}

@end

@interface OPMenuApp : NSObject <NSApplicationDelegate>
- (instancetype)initWithName:(NSString *)name openTitle:(NSString *)openTitle makeConfig:(OPConfigFactory)makeConfig glyph:(OPStatusGlyph)glyph;
@end

@implementation OPMenuApp {
    NSString *_name, *_openTitle;
    OPConfigFactory _makeConfig;
    OPStatusGlyph _glyph;
    NSStatusItem *_item;
    OPMenuController *_controller;
    dispatch_source_t _term, _interrupt;
}

- (instancetype)initWithName:(NSString *)name openTitle:(NSString *)openTitle makeConfig:(OPConfigFactory)makeConfig glyph:(OPStatusGlyph)glyph {
    self = [super init];
    if (self) {
        _name = [name copy];
        _openTitle = [openTitle copy];
        _makeConfig = makeConfig;
        _glyph = glyph;
    }
    return self;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    NSBundle *bundle = NSBundle.mainBundle;
    NSString *error = nil;
    NSArray *args = NSProcessInfo.processInfo.arguments;
    OPConfig *config = _makeConfig(bundle, [args subarrayWithRange:NSMakeRange(1, args.count - 1)], &error);
    _item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
    OPConfigureStatusButton(_item.button, _name, _glyph);

    _controller = [[OPMenuController alloc] initWithName:_name
                                               openTitle:_openTitle
                                                  config:config
                                             configError:error
                                              startGrace:OPStartGrace
                                               stopGrace:OPStopGrace
                                                  button:_item.button];

    NSString *appName = _name;
    _controller.confirmSwitch = ^BOOL(OPBackend fromBackend, OPBackend toBackend) {
        activateAppForAlert();
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = [NSString stringWithFormat:@"Switch %@ backend to %@?", appName, OPBackendDisplayName(toBackend)];
        alert.informativeText = toBackend == OPBackendC
            ? [NSString stringWithFormat:@"%@ will gracefully stop the running %@ daemon and restart using the C daemon on the same library. Existing configured okdisk:// folders reconnect automatically; open OKPhotos from the menu bar to add or change okdisk:// folders in Settings.", appName, OPBackendDisplayName(fromBackend)]
            : [NSString stringWithFormat:@"%@ will gracefully stop the running %@ daemon and restart using the Go daemon on the same library.", appName, OPBackendDisplayName(fromBackend)];
        [alert addButtonWithTitle:@"Switch and Restart"];
        [alert addButtonWithTitle:@"Cancel"];
        return [alert runModal] == NSAlertFirstButtonReturn;
    };
    _controller.presentError = ^(NSString *title, NSString *detail) {
        NSLog(@"%@: %@: %@", appName, title, detail);
        [NSRunLoop.mainRunLoop performInModes:@[NSRunLoopCommonModes] block:^{
            activateAppForAlert();
            NSAlert *alert = [[NSAlert alloc] init];
            alert.alertStyle = NSAlertStyleWarning;
            alert.messageText = title;
            alert.informativeText = detail;
            [alert addButtonWithTitle:@"OK"];
            [alert runModal];
        }];
    };
    _controller.didFinishQuit = ^{
        // Reply after AppKit has received NSTerminateLater, including if the child
        // exited while the menu was active. Schedule on the run loop rather than
        // the main dispatch queue so a nested termination loop cannot deadlock.
        [NSRunLoop.mainRunLoop performInModes:@[NSRunLoopCommonModes] block:^{
            [NSApp replyToApplicationShouldTerminate:YES];
        }];
    };

    [_controller.menu addItem:NSMenuItem.separatorItem];
    NSMenuItem *quit = [_controller.menu addItemWithTitle:[@"Quit " stringByAppendingString:_name]
                                                   action:@selector(quit:)
                                            keyEquivalent:@""];
    quit.target = self;
    _item.menu = _controller.menu;

    _term = [self quitOnSignal:SIGTERM];
    _interrupt = [self quitOnSignal:SIGINT];

    if (config) {
        [_controller startInitial];
    } else if (error) {
        NSLog(@"%@: %@", _name, error);
    }
}

- (dispatch_source_t)quitOnSignal:(int)signum {
    signal(signum, SIG_IGN);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, signum, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(source, ^{
        [NSRunLoop.mainRunLoop performInModes:@[NSRunLoopCommonModes] block:^{
            [NSApp terminate:nil];
        }];
    });
    dispatch_resume(source);
    return source;
}

- (void)quit:(id)sender { [NSApp terminate:sender]; }

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    (void)sender;
    return [_controller beginQuit] ? NSTerminateNow : NSTerminateLater;
}
@end

int OPRunMenuApp(NSString *name, NSString *openTitle, OPConfigFactory makeConfig, OPStatusGlyph glyph) {
    @autoreleasepool {
        umask(0077);
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        __attribute__((objc_precise_lifetime)) OPMenuApp *delegate = [[OPMenuApp alloc] initWithName:name openTitle:openTitle makeConfig:makeConfig glyph:glyph];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
