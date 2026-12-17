#import <Foundation/Foundation.h>

// Ported from OKDisk macos/AppConfig.h (WP-E4) for the native C OKPhotos daemon.
@interface OPConfig : NSObject
@property(nonatomic, readonly) uint16_t port;
// The launcher's private folder (mode 0700): its lock and service.log.
// Not the daemon's STATE.
@property(nonatomic, readonly) NSURL *root;
@property(nonatomic, readonly) NSURL *stateURL;
@property(nonatomic, readonly) NSURL *cacheURL;
@property(nonatomic, readonly) NSArray<NSString *> *command;
@end

// Arguments exclude argv[0]. Dependencies are resolved from the supplied app bundle.
typedef OPConfig *(*OPConfigFactory)(NSBundle *, NSArray<NSString *> *, NSString **);
OPConfig *OPPhotosConfig(NSBundle *bundle, NSArray<NSString *> *arguments, NSString **error);
