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
// (okphotos-native) is never given --okdisk-from-config or implicit --okdisk grants: any
// okdisk:// roots stay safely offline unless explicitly authorized via CLI.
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
    config.cCommand = @[cDaemon, @"--state", state.path, @"--cache", cache.path, @"--port", portStr];
    return config;
}
