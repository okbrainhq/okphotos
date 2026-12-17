#import <Foundation/Foundation.h>

typedef NS_ENUM(NSInteger, OPBackend) {
    OPBackendGo = 0,
    OPBackendC = 1,
};

NSString *OPBackendIdentifier(OPBackend backend);
NSString *OPBackendDisplayName(OPBackend backend);
BOOL OPBackendFromIdentifier(NSString *identifier, OPBackend *outBackend);

// Ported from OKDisk macos/AppConfig.h (WP-E4) and extended for dual-backend Go/C selection.
@interface OPConfig : NSObject
@property(nonatomic, readonly) uint16_t port;
// The launcher's private folder (mode 0700): its lock, service.log, and persisted backend choice.
// Not the daemon's STATE.
@property(nonatomic, readonly) NSURL *root;
@property(nonatomic, readonly) NSURL *stateURL;
@property(nonatomic, readonly) NSURL *cacheURL;
@property(nonatomic, readonly) OPBackend initialBackend;
@property(nonatomic, readonly) NSArray<NSString *> *command;
- (NSArray<NSString *> *)commandForBackend:(OPBackend)backend;
- (NSURL *)backendPreferenceURL;
- (BOOL)validateBackendPersistence:(NSString **)error;
- (BOOL)loadPersistedBackend:(OPBackend *)outBackend error:(NSString **)error;
- (BOOL)savePersistedBackend:(OPBackend)backend error:(NSString **)error;
@end

// Arguments exclude argv[0]. Dependencies are resolved from the supplied app bundle.
typedef OPConfig *(*OPConfigFactory)(NSBundle *, NSArray<NSString *> *, NSString **);
OPConfig *OPPhotosConfig(NSBundle *bundle, NSArray<NSString *> *arguments, NSString **error);
