#import "AppConfigInternal.h"

// The OKPhotos launch configuration (WP-E4; OKDisk's ServerConfig.m adapted for okphotos-native).
//
// Default layout, matching okphotos-native's macOS --state/--cache defaults:
//   STATE    ~/Library/Application Support/OKPhotos
//   CACHE    ~/Library/Caches/OKPhotos
//   launcher ~/Library/Logs/OKPhotos (lock and service.log)
// With --state-root DIR (scratch runs and tests): launcher DIR, STATE DIR/state, CACHE DIR/cache.
//
// The C daemon (okphotos-native) receives explicit --state, --cache, and --port on 127.0.0.1,
// plus --okdisk-mac-app so existing owner-configured okdisk:// roots (numeric IPv4/IPv6 or
// validated DNS/mDNS hostnames) in STATE/config.json reconnect automatically on launch and
// restart without further intervention. OPLauncher also supplies a random per-launch capability
// over a private inherited pipe FD (--okdisk-roots-cap-fd, never in argv or logs) and passes it
// only to the local UI via the Open OKPhotos URL fragment so owner saves in Settings can
// authorize newly configured roots. Standalone CLI launches preserve default-deny and
// numeric-only policies, and plain HTTP requests without the capability are refused.
OPConfig *OPPhotosConfig(NSBundle *bundle, NSArray<NSString *> *arguments, NSString **error) {
    OPConfig *config = [OPConfig parseArguments:arguments defaultPort:8780 error:error];
    if (!config) return nil;
    NSURL *helpers = OPHelpersURL(bundle);
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *daemon = [helpers URLByAppendingPathComponent:@"okphotos-native"].path;
    if (![fm isExecutableFileAtPath:daemon]) {
        if (error) *error = @"Incomplete OKPhotos bundle (okphotos-native missing)";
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
    NSString *portStr = [@(config.port) stringValue];
    config.stateURL = state;
    config.cacheURL = cache;
    config.command = @[daemon, @"--state", state.path, @"--cache", cache.path, @"--port", portStr,
                       @"--okdisk-mac-app"];
    return config;
}
