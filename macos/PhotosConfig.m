#import "AppConfigInternal.h"
#include <stdlib.h>

// The OKPhotos launch configuration (WP-E4; OKDisk's ServerConfig.m adapted, extended for Go/C).
//
// Default layout, the same folders both okphotosd and okphotos-native (--state/--cache) use:
//   STATE    ~/Library/Application Support/OKPhotos
//   CACHE    ~/Library/Caches/OKPhotos
//   launcher ~/Library/Logs/OKPhotos (lock, service.log, and backend preference)
// With --state-root DIR (scratch runs and tests): launcher DIR, STATE DIR/state, CACHE DIR/cache.
//
// Both daemons receive explicit --state, --cache, and --port on 127.0.0.1. The C daemon
// (okphotos-native) launched by the macOS app receives --okdisk-mac-app so existing
// owner-configured okdisk:// roots (numeric IPv4/IPv6 or validated DNS/mDNS hostnames) in
// STATE/config.json reconnect automatically on launch, restart, and Go/C switch without further
// intervention. OPLauncher also supplies a random per-launch capability over a private inherited
// pipe FD (--okdisk-roots-cap-fd, never in argv or logs) and passes it only to the local UI via
// Open OKPhotos URL fragment so owner saves in Settings can authorize newly configured roots.
// Standalone CLI launches preserve default-deny and numeric-only policies, and plain HTTP
// requests without the capability are refused.
OPConfig *OPPhotosConfig(NSBundle *bundle, NSArray<NSString *> *arguments, NSString **error) {
    OPConfig *config = [OPConfig parseArguments:arguments defaultPort:8780 error:error];
    if (!config) return nil;
    NSURL *helpers = OPHelpersURL(bundle);
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *goDaemon = [helpers URLByAppendingPathComponent:@"okphotosd"].path;
    NSString *cDaemon = [helpers URLByAppendingPathComponent:@"okphotos-native"].path;
    NSString *ctl = [helpers URLByAppendingPathComponent:@"okphotoctl"].path;
    if (![fm isExecutableFileAtPath:goDaemon] ||
        ![fm isExecutableFileAtPath:cDaemon] ||
        ![fm isExecutableFileAtPath:ctl]) {
        if (error) *error = @"Incomplete OKPhotos bundle (okphotosd, okphotos-native, or okphotoctl missing)";
        return nil;
    }
    NSURL *state = nil, *cache = nil;
    if (config.root) {
        state = [config.root URLByAppendingPathComponent:@"state" isDirectory:YES];
        cache = [config.root URLByAppendingPathComponent:@"cache" isDirectory:YES];
    } else {
        NSURL *support = [fm URLsForDirectory:NSApplicationSupportDirectory inDomains:NSUserDomainMask].firstObject;
        NSURL *caches = [fm URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
        NSURL *library = [fm URLsForDirectory:NSLibraryDirectory inDomains:NSUserDomainMask].firstObject;
        if (!support || !caches || !library) {
            if (error) *error = @"Cannot find the Library folders";
            return nil;
        }
        state = [support URLByAppendingPathComponent:@"OKPhotos" isDirectory:YES];
        cache = [caches URLByAppendingPathComponent:@"OKPhotos" isDirectory:YES];
        config.root = [[library URLByAppendingPathComponent:@"Logs" isDirectory:YES]
            URLByAppendingPathComponent:@"OKPhotos" isDirectory:YES];
    }
    OPBackend persisted = OPBackendGo;
    if (![config loadPersistedBackend:&persisted error:error]) return nil;
    // The Go daemon would also find okphotoctl beside itself; naming it keeps that explicit.
    // The C daemon links libokphoto directly and ignores OKPHOTOS_CTL.
    setenv("OKPHOTOS_CTL", ctl.fileSystemRepresentation, 1);
    NSString *portStr = [@(config.port) stringValue];
    config.stateURL = state;
    config.cacheURL = cache;
    config.initialBackend = persisted;
    config.goCommand = @[goDaemon, @"--state", state.path, @"--cache", cache.path, @"--port", portStr];
    config.cCommand = @[cDaemon, @"--state", state.path, @"--cache", cache.path, @"--port", portStr,
                        @"--okdisk-mac-app"];
    return config;
}
