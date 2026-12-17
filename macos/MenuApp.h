#import <AppKit/AppKit.h>
#import "AppConfig.h"
#import "Launcher.h"
#import "MenuStatus.h"

NS_ASSUME_NONNULL_BEGIN

typedef BOOL (^OPSwitchConfirmHandler)(OPBackend fromBackend, OPBackend toBackend);
typedef void (^OPErrorAlertHandler)(NSString *title, NSString *detail);

@interface OPMenuController : NSObject
@property(nonatomic, readonly) NSMenu *menu;
@property(nonatomic, readonly) NSMenuItem *statusItem;
@property(nonatomic, readonly) NSMenuItem *startItem;
@property(nonatomic, readonly) NSMenuItem *stopItem;
@property(nonatomic, readonly) NSMenuItem *openItem;
@property(nonatomic, readonly) NSMenuItem *backendMenuItem;
@property(nonatomic, readonly) NSMenuItem *goBackendItem;
@property(nonatomic, readonly) NSMenuItem *cBackendItem;
@property(nonatomic, readonly) NSMenuItem *logItem;
@property(nonatomic, readonly) OPBackend backend;
@property(nonatomic, readonly) BOOL switching;
@property(nonatomic, readonly, nullable) OPLauncher *launcher;
@property(nonatomic, readonly, nullable) NSString *errorMessage;
@property(nonatomic, copy, nullable) OPSwitchConfirmHandler confirmSwitch;
@property(nonatomic, copy, nullable) OPErrorAlertHandler presentError;
@property(nonatomic, copy, nullable) void (^didFinishQuit)(void);

- (instancetype)initWithName:(NSString *)name
                   openTitle:(NSString *)openTitle
                      config:(nullable OPConfig *)config
                 configError:(nullable NSString *)configError
                  startGrace:(NSTimeInterval)startGrace
                   stopGrace:(NSTimeInterval)stopGrace
                      button:(nullable NSButton *)button;
- (void)startInitial;
- (void)start:(nullable id)sender;
- (void)stop:(nullable id)sender;
- (void)openUI:(nullable id)sender;
- (void)showLog:(nullable id)sender;
- (void)selectGoBackend:(nullable id)sender;
- (void)selectCBackend:(nullable id)sender;
- (void)selectBackend:(OPBackend)target;
- (BOOL)beginQuit;
@end

int OPRunMenuApp(NSString *name, NSString *openTitle, OPConfigFactory makeConfig, OPStatusGlyph glyph);

NS_ASSUME_NONNULL_END
