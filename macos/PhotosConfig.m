#import "AppConfigInternal.h"
#include <stdlib.h>

// The OKPhotos launch configuration (WP-E4; OKDisk's ServerConfig.m adapted).
//
// Default layout, the same folders a plain `okphotosd` uses (internal/server/config/paths.go):
//   STATE    ~/Library/Application Support/OKPhotos
//   CACHE    ~/Library/Caches/OKPhotos
//   launcher ~/Library/Logs/OKPhotos (lock and service.log)
// With --state-root DIR (scratch runs and tests): launcher DIR, STATE DIR/state, CACHE DIR/cache.
OPConfig *OPPhotosConfig(NSBundle *bundle, NSArray<NSString *> *arguments, NSString **error) {
    OPConfig *config = [OPConfig parseArguments:arguments defaultPort:8780 error:error];
    if (!config) return nil;
    NSURL *helpers = OPHelpersURL(bundle);
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *daemon = [helpers URLByAppendingPathComponent:@"okphotosd"].path;
    NSString *ctl = [helpers URLByAppendingPathComponent:@"okphotoctl"].path;
    if (![fm isExecutableFileAtPath:daemon] || ![fm isExecutableFileAtPath:ctl]) {
        *error = @"Incomplete OKPhotos bundle (okphotosd or okphotoctl missing)"; return nil;
    }
    NSURL *state = nil, *cache = nil;
    if (config.root) {
        state = [config.root URLByAppendingPathComponent:@"state" isDirectory:YES];
        cache = [config.root URLByAppendingPathComponent:@"cache" isDirectory:YES];
    } else {
        NSURL *support = [fm URLsForDirectory:NSApplicationSupportDirectory inDomains:NSUserDomainMask].firstObject;
        NSURL *caches = [fm URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
        NSURL *library = [fm URLsForDirectory:NSLibraryDirectory inDomains:NSUserDomainMask].firstObject;
        if (!support || !caches || !library) { *error = @"Cannot find the Library folders"; return nil; }
        state = [support URLByAppendingPathComponent:@"OKPhotos" isDirectory:YES];
        cache = [caches URLByAppendingPathComponent:@"OKPhotos" isDirectory:YES];
        config.root = [[library URLByAppendingPathComponent:@"Logs" isDirectory:YES]
            URLByAppendingPathComponent:@"OKPhotos" isDirectory:YES];
    }
    // The daemon would also find okphotoctl beside itself; naming it keeps that explicit.
    // The child inherits this process's environment (Launcher.m spawns with environ).
    setenv("OKPHOTOS_CTL", ctl.fileSystemRepresentation, 1);
    config.command = @[daemon, @"--state", state.path, @"--cache", cache.path,
                       @"--port", [@(config.port) stringValue]];
    return config;
}
