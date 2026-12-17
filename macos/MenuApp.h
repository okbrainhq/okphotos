#import <AppKit/AppKit.h>
#import "AppConfig.h"
#import "Launcher.h"
#import "MenuStatus.h"

NS_ASSUME_NONNULL_BEGIN

@interface OPMenuController : NSObject
@property(nonatomic, readonly) NSMenu *menu;
@property(nonatomic, readonly) NSMenuItem *statusItem;
@property(nonatomic, readonly) NSMenuItem *startItem;
@property(nonatomic, readonly) NSMenuItem *stopItem;
@property(nonatomic, readonly) NSMenuItem *openItem;
@property(nonatomic, readonly) NSMenuItem *logItem;
@property(nonatomic, readonly, nullable) OPLauncher *launcher;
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
- (BOOL)beginQuit;
@end

int OPRunMenuApp(NSString *name, NSString *openTitle, OPConfigFactory makeConfig, OPStatusGlyph glyph);

NS_ASSUME_NONNULL_END
