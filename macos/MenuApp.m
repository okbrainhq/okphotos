#import <Cocoa/Cocoa.h>
#import "Launcher.h"
#import "MenuApp.h"
#include <signal.h>
#include <sys/stat.h>

// okphotos-native opens (and may migrate or recover) its catalog before it listens, and its
// graceful shutdown takes up to 30 s (jobs cancelled, requests finished) plus closing the catalog.
static const NSTimeInterval OPStartGrace = 120, OPStopGrace = 45;

@implementation OPMenuController {
    NSString *_name;
    NSString *_configError;
    OPConfig *_config;
    NSButton *_button;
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

    _menu = [[NSMenu alloc] initWithTitle:_name];
    _menu.autoenablesItems = NO;
    _statusItem = [self addItem:@"Stopped" action:NULL to:_menu];
    _statusItem.enabled = NO;
    [_menu addItem:NSMenuItem.separatorItem];
    _startItem = [self addItem:@"Start" action:@selector(start:) to:_menu];
    _stopItem = [self addItem:@"Stop" action:@selector(stop:) to:_menu];
    _openItem = [self addItem:openTitle action:@selector(openUI:) to:_menu];
    _logItem = [self addItem:@"Show Service Log" action:@selector(showLog:) to:_menu];

    if (_config) {
        _launcher = [[OPLauncher alloc] initWithRoot:_config.root
                                                port:_config.port
                                             command:_config.command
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

- (NSString *)formattedStatusTitle {
    if (!_config || !_launcher) return _configError ?: @"Configuration error";
    return _launcher.detail;
}

- (void)refresh {
    BOOL hasConfig = (_config != nil && _launcher != nil);
    OPPhase phase = hasConfig ? _launcher.phase : OPFailed;
    BOOL busy = _quitting || phase == OPStopping;

    NSString *statusTitle = [self formattedStatusTitle];
    _statusItem.title = statusTitle;
    if (_button) OPSetStatusButtonDetail(_button, _name, statusTitle);

    _startItem.enabled = hasConfig && !busy && (phase == OPStopped || phase == OPFailed);
    _stopItem.enabled = hasConfig && !busy && (phase == OPReady || phase == OPStarting);
    _openItem.enabled = hasConfig && !busy && phase == OPReady;
    _logItem.enabled = hasConfig && [NSFileManager.defaultManager fileExistsAtPath:_launcher.logURL.path];
}

- (void)handleLauncherChange {
    [self refresh];
    if (_quitting && _launcher.pid == 0 && !_notifiedQuit) {
        _notifiedQuit = YES;
        if (self.didFinishQuit) self.didFinishQuit();
    }
}

- (void)start:(id)sender {
    (void)sender;
    if (!_launcher || _quitting || _launcher.phase == OPStopping) return;
    [_launcher start];
}

- (void)stop:(id)sender {
    (void)sender;
    if (!_launcher || _quitting) return;
    [_launcher stop];
}

- (void)openUI:(id)sender {
    (void)sender;
    if (!_launcher || _quitting) return;
    NSURL *url = [_launcher browserURL];
    if (url && ![NSWorkspace.sharedWorkspace openURL:url]) NSBeep();
}

- (void)showLog:(id)sender {
    (void)sender;
    if (!_launcher) return;
    [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[_launcher.logURL]];
}

- (BOOL)beginQuit {
    if (!_launcher || !_launcher.pid) return YES;
    _quitting = YES;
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
