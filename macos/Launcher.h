#import <Foundation/Foundation.h>

typedef NS_ENUM(NSInteger, OPPhase) { OPStopped, OPStarting, OPReady, OPStopping, OPFailed };

@interface OPLauncher : NSObject
@property(nonatomic, readonly) OPPhase phase;
@property(nonatomic, readonly) pid_t pid;
@property(nonatomic, readonly) NSString *detail;
@property(nonatomic, readonly) NSURL *logURL;
@property(nonatomic, readonly) NSArray<NSString *> *command;
@property(nonatomic, copy) void (^changed)(void);
- (instancetype)initWithRoot:(NSURL *)root port:(uint16_t)port command:(NSArray<NSString *> *)command
                 startGrace:(NSTimeInterval)startGrace stopGrace:(NSTimeInterval)stopGrace;
// Replaces the command for the next -start. Refuses (returns NO) while a child is active.
- (BOOL)setCommand:(NSArray<NSString *> *)command;
// Resets a non-running failed state back to Stopped (no-op and returns NO while a child is active).
- (BOOL)resetToStopped;
- (void)start;
- (void)stop;
// Refreshes ownership before returning a URL; nil unless it's safe to offer the UI.
- (NSURL *)browserURL;
@end
