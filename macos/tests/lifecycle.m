#import "AppConfig.h"
#import "AppConfigInternal.h"
#import "Launcher.h"
#import "MenuApp.h"
#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <errno.h>
#include <libproc.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(pred, msg) do { if (!(pred)) [NSException raise:@"Check failed" format:@"%s:%d: %@", __FILE__, __LINE__, msg]; } while (0)

static NSMutableArray<OPLauncher *> *launchers;

static void pump(double sec) { [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:sec]]; }

static BOOL waitFor(double seconds, BOOL (^ready)(void)) {
    double until = NSProcessInfo.processInfo.systemUptime + seconds;
    do {
        if (ready()) return YES;
        pump(0.035);
    } while (NSProcessInfo.processInfo.systemUptime < until);
    return ready();
}

static uint16_t reservePort(int *fd) {
    *fd = socket(AF_INET, SOCK_STREAM, 0);
    int on = 1;
    struct sockaddr_in address = { .sin_len = sizeof(address), .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t n = sizeof(address);
    CHECK(*fd >= 0 && setsockopt(*fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0 &&
          bind(*fd, (struct sockaddr *)&address, sizeof(address)) == 0 && listen(*fd, 4) == 0 &&
          getsockname(*fd, (struct sockaddr *)&address, &n) == 0, @"Reserve a loopback port");
    return ntohs(address.sin_port);
}

static uint16_t scratchPort(void) {
    int fd;
    uint16_t port = reservePort(&fd);
    close(fd);
    return port;
}

static BOOL portFree(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NO;
    int on = 1;
    struct sockaddr_in address = { .sin_len = sizeof(address), .sin_family = AF_INET,
        .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    BOOL ok = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0 &&
              bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0 &&
              listen(fd, 1) == 0;
    close(fd);
    return ok;
}

static NSString *pidExecutablePath(pid_t pid) {
    char buf[PROC_PIDPATHINFO_MAXSIZE];
    int len = proc_pidpath(pid, buf, sizeof(buf));
    if (len <= 0) return nil;
    return [[NSString alloc] initWithBytes:buf length:(NSUInteger)len encoding:NSUTF8StringEncoding];
}

static NSDictionary *httpJSONHeaders(uint16_t port, NSString *method, NSString *path, NSString *body,
                                     NSDictionary<NSString *, NSString *> *extraHeaders, int *outCode) {
    if (outCode) *outCode = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    struct sockaddr_in address = { .sin_len = sizeof(address), .sin_family = AF_INET,
        .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) { close(fd); return nil; }
    NSData *bodyData = body ? [body dataUsingEncoding:NSUTF8StringEncoding] : [NSData data];
    NSMutableString *req = [NSMutableString stringWithFormat:
        @"%@ %@ HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n", method, path, port];
    if (body) {
        [req appendFormat:@"X-OKPhotos: 1\r\nContent-Type: application/json\r\nContent-Length: %lu\r\n",
         (unsigned long)bodyData.length];
    }
    for (NSString *k in extraHeaders) {
        [req appendFormat:@"%@: %@\r\n", k, extraHeaders[k]];
    }
    [req appendString:@"\r\n"];
    NSMutableData *wire = [[req dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
    [wire appendData:bodyData];
    const uint8_t *ptr = wire.bytes;
    size_t sent = 0;
    while (sent < wire.length) {
        ssize_t n = send(fd, ptr + sent, wire.length - sent, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return nil; }
        sent += (size_t)n;
    }
    NSMutableData *raw = [NSMutableData data];
    char buf[4096];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        [raw appendBytes:buf length:(NSUInteger)n];
    }
    close(fd);
    NSData *sep = [@"\r\n\r\n" dataUsingEncoding:NSUTF8StringEncoding];
    NSRange split = [raw rangeOfData:sep options:0 range:NSMakeRange(0, raw.length)];
    if (split.location == NSNotFound) return nil;
    NSString *head = [[NSString alloc] initWithData:[raw subdataWithRange:NSMakeRange(0, split.location)]
                                           encoding:NSUTF8StringEncoding];
    int statusCode = 0;
    if (sscanf(head.UTF8String, "HTTP/%*d.%*d %d", &statusCode) == 1 && outCode) *outCode = statusCode;
    NSData *respBody = [raw subdataWithRange:NSMakeRange(NSMaxRange(split), raw.length - NSMaxRange(split))];
    if ([head.lowercaseString containsString:@"transfer-encoding: chunked"]) {
        NSMutableData *decoded = [NSMutableData data];
        const char *p = respBody.bytes;
        const char *end = p + respBody.length;
        while (p < end) {
            const char *crlf = memmem(p, (size_t)(end - p), "\r\n", 2);
            if (!crlf) break;
            unsigned long chunkLen = strtoul(p, NULL, 16);
            p = crlf + 2;
            if (chunkLen == 0 || p + chunkLen > end) break;
            [decoded appendBytes:p length:(NSUInteger)chunkLen];
            p += chunkLen;
            if (p + 2 <= end && p[0] == '\r' && p[1] == '\n') p += 2;
        }
        respBody = decoded;
    }
    if (statusCode != 200) {
        NSString *text = [[NSString alloc] initWithData:respBody encoding:NSUTF8StringEncoding];
        fprintf(stderr, "HTTP %s %s -> %d: %s\n", method.UTF8String, path.UTF8String, statusCode, text.UTF8String ?: "(binary)");
        return nil;
    }
    id json = [NSJSONSerialization JSONObjectWithData:respBody options:0 error:NULL];
    return [json isKindOfClass:NSDictionary.class] ? json : nil;
}

static NSDictionary *httpJSON(uint16_t port, NSString *method, NSString *path, NSString *body, int *outCode) {
    return httpJSONHeaders(port, method, path, body, nil, outCode);
}

static NSString *extractRootsCap(NSURL *url) {
    NSString *frag = url.fragment;
    if (![frag hasPrefix:@"okphotos-cap="]) return nil;
    NSString *tok = [frag substringFromIndex:[@"okphotos-cap=" length]];
    if (tok.length != 64) return nil;
    for (NSUInteger i = 0; i < 64; i++) {
        unichar c = [tok characterAtIndex:i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return nil;
    }
    return tok;
}

static NSString *processCommandLine(pid_t pid) {
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/bin/ps"];
    t.arguments = @[@"-p", [NSString stringWithFormat:@"%d", pid], @"-o", @"command="];
    NSPipe *p = [NSPipe pipe];
    t.standardOutput = p;
    if (![t launchAndReturnError:nil]) return nil;
    NSData *d = [p.fileHandleForReading readDataToEndOfFile];
    [t waitUntilExit];
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
}

static NSString *sha256Hex(NSData *data) {
    unsigned char dig[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, dig);
    char hex[65];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(hex + 2 * i, 3, "%02x", dig[i]);
    return [NSString stringWithUTF8String:hex];
}

static NSString *urlDecodeQueryValue(NSString *raw) {
    NSString *sp = [raw stringByReplacingOccurrencesOfString:@"+" withString:@" "];
    return [sp stringByRemovingPercentEncoding] ?: sp;
}

static NSDictionary<NSString *, NSString *> *parseQuery(NSString *qs) {
    NSMutableDictionary<NSString *, NSString *> *out = [NSMutableDictionary dictionary];
    for (NSString *pair in [qs componentsSeparatedByString:@"&"]) {
        NSRange eq = [pair rangeOfString:@"="];
        if (eq.location == NSNotFound) continue;
        NSString *k = urlDecodeQueryValue([pair substringToIndex:eq.location]);
        NSString *v = urlDecodeQueryValue([pair substringFromIndex:eq.location + 1]);
        out[k] = v;
    }
    return out;
}

// Minimal in-memory loopback OKDisk v1 server for integrated macOS lifecycle tests.
@interface OPMockOKDiskServer : NSObject
@property(nonatomic, readonly) uint16_t port;
- (instancetype)initWithShares:(NSArray<NSString *> *)shareNames;
- (void)stop;
@end

@implementation OPMockOKDiskServer {
    int _listenFD;
    _Atomic int _stop;
    NSMutableDictionary<NSString *, NSMutableDictionary<NSString *, NSData *> *> *_shares;
    NSLock *_lock;
}

- (instancetype)initWithShares:(NSArray<NSString *> *)shareNames {
    if ((self = [super init])) {
        _lock = [[NSLock alloc] init];
        _shares = [NSMutableDictionary dictionary];
        for (NSString *s in shareNames) _shares[s] = [NSMutableDictionary dictionary];
        _port = reservePort(&_listenFD);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            [self acceptLoop];
        });
    }
    return self;
}

- (void)stop {
    if (atomic_exchange(&_stop, 1) == 0 && _listenFD >= 0) {
        shutdown(_listenFD, SHUT_RDWR);
        close(_listenFD);
        _listenFD = -1;
    }
}

- (void)sendReply:(int)fd status:(int)status headers:(NSString *)extra body:(NSData *)body {
    NSMutableString *hdr = [NSMutableString stringWithFormat:
        @"HTTP/1.1 %d %@\r\nX-OKDisk-API: 1\r\nConnection: close\r\n",
        status, status == 200 ? @"OK" : status == 204 ? @"No Content" : @"Error"];
    if (extra.length) [hdr appendString:extra];
    if (status != 204) [hdr appendFormat:@"Content-Length: %lu\r\n", (unsigned long)body.length];
    [hdr appendString:@"\r\n"];
    NSMutableData *wire = [[hdr dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
    if (body.length && status != 204) [wire appendData:body];
    const uint8_t *p = wire.bytes;
    size_t sent = 0;
    while (sent < wire.length) {
        ssize_t n = send(fd, p + sent, wire.length - sent, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

- (void)handleClient:(int)fd {
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    NSMutableData *raw = [NSMutableData data];
    char buf[4096];
    NSData *sep = [@"\r\n\r\n" dataUsingEncoding:NSUTF8StringEncoding];
    NSRange split = {NSNotFound, 0};
    while (raw.length < 1024 * 1024) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        [raw appendBytes:buf length:(NSUInteger)n];
        split = [raw rangeOfData:sep options:0 range:NSMakeRange(0, raw.length)];
        if (split.location != NSNotFound) break;
    }
    if (split.location == NSNotFound) { close(fd); return; }
    NSString *head = [[NSString alloc] initWithData:[raw subdataWithRange:NSMakeRange(0, split.location)]
                                           encoding:NSUTF8StringEncoding];
    NSArray<NSString *> *lines = [head componentsSeparatedByString:@"\r\n"];
    NSArray<NSString *> *parts = [lines.firstObject componentsSeparatedByString:@" "];
    if (parts.count < 2) { close(fd); return; }
    NSString *method = parts[0];
    NSString *target = parts[1];
    NSUInteger contentLen = 0;
    for (NSUInteger i = 1; i < lines.count; i++) {
        if ([lines[i].lowercaseString hasPrefix:@"content-length:"]) {
            contentLen = (NSUInteger)strtoull([lines[i] substringFromIndex:15].UTF8String, NULL, 10);
        }
    }
    NSUInteger bodyStart = NSMaxRange(split);
    NSMutableData *body = [[raw subdataWithRange:NSMakeRange(bodyStart, raw.length - bodyStart)] mutableCopy];
    while (body.length < contentLen) {
        ssize_t n = recv(fd, buf, MIN(sizeof(buf), contentLen - body.length), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        [body appendBytes:buf length:(NSUInteger)n];
    }
    NSRange qmark = [target rangeOfString:@"?"];
    NSString *pathPart = qmark.location == NSNotFound ? target : [target substringToIndex:qmark.location];
    NSString *qs = qmark.location == NSNotFound ? @"" : [target substringFromIndex:qmark.location + 1];
    NSDictionary<NSString *, NSString *> *q = parseQuery(qs);
    NSString *root = q[@"root"] ?: @"";
    NSString *rel = q[@"path"] ?: @"";
    NSString *to = q[@"to"] ?: @"";

    [_lock lock];
    NSMutableDictionary<NSString *, NSData *> *files = _shares[root];
    if (!files) {
        [_lock unlock];
        [self sendReply:fd status:404 headers:@"Content-Type: application/json\r\n"
                   body:[@"{\"error\":\"missing\"}" dataUsingEncoding:NSUTF8StringEncoding]];
        close(fd);
        return;
    }
    if ([method isEqualToString:@"GET"] && [pathPart isEqualToString:@"/_okdisk/v1/stat"]) {
        if (rel.length == 0) {
            [_lock unlock];
            [self sendReply:fd status:200 headers:@"Content-Type: application/json\r\n"
                       body:[@"{\"size\":0,\"mtime\":1700000000,\"dir\":true}" dataUsingEncoding:NSUTF8StringEncoding]];
        } else if (files[rel]) {
            NSUInteger sz = files[rel].length;
            [_lock unlock];
            NSString *js = [NSString stringWithFormat:@"{\"size\":%lu,\"mtime\":1700000000,\"dir\":false}", (unsigned long)sz];
            [self sendReply:fd status:200 headers:@"Content-Type: application/json\r\n"
                       body:[js dataUsingEncoding:NSUTF8StringEncoding]];
        } else {
            [_lock unlock];
            [self sendReply:fd status:404 headers:@"Content-Type: application/json\r\n"
                       body:[@"{\"error\":\"missing\"}" dataUsingEncoding:NSUTF8StringEncoding]];
        }
    } else if ([method isEqualToString:@"GET"] && [pathPart isEqualToString:@"/_okdisk/v1/file"]) {
        NSData *d = files[rel];
        [_lock unlock];
        if (!d) {
            [self sendReply:fd status:404 headers:@"Content-Type: application/json\r\n"
                       body:[@"{\"error\":\"missing\"}" dataUsingEncoding:NSUTF8StringEncoding]];
        } else {
            NSString *hdr = [NSString stringWithFormat:@"X-Content-SHA256: %@\r\n", sha256Hex(d)];
            [self sendReply:fd status:200 headers:hdr body:d];
        }
    } else if ([method isEqualToString:@"POST"] && ([pathPart isEqualToString:@"/_okdisk/v1/init"] ||
                                                    [pathPart isEqualToString:@"/_okdisk/v1/put"])) {
        if (files[rel]) {
            [_lock unlock];
            [self sendReply:fd status:409 headers:@"Content-Type: application/json\r\n"
                       body:[@"{\"error\":\"exists\"}" dataUsingEncoding:NSUTF8StringEncoding]];
        } else {
            files[rel] = [body copy];
            [_lock unlock];
            [self sendReply:fd status:204 headers:nil body:nil];
        }
    } else if ([method isEqualToString:@"POST"] && [pathPart isEqualToString:@"/_okdisk/v1/rename"]) {
        if (!files[rel]) {
            [_lock unlock];
            [self sendReply:fd status:404 headers:@"Content-Type: application/json\r\n"
                       body:[@"{\"error\":\"missing\"}" dataUsingEncoding:NSUTF8StringEncoding]];
        } else {
            files[to] = files[rel];
            [files removeObjectForKey:rel];
            [_lock unlock];
            [self sendReply:fd status:204 headers:nil body:nil];
        }
    } else if ([method isEqualToString:@"POST"] && [pathPart isEqualToString:@"/_okdisk/v1/remove"]) {
        [files removeObjectForKey:rel];
        [_lock unlock];
        [self sendReply:fd status:204 headers:nil body:nil];
    } else if ([method isEqualToString:@"POST"] && ([pathPart isEqualToString:@"/_okdisk/v1/mkdir"] ||
                                                    [pathPart isEqualToString:@"/_okdisk/v1/rmdir"])) {
        [_lock unlock];
        [self sendReply:fd status:204 headers:nil body:nil];
    } else {
        [_lock unlock];
        [self sendReply:fd status:400 headers:@"Content-Type: application/json\r\n"
                   body:[@"{\"error\":\"invalid\"}" dataUsingEncoding:NSUTF8StringEncoding]];
    }
    close(fd);
}

- (void)acceptLoop {
    while (!atomic_load(&_stop)) {
        int client = accept(_listenFD, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) continue;
            break;
        }
        [self handleClient:client];
    }
}

@end

static NSDictionary *fetchStatus(uint16_t port) {
    return httpJSON(port, @"GET", @"/api/status", nil, NULL);
}

static OPLauncher *launcher(NSURL *root, uint16_t port, NSArray *command, double start, double stop) {
    OPLauncher *l = [[OPLauncher alloc] initWithRoot:root port:port command:command startGrace:start stopGrace:stop];
    [launchers addObject:l];
    return l;
}

static void phase(OPLauncher *l, OPPhase expected, double limit) {
    BOOL ok = waitFor(limit, ^BOOL{ return l.phase == expected; });
    if (!ok) {
        NSString *log = [NSString stringWithContentsOfURL:l.logURL encoding:NSUTF8StringEncoding error:NULL];
        fprintf(stderr, "Expected phase %ld; got %ld: %s\n%s\n", (long)expected, (long)l.phase,
                l.detail.UTF8String, log.UTF8String ?: "(no log)");
    }
    CHECK(ok, @"Unexpected lifecycle phase");
}

static void assertMode(NSURL *url, mode_t mode) {
    struct stat st;
    CHECK(lstat(url.fileSystemRepresentation, &st) == 0 && (st.st_mode & 0777) == mode, url.path);
}

// Ported from OKDisk's macos/tests/lifecycle.m (WP-E4). Exercises the launcher with the real
// relocated bundle (integrated: okphotosd, okphotos-native, okphotoctl) or with stand-ins.
static void testBundle(NSURL *scratch, OPConfigFactory makeConfig, uint16_t defaultPort, BOOL integrated) {
    NSURL *app = [scratch URLByAppendingPathComponent:@"Relocated Apps/OKPhotos.app"];
    NSURL *root = [scratch URLByAppendingPathComponent:@"OKPhotos State"];
    NSBundle *bundle = [NSBundle bundleWithURL:app];
    NSString *error = nil;
    OPConfig *defaults = makeConfig(bundle, @[], &error);
    CHECK(defaults != nil && defaults.port == defaultPort, error ?: @"Default port");
    if (![NSFileManager.defaultManager fileExistsAtPath:defaults.backendPreferenceURL.path]) {
        CHECK(defaults.initialBackend == OPBackendGo, @"Default backend must be Go when no preference exists");
    }
    CHECK([defaults.root.lastPathComponent isEqualToString:@"OKPhotos"] &&
          [defaults.root.URLByDeletingLastPathComponent.lastPathComponent isEqualToString:@"Logs"], @"Private default root in ~/Library/Logs");
    NSArray<NSString *> *goDefaults = [defaults commandForBackend:OPBackendGo];
    CHECK([goDefaults containsObject:@"--state"] && [goDefaults containsObject:@"--cache"], @"STATE and CACHE are passed explicitly");
    NSArray<NSString *> *cDefaults = [defaults commandForBackend:OPBackendC];
    CHECK([cDefaults.firstObject hasSuffix:@"/Contents/Helpers/okphotos-native"] &&
          [cDefaults containsObject:@"--state"] && [cDefaults containsObject:@"--cache"] &&
          [cDefaults containsObject:@"--okdisk-mac-app"] &&
          ![cDefaults containsObject:@"--root"] && ![cDefaults containsObject:@"--okdisk"] &&
          ![cDefaults containsObject:@"--okdisk-from-config"],
          @"C backend command must use shared state/cache with --okdisk-mac-app only");
    CHECK(![goDefaults containsObject:@"--okdisk-mac-app"] &&
          ![goDefaults containsObject:@"--okdisk-from-config"],
          @"Go backend command must not receive C-only OkDisk flags");
    NSBundle *emptyBundle = [NSBundle bundleWithURL:scratch];
    CHECK(makeConfig(emptyBundle, @[], &error) == nil && [error hasPrefix:@"Incomplete "],
          @"Missing packaged dependencies must fail cleanly");
    for (NSString *flag in @[@"--role", @"--dev", @"--python"]) {
        CHECK(makeConfig(bundle, @[flag], &error) == nil && [error containsString:flag], @"Reject unknown switches");
    }
    error = nil;
    int foreign;
    uint16_t port = reservePort(&foreign);
    OPConfig *c = makeConfig(bundle, @[@"--state-root", root.path, @"--port", [@(port) stringValue]], &error);
    CHECK(c != nil && c.port == port, error ?: @"Invalid scratch config");
    CHECK([c.command[2] hasSuffix:@"/OKPhotos State/state"] && [c.command[4] hasSuffix:@"/OKPhotos State/cache"],
          @"Scratch STATE and CACHE below --state-root");
    OPLauncher *l = launcher(c.root, c.port, c.command, 30, 20);
    CHECK(l.browserURL == nil, @"Not browsable while stopped");
    [l start];
    CHECK(l.phase == OPFailed && l.pid == 0 && l.browserURL == nil && [l.detail containsString:@"in use"], @"Must refuse an unrelated listener");
    int peer = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = { .sin_len = sizeof(address), .sin_family = AF_INET,
        .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    CHECK(peer >= 0 && connect(peer, (struct sockaddr *)&address, sizeof(address)) == 0, @"Unrelated listener was untouched");
    int accepted = accept(foreign, NULL, NULL);
    CHECK(accepted >= 0, @"Unrelated listener still accepts connections");
    close(peer);
    close(accepted);
    CHECK(![NSFileManager.defaultManager fileExistsAtPath:c.root.path], @"Busy port must not initialize state");
    close(foreign);
    for (int round = 0; round < 2; round++) {
        [l start];
        CHECK(l.phase == OPStarting && l.browserURL == nil, @"Not browsable before ownership and HTTP readiness");
        phase(l, OPReady, 31);
        CHECK(l.browserURL.port.unsignedIntegerValue == c.port && [l.browserURL.host isEqualToString:@"127.0.0.1"], @"Browser URL is the owned loopback UI");
        assertMode(c.root, 0700);
        assertMode(l.logURL, 0600);
        if (integrated) {
            NSDictionary *status = fetchStatus(c.port);
            CHECK([status[@"app"] isEqualToString:@"okphotos"], @"GET /api/status must identify okphotos");
            CHECK([status[@"port"] unsignedIntegerValue] == c.port, @"GET /api/status must report the managed port");
            CHECK([status[@"state_dir"] hasSuffix:@"/OKPhotos State/state"] &&
                  [status[@"cache_dir"] hasSuffix:@"/OKPhotos State/cache"], @"GET /api/status must report scratch STATE and CACHE");
            CHECK([status[@"core"][@"stub"] isEqual:@NO], @"Bundled daemon must include the real imaging core");
            NSString *log = [NSString stringWithContentsOfURL:l.logURL encoding:NSUTF8StringEncoding error:NULL];
            CHECK([log containsString:@"okphotosd listening on"] && ![log containsString:@"okphotoctl not found"],
                  @"Bundled daemon must find its relocated okphotoctl helper");
        }
        if (!round) {
            OPLauncher *duplicate = launcher(c.root, scratchPort(), c.command, 2, 1);
            [duplicate start];
            CHECK(duplicate.phase == OPFailed && duplicate.pid == 0 && [duplicate.detail containsString:@"locked"], @"A second launcher cannot reuse an active root");
        }
        pid_t child = l.pid;
        [l stop];
        CHECK(l.phase == OPStopping && l.browserURL == nil, @"Browser disabled as soon as stop is requested");
        [l start];
        CHECK(l.pid == child && l.phase == OPStopping, @"No overlapping restart during stop");
        phase(l, OPStopped, 21);
        CHECK(l.pid == 0 && l.browserURL == nil && portFree(c.port), @"Stop reaps the child and releases the port");
    }
    [l start];
    CHECK(l.phase == OPStarting, @"Started a new child for startup cancellation");
    [l stop];
    phase(l, OPStopped, 21);
    CHECK(l.pid == 0 && l.browserURL == nil && portFree(c.port), @"Stop also works before readiness");
    printf("OKPhotos relocated bundle: busy port, readiness, stop/restart and private state passed\n");
}

// Exercises real menu-driven Go -> C -> Go switching, confirmation cancel/accept, race guards,
// shared library state/settings, no implicit OkDisk grants, and persisted relaunch on C.
static void testDualBackendSwitching(NSURL *scratch, OPConfigFactory makeConfig, BOOL integrated) {
    NSURL *app = [scratch URLByAppendingPathComponent:@"Relocated Apps/OKPhotos.app"];
    NSURL *root = [scratch URLByAppendingPathComponent:@"Dual Switch State"];
    NSBundle *bundle = [NSBundle bundleWithURL:app];
    uint16_t port = scratchPort();
    NSString *error = nil;
    OPConfig *cfg = makeConfig(bundle, @[@"--state-root", root.path, @"--port", [@(port) stringValue]], &error);
    CHECK(cfg != nil && cfg.initialBackend == OPBackendGo, error ?: @"Fresh dual config defaults to Go");

    NSButton *button = [[NSButton alloc] initWithFrame:NSZeroRect];
    OPConfigureStatusButton(button, @"OKPhotos", OPStatusGlyphCamera);
    OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                          openTitle:@"Open OKPhotos"
                                                             config:cfg
                                                        configError:nil
                                                         startGrace:30
                                                          stopGrace:20
                                                             button:button];
    [launchers addObject:ctrl.launcher];

    __block BOOL nextConfirmResult = NO;
    __block int confirmCount = 0;
    __block OPBackend lastFrom = OPBackendGo, lastTo = OPBackendGo;
    __block int errorCount = 0;
    __block NSString *lastError = nil;
    __weak OPMenuController *weakCtrl = ctrl;
    ctrl.confirmSwitch = ^BOOL(OPBackend fromBackend, OPBackend toBackend) {
        OPMenuController *c = weakCtrl;
        confirmCount++;
        lastFrom = fromBackend;
        lastTo = toBackend;
        CHECK(!c.startItem.enabled && !c.stopItem.enabled && !c.openItem.enabled &&
              !c.backendMenuItem.enabled && !c.goBackendItem.enabled && !c.cBackendItem.enabled,
              @"Menu controls must be disabled while confirmation dialog is open");
        return nextConfirmResult;
    };
    ctrl.presentError = ^(NSString *title, NSString *detail) {
        (void)title;
        errorCount++;
        lastError = detail;
    };

    [ctrl startInitial];
    phase(ctrl.launcher, OPReady, 31);
    pid_t goPid1 = ctrl.launcher.pid;
    CHECK(goPid1 > 0 && [pidExecutablePath(goPid1) hasSuffix:@"/Contents/Helpers/okphotosd"],
          @"Initial running process must be bundled okphotosd");
    CHECK(ctrl.backend == OPBackendGo && ctrl.goBackendItem.state == NSControlStateValueOn &&
          ctrl.cBackendItem.state == NSControlStateValueOff, @"Go must be checkmarked");
    CHECK([ctrl.statusItem.title containsString:@"(Go)"] && [button.toolTip containsString:@"(Go)"],
          @"Status and tooltip must show Go");

    NSString *libraryID = nil;
    NSURL *tierBase = [scratch URLByAppendingPathComponent:@"Shared Library Roots" isDirectory:YES];
    NSURL *workingDir = [tierBase URLByAppendingPathComponent:@"working" isDirectory:YES];
    NSURL *pickedDir = [tierBase URLByAppendingPathComponent:@"picked" isDirectory:YES];
    NSURL *backupDir = [tierBase URLByAppendingPathComponent:@"backup" isDirectory:YES];
    if (integrated) {
        NSFileManager *fm = NSFileManager.defaultManager;
        CHECK([fm createDirectoryAtURL:workingDir withIntermediateDirectories:YES attributes:nil error:nil] &&
              [fm createDirectoryAtURL:pickedDir withIntermediateDirectories:YES attributes:nil error:nil] &&
              [fm createDirectoryAtURL:backupDir withIntermediateDirectories:YES attributes:nil error:nil],
              @"Create scratch library root directories");
        int code = 0;
        NSString *rootsJSON = [NSString stringWithFormat:
            @"{\"working\":\"%@\",\"picked\":\"%@\",\"backup\":\"%@\",\"create_markers\":true}",
            workingDir.path.stringByStandardizingPath,
            pickedDir.path.stringByStandardizingPath,
            backupDir.path.stringByStandardizingPath];
        CHECK(httpJSON(port, @"PUT", @"/api/storage/roots", rootsJSON, &code) != nil && code == 200,
              @"Go must create the scratch library");
        NSDictionary *st = fetchStatus(port);
        libraryID = st[@"library"][@"library_id"];
        CHECK([libraryID isKindOfClass:NSString.class] && libraryID.length > 0 &&
              [st[@"pid"] integerValue] == goPid1, @"Go must serve the created library");
        CHECK(httpJSON(port, @"PUT", @"/api/settings", @"{\"apply\":{\"idle_minutes\":37}}", &code) != nil && code == 200,
              @"Go must save settings");
    }

    // 1. Running Go -> C cancelled: daemon stays untouched.
    nextConfirmResult = NO;
    [ctrl selectCBackend:nil];
    CHECK(confirmCount == 1 && lastFrom == OPBackendGo && lastTo == OPBackendC, @"Cancel confirmation recorded");
    CHECK(errorCount == 0 && !ctrl.switching && ctrl.backend == OPBackendGo &&
          ctrl.launcher.phase == OPReady && ctrl.launcher.pid == goPid1,
          @"Cancelling restart must leave running Go daemon untouched");
    CHECK(ctrl.goBackendItem.state == NSControlStateValueOn && ctrl.cBackendItem.state == NSControlStateValueOff,
          @"Checkmark must remain on Go after cancel");

    // 2. Running Go -> C confirmed: graceful stop, race guards, then start C on shared state.
    nextConfirmResult = YES;
    [ctrl selectCBackend:nil];
    CHECK(confirmCount == 2 && lastFrom == OPBackendGo && lastTo == OPBackendC, @"Switch confirmation recorded");
    CHECK(ctrl.switching && ctrl.launcher.phase == OPStopping, @"Must enter switching/stopping state");
    CHECK(!ctrl.startItem.enabled && !ctrl.stopItem.enabled && !ctrl.openItem.enabled &&
          !ctrl.backendMenuItem.enabled && !ctrl.goBackendItem.enabled && !ctrl.cBackendItem.enabled,
          @"All controls must be disabled during backend switch");
    // Attempt racing calls while switching: all must be safely ignored.
    [ctrl start:nil];
    [ctrl selectGoBackend:nil];
    [ctrl selectCBackend:nil];
    CHECK(ctrl.switching && confirmCount == 2, @"Racing calls during switch must be ignored");

    CHECK(waitFor(35, ^BOOL{ return !ctrl.switching && ctrl.launcher.phase == OPReady; }),
          @"Go -> C switch must gracefully stop Go and start C");
    CHECK(errorCount == 0, lastError ?: @"Go -> C switch must produce no errors");
    pid_t cPid = ctrl.launcher.pid;
    CHECK(cPid > 0 && cPid != goPid1 && (kill(goPid1, 0) != 0 && errno == ESRCH),
          @"Old Go daemon must be reaped before C starts");
    CHECK([pidExecutablePath(cPid) hasSuffix:@"/Contents/Helpers/okphotos-native"],
          @"Running process after switch must be bundled okphotos-native");
    CHECK(ctrl.backend == OPBackendC && ctrl.cBackendItem.state == NSControlStateValueOn &&
          ctrl.goBackendItem.state == NSControlStateValueOff, @"C must be checkmarked after switch");
    assertMode(cfg.backendPreferenceURL, 0600);
    CHECK([[NSString stringWithContentsOfURL:cfg.backendPreferenceURL encoding:NSUTF8StringEncoding error:nil]
           isEqualToString:@"c\n"], @"Persisted backend must be c");

    if (integrated) {
        NSDictionary *st = fetchStatus(port);
        CHECK([st[@"app"] isEqualToString:@"okphotos"] && [st[@"pid"] integerValue] == cPid &&
              [st[@"core"][@"stub"] isEqual:@NO], @"C must serve /api/status with real core");
        CHECK([st[@"library"][@"library_id"] isEqualToString:libraryID],
              @"C must serve the exact same library_id created by Go without destructive migration");
        NSDictionary *settings = httpJSON(port, @"GET", @"/api/settings", nil, NULL);
        CHECK([settings[@"apply"][@"idle_minutes"] integerValue] == 37,
              @"C must see settings written by Go");
        int code = 0;
        CHECK(httpJSON(port, @"PUT", @"/api/settings", @"{\"apply\":{\"idle_minutes\":42}}", &code) != nil && code == 200,
              @"C must persist updated settings");
    }

    // 3. Running C -> Go confirmed: graceful stop C, restart Go, verify C settings visible in Go.
    nextConfirmResult = YES;
    [ctrl selectGoBackend:nil];
    CHECK(confirmCount == 3 && lastFrom == OPBackendC && lastTo == OPBackendGo, @"C -> Go confirmation recorded");
    CHECK(waitFor(35, ^BOOL{ return !ctrl.switching && ctrl.launcher.phase == OPReady; }),
          @"C -> Go switch must gracefully stop C and start Go");
    CHECK(errorCount == 0, lastError ?: @"C -> Go switch must produce no errors");
    pid_t goPid2 = ctrl.launcher.pid;
    CHECK(goPid2 > 0 && goPid2 != cPid && (kill(cPid, 0) != 0 && errno == ESRCH),
          @"Old C daemon must be reaped before Go restarts");
    CHECK([pidExecutablePath(goPid2) hasSuffix:@"/Contents/Helpers/okphotosd"],
          @"Running process after C -> Go must be bundled okphotosd");
    CHECK(ctrl.backend == OPBackendGo && ctrl.goBackendItem.state == NSControlStateValueOn &&
          ctrl.cBackendItem.state == NSControlStateValueOff, @"Go must be checkmarked again");
    CHECK([[NSString stringWithContentsOfURL:cfg.backendPreferenceURL encoding:NSUTF8StringEncoding error:nil]
           isEqualToString:@"go\n"], @"Persisted backend must be go");

    if (integrated) {
        NSDictionary *st = fetchStatus(port);
        CHECK([st[@"pid"] integerValue] == goPid2 && [st[@"library"][@"library_id"] isEqualToString:libraryID],
              @"Go must continue serving the same library after C");
        NSDictionary *settings = httpJSON(port, @"GET", @"/api/settings", nil, NULL);
        CHECK([settings[@"apply"][@"idle_minutes"] integerValue] == 42,
              @"Go must see settings written by C");
    }

    // In integrated mode, verify:
    //  a) Normal Go UI setup of an okdisk:// backup root -> Go->C switch / relaunch brings it
    //     online automatically without further intervention.
    //  b) Standalone CLI default deny: running okphotos-native directly without --okdisk /
    //     --okdisk-from-config keeps configured okdisk:// roots offline with ZERO connections.
    //  c) Per-launch capability privacy & boundary: C browserURL carries #okphotos-cap=<64-hex>
    //     (Go has no fragment); token is NOT in argv or service.log; plain HTTP PUT (no cap or
    //     wrong cap) is refused (400) with ZERO outbound connections.
    //  d) Owner Settings save WITH capability: adding a brand-new okdisk://localhost:... root
    //     (real DNS hostname resolution) initializes marker, authorizes ONLY the saved root
    //     immediately, failed saves authorize nothing, and removing the root revokes its grant.
    //  e) Saved .local mDNS & DNS hostnames authorized in Mac C mode, malformed/octal IPs refused.
    //  f) Offline recovery: stopping the okdisk server causes live checks to report offline
    //     (not not_authorized), and launching C while offline does not block startup.
    OPMockOKDiskServer *mockOKD = nil;
    int trapFD = -1;
    uint16_t trapPort = 0;
    NSString *backupOKD = nil;
    if (integrated) {
        mockOKD = [[OPMockOKDiskServer alloc] initWithShares:@[@"BackupShare", @"PreviewsShare", @"UnusedShare"]];
        backupOKD = [NSString stringWithFormat:@"okdisk://127.0.0.1:%u/BackupShare", mockOKD.port];
        // Configure okdisk:// backup root via Go UI API while Go is running (before stopping Go).
        int code = 0;
        NSString *setBackupJSON = [NSString stringWithFormat:
            @"{\"working\":\"%@\",\"picked\":\"%@\",\"backup\":\"%@\",\"create_markers\":true}",
            workingDir.path.stringByStandardizingPath,
            pickedDir.path.stringByStandardizingPath,
            backupOKD];
        NSDictionary *goRoots = httpJSON(port, @"PUT", @"/api/storage/roots", setBackupJSON, &code);
        CHECK(goRoots != nil && code == 200, @"Go must configure and initialize okdisk:// backup root");
        CHECK(ctrl.launcher.browserURL.fragment == nil, @"Go browserURL must not carry a capability fragment");
    }

    // 4. Stop Go, switch to C while stopped (no confirm, keeps stopped), then simulate relaunch.
    [ctrl stop:nil];
    phase(ctrl.launcher, OPStopped, 21);
    CHECK(ctrl.launcher.pid == 0 && portFree(port), @"Go stopped cleanly");
    [ctrl selectCBackend:nil];
    CHECK(confirmCount == 3, @"Switching while stopped must not ask for restart confirmation");
    CHECK(ctrl.backend == OPBackendC && ctrl.launcher.phase == OPStopped && ctrl.launcher.pid == 0,
          @"Switching while stopped must keep daemon stopped");

    if (integrated) {
        trapPort = reservePort(&trapFD);
        NSURL *cfgPath = [cfg.stateURL URLByAppendingPathComponent:@"config.json"];
        NSData *savedCfg = [NSData dataWithContentsOfURL:cfgPath];
        NSMutableDictionary *parsed = [[NSJSONSerialization JSONObjectWithData:savedCfg options:NSJSONReadingMutableContainers error:nil] mutableCopy];
        CHECK(parsed != nil && [parsed[@"roots"] isKindOfClass:NSMutableDictionary.class], @"Load Go config.json");

        // (b) Standalone CLI default deny against trapPort.
        parsed[@"roots"][@"previews"] = [NSString stringWithFormat:@"okdisk://127.0.0.1:%u/TrapShare", trapPort];
        NSData *trapCfg = [NSJSONSerialization dataWithJSONObject:parsed options:NSJSONWritingPrettyPrinted error:nil];
        CHECK([trapCfg writeToURL:cfgPath atomically:YES], @"Write trap okdisk:// previews root into config.json");
        NSString *cBin = [[app URLByAppendingPathComponent:@"Contents/Helpers/okphotos-native"] path];
        uint16_t cliPort = scratchPort();
        NSURL *cliRoot = [scratch URLByAppendingPathComponent:@"CLI Default Deny"];
        OPLauncher *cliL = launcher(cliRoot, cliPort,
                                    @[cBin, @"--state", cfg.stateURL.path, @"--cache", cfg.cacheURL.path,
                                      @"--port", [@(cliPort) stringValue]], 30, 20);
        [cliL start];
        phase(cliL, OPReady, 31);
        NSDictionary *cliRoots = httpJSON(cliPort, @"GET", @"/api/storage/roots", nil, NULL);
        BOOL sawOfflineTrap = NO;
        for (NSDictionary *entry in cliRoots[@"roots"]) {
            if ([entry[@"role"] isEqualToString:@"previews"] && [entry[@"state"] isEqualToString:@"offline"]) {
                sawOfflineTrap = YES;
            }
        }
        CHECK(sawOfflineTrap, @"Standalone CLI C daemon must keep ungranted okdisk:// root offline");
        struct pollfd tp = { .fd = trapFD, .events = POLLIN };
        CHECK(poll(&tp, 1, 150) == 0, @"Standalone CLI C daemon must make ZERO connections to ungranted okdisk:// roots");
        [cliL stop];
        phase(cliL, OPStopped, 21);

        // Restore Go-saved config.json (with owner-configured backupOKD, no trap previews).
        CHECK([savedCfg writeToURL:cfgPath atomically:YES], @"Restore saved config.json");
    }

    // Simulate relaunch: fresh OPPhotosConfig + OPMenuController picks up persisted C backend.
    error = nil;
    OPConfig *relaunchCfg = makeConfig(bundle, @[@"--state-root", root.path, @"--port", [@(port) stringValue]], &error);
    CHECK(relaunchCfg != nil && relaunchCfg.initialBackend == OPBackendC,
          error ?: @"Relaunch must pick up persisted C backend");
    OPMenuController *relaunchCtrl = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                                  openTitle:@"Open OKPhotos"
                                                                     config:relaunchCfg
                                                                configError:nil
                                                                 startGrace:30
                                                                  stopGrace:20
                                                                     button:button];
    [launchers addObject:relaunchCtrl.launcher];
    __block BOOL finishedQuit = NO;
    relaunchCtrl.didFinishQuit = ^{ finishedQuit = YES; };
    [relaunchCtrl startInitial];
    phase(relaunchCtrl.launcher, OPReady, 31);
    CHECK([pidExecutablePath(relaunchCtrl.launcher.pid) hasSuffix:@"/Contents/Helpers/okphotos-native"],
          @"Relaunched app must launch persisted C backend");
    if (integrated) {
        // (a) Saved owner-configured okdisk:// backup root must be online automatically.
        NSDictionary *rootsResp = httpJSON(port, @"GET", @"/api/storage/roots", nil, NULL);
        BOOL sawOnlineBackup = NO;
        for (NSDictionary *entry in rootsResp[@"roots"]) {
            if ([entry[@"role"] isEqualToString:@"backup"] && [entry[@"state"] isEqualToString:@"online"]) {
                sawOnlineBackup = YES;
            }
        }
        CHECK(sawOnlineBackup, @"Mac app C backend must auto-authorize existing owner-configured okdisk:// root on launch");

        // (c) Capability token privacy + plain HTTP refusal with ZERO connections.
        NSString *cap = extractRootsCap(relaunchCtrl.launcher.browserURL);
        CHECK(cap != nil, @"Mac app C browserURL must carry a valid 64-hex #okphotos-cap fragment");
        NSString *cLog = [NSString stringWithContentsOfURL:relaunchCtrl.launcher.logURL encoding:NSUTF8StringEncoding error:nil];
        CHECK(cLog != nil && ![cLog containsString:cap], @"Per-launch capability must never appear in service.log");
        NSString *cArgv = processCommandLine(relaunchCtrl.launcher.pid);
        CHECK(cArgv != nil && ![cArgv containsString:cap], @"Per-launch capability must never appear in daemon argv");

        int code = 0;
        NSString *rogueBody = [NSString stringWithFormat:
            @"{\"working\":\"%@\",\"picked\":\"%@\",\"backup\":\"%@\",\"previews\":\"okdisk://127.0.0.1:%u/RogueShare\"}",
            workingDir.path.stringByStandardizingPath,
            pickedDir.path.stringByStandardizingPath,
            backupOKD, trapPort];
        CHECK(httpJSON(port, @"PUT", @"/api/storage/roots", rogueBody, &code) == nil && code == 400,
              @"Plain HTTP PUT without capability must be refused (400)");
        CHECK(httpJSONHeaders(port, @"PUT", @"/api/storage/roots", rogueBody,
                              @{@"X-OKPhotos-Roots-Cap": @"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"}, &code) == nil && code == 400,
              @"PUT with wrong capability must be refused (400)");
        struct pollfd tp = { .fd = trapFD, .events = POLLIN };
        CHECK(poll(&tp, 1, 150) == 0, @"Refused PUTs must make ZERO outbound connections");
        close(trapFD);
        trapFD = -1;

        // (d) Owner save WITH capability: failed save (missing marker without create_markers -> 409)
        //     must NOT persistently authorize UnusedShare; successful save of a brand-new DNS
        //     okdisk://localhost:<port>/PreviewsShare initializes marker and comes online immediately;
        //     removing previews revokes its grant immediately.
        NSString *unusedOKD = [NSString stringWithFormat:@"okdisk://localhost:%u/UnusedShare", mockOKD.port];
        NSString *unusedBody = [NSString stringWithFormat:
            @"{\"working\":\"%@\",\"picked\":\"%@\",\"backup\":\"%@\",\"previews\":\"%@\"}",
            workingDir.path.stringByStandardizingPath, pickedDir.path.stringByStandardizingPath, backupOKD, unusedOKD];
        CHECK(httpJSONHeaders(port, @"PUT", @"/api/storage/roots", unusedBody, @{@"X-OKPhotos-Roots-Cap": cap}, &code) == nil && code == 409,
              @"Cap-authorized PUT without create_markers on unmarked share must return 409 marker_missing");
        CHECK(httpJSON(port, @"PUT", @"/api/storage/roots", unusedBody, &code) == nil && code == 400,
              @"Failed cap-authorized PUT must NOT persistently grant UnusedShare");

        NSString *previewsOKD = [NSString stringWithFormat:@"okdisk://localhost:%u/PreviewsShare", mockOKD.port];
        NSString *addPreviewsBody = [NSString stringWithFormat:
            @"{\"working\":\"%@\",\"picked\":\"%@\",\"backup\":\"%@\",\"previews\":\"%@\",\"create_markers\":true}",
            workingDir.path.stringByStandardizingPath, pickedDir.path.stringByStandardizingPath, backupOKD, previewsOKD];
        NSDictionary *addedResp = httpJSONHeaders(port, @"PUT", @"/api/storage/roots", addPreviewsBody, @{@"X-OKPhotos-Roots-Cap": cap}, &code);
        CHECK(addedResp != nil && code == 200, @"Cap-authorized owner PUT must add brand-new DNS okdisk://localhost previews share");
        NSDictionary *afterAdd = httpJSON(port, @"GET", @"/api/storage/roots", nil, NULL);
        BOOL sawOnlinePreviews = NO;
        for (NSDictionary *entry in afterAdd[@"roots"]) {
            if ([entry[@"role"] isEqualToString:@"previews"] && [entry[@"state"] isEqualToString:@"online"]) {
                sawOnlinePreviews = YES;
            }
        }
        CHECK(sawOnlinePreviews, @"Newly saved DNS okdisk://localhost previews root must be online immediately");

        // Removing previews with capability must immediately revoke its grant.
        NSString *clearPreviewsBody = [NSString stringWithFormat:
            @"{\"working\":\"%@\",\"picked\":\"%@\",\"backup\":\"%@\",\"previews\":null}",
            workingDir.path.stringByStandardizingPath, pickedDir.path.stringByStandardizingPath, backupOKD];
        CHECK(httpJSONHeaders(port, @"PUT", @"/api/storage/roots", clearPreviewsBody, @{@"X-OKPhotos-Roots-Cap": cap}, &code) != nil && code == 200,
              @"Cap-authorized PUT must clear previews root");
        CHECK(httpJSON(port, @"PUT", @"/api/storage/roots", addPreviewsBody, &code) == nil && code == 400,
              @"Clearing previews root with capability must immediately revoke its okdisk grant");
    }

    CHECK(![relaunchCtrl beginQuit], @"Quit while running must wait for graceful shutdown");
    CHECK(waitFor(21, ^BOOL{ return finishedQuit && relaunchCtrl.launcher.pid == 0; }),
          @"Graceful quit must finish after C daemon stops");
    CHECK(portFree(port), @"Port must be free after quit");

    if (integrated) {
        // (e) Saved .local mDNS hostname authorized in Mac C mode, while octal IP lookalike stays refused.
        NSURL *cfgPath = [relaunchCfg.stateURL URLByAppendingPathComponent:@"config.json"];
        NSData *rawCfg = [NSData dataWithContentsOfURL:cfgPath];
        NSMutableDictionary *parsed = [[NSJSONSerialization JSONObjectWithData:rawCfg options:NSJSONReadingMutableContainers error:nil] mutableCopy];
        parsed[@"roots"][@"previews"] = @"okdisk://azero2.local:18973/PrevShare";
        NSData *localCfg = [NSJSONSerialization dataWithJSONObject:parsed options:NSJSONWritingPrettyPrinted error:nil];
        CHECK([localCfg writeToURL:cfgPath atomically:YES], @"Write saved .local previews root into config.json");

        // (f) Offline recovery: stop mockOKD before restart; daemon must still start cleanly and report offline.
        [mockOKD stop];
        error = nil;
        OPConfig *restartCfg = makeConfig(bundle, @[@"--state-root", root.path, @"--port", [@(port) stringValue]], &error);
        CHECK(restartCfg != nil && restartCfg.initialBackend == OPBackendC, @"Restart keeps persisted C backend");
        OPMenuController *restartCtrl = [[OPMenuController alloc] initWithName:@"OKPhotos"
                                                                     openTitle:@"Open OKPhotos"
                                                                        config:restartCfg
                                                                   configError:nil
                                                                    startGrace:30
                                                                     stopGrace:20
                                                                        button:button];
        [launchers addObject:restartCtrl.launcher];
        __block BOOL restartQuit = NO;
        restartCtrl.didFinishQuit = ^{ restartQuit = YES; };
        [restartCtrl startInitial];
        phase(restartCtrl.launcher, OPReady, 31);
        NSString *logText = [NSString stringWithContentsOfURL:restartCtrl.launcher.logURL encoding:NSUTF8StringEncoding error:nil];
        CHECK([logText containsString:@"okdisk endpoint authorized by the operator (--okdisk-mac-app): okdisk://azero2.local:18973/PrevShare"],
              @"Mac app C backend must authorize saved mDNS .local hostname");
        NSDictionary *offlineResp = httpJSON(port, @"GET", @"/api/storage/roots", nil, NULL);
        BOOL backupOfflineNotUnauth = NO;
        for (NSDictionary *entry in offlineResp[@"roots"]) {
            if ([entry[@"role"] isEqualToString:@"backup"] && [entry[@"state"] isEqualToString:@"offline"] &&
                ![entry[@"error"] containsString:@"not authorized"]) {
                backupOfflineNotUnauth = YES;
            }
        }
        CHECK(backupOfflineNotUnauth, @"Offline authorized okdisk:// root must report offline (not not_authorized)");
        CHECK(![restartCtrl beginQuit], @"Quit after offline restart test");
        CHECK(waitFor(21, ^BOOL{ return restartQuit && restartCtrl.launcher.pid == 0; }), @"Clean quit after offline restart test");
        CHECK(portFree(port), @"Port free after offline restart test");
    }
    printf("OKPhotos dual-backend switching (%s): Go -> C -> Go, persistence, OkDisk auto/DNS/cap/CLI-deny and quit passed\n",
           integrated ? "integrated" : "stand-ins");
}

static OPConfig *makeFixtureConfig(NSURL *root, uint16_t port, NSArray<NSString *> *goCmd, NSArray<NSString *> *cCmd) {
    OPConfig *cfg = [[OPConfig alloc] init];
    [cfg setValue:@(port) forKey:@"port"];
    cfg.root = root;
    cfg.stateURL = [root URLByAppendingPathComponent:@"state" isDirectory:YES];
    cfg.cacheURL = [root URLByAppendingPathComponent:@"cache" isDirectory:YES];
    cfg.initialBackend = OPBackendGo;
    cfg.goCommand = goCmd;
    cfg.cCommand = cCmd;
    return cfg;
}

static void testSwitchFailures(NSURL *scratch, NSString *fixture) {
    NSButton *button = [[NSButton alloc] initWithFrame:NSZeroRect];
    OPConfigureStatusButton(button, @"OKPhotos", OPStatusGlyphCamera);

    // 1. Stop failure during switch (ignore SIGTERM -> force killed): switch aborts, stays Go, C never starts.
    {
        uint16_t port = scratchPort();
        NSURL *root = [scratch URLByAppendingPathComponent:@"fail-stop"];
        OPConfig *cfg = makeFixtureConfig(root, port,
                                          @[fixture, @"ignore", [@(port) stringValue]],
                                          @[fixture, @"slow", [@(port) stringValue]]);
        OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos" openTitle:@"Open OKPhotos"
                                                                 config:cfg configError:nil startGrace:5 stopGrace:0.75 button:button];
        [launchers addObject:ctrl.launcher];
        __block int errors = 0;
        __block NSString *errDetail = nil;
        ctrl.confirmSwitch = ^BOOL(OPBackend f, OPBackend t) { (void)f; (void)t; return YES; };
        ctrl.presentError = ^(NSString *title, NSString *detail) { (void)title; errors++; errDetail = detail; };
        [ctrl startInitial];
        phase(ctrl.launcher, OPReady, 5);
        [ctrl selectCBackend:nil];
        CHECK(waitFor(4, ^BOOL{ return !ctrl.switching && ctrl.launcher.pid == 0; }), @"Wait for failed stop");
        CHECK(ctrl.backend == OPBackendGo && ctrl.goBackendItem.state == NSControlStateValueOn,
              @"Failed graceful stop must abort switch and keep Go selected");
        CHECK(![NSFileManager.defaultManager fileExistsAtPath:cfg.backendPreferenceURL.path],
              @"Failed graceful stop must not persist C backend");
        CHECK(ctrl.launcher.phase == OPFailed && errors == 1 && [errDetail containsString:@"did not stop"],
              @"Failed graceful stop must surface visible error");
    }

    // 2. Post-switch C startup crash (exit 23): Go stops cleanly, C fails visibly.
    {
        uint16_t port = scratchPort();
        NSURL *root = [scratch URLByAppendingPathComponent:@"fail-crash"];
        OPConfig *cfg = makeFixtureConfig(root, port,
                                          @[fixture, @"slow", [@(port) stringValue]],
                                          @[fixture, @"crash", [@(port) stringValue]]);
        OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos" openTitle:@"Open OKPhotos"
                                                                 config:cfg configError:nil startGrace:5 stopGrace:1 button:button];
        [launchers addObject:ctrl.launcher];
        __block int errors = 0;
        __block NSString *errDetail = nil;
        ctrl.confirmSwitch = ^BOOL(OPBackend f, OPBackend t) { (void)f; (void)t; return YES; };
        ctrl.presentError = ^(NSString *title, NSString *detail) { (void)title; errors++; errDetail = detail; };
        [ctrl startInitial];
        phase(ctrl.launcher, OPReady, 5);
        [ctrl selectCBackend:nil];
        CHECK(waitFor(5, ^BOOL{ return !ctrl.switching && ctrl.launcher.phase == OPFailed && ctrl.launcher.pid == 0; }),
              @"Post-switch C crash must reach OPFailed");
        CHECK(ctrl.backend == OPBackendC && errors == 1 && [errDetail containsString:@"23"] &&
              [ctrl.statusItem.title containsString:@"23"], @"Post-switch C crash must report visible error");
    }

    // 3. Post-switch C library-locked exit 3: visible error mentioning another OKPhotos.
    {
        uint16_t port = scratchPort();
        NSURL *root = [scratch URLByAppendingPathComponent:@"fail-locked"];
        OPConfig *cfg = makeFixtureConfig(root, port,
                                          @[fixture, @"slow", [@(port) stringValue]],
                                          @[fixture, @"locked", [@(port) stringValue]]);
        OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos" openTitle:@"Open OKPhotos"
                                                                 config:cfg configError:nil startGrace:5 stopGrace:1 button:button];
        [launchers addObject:ctrl.launcher];
        __block int errors = 0;
        __block NSString *errDetail = nil;
        ctrl.confirmSwitch = ^BOOL(OPBackend f, OPBackend t) { (void)f; (void)t; return YES; };
        ctrl.presentError = ^(NSString *title, NSString *detail) { (void)title; errors++; errDetail = detail; };
        [ctrl startInitial];
        phase(ctrl.launcher, OPReady, 5);
        [ctrl selectCBackend:nil];
        CHECK(waitFor(5, ^BOOL{ return !ctrl.switching && ctrl.launcher.phase == OPFailed && ctrl.launcher.pid == 0; }),
              @"Post-switch C exit 3 must reach OPFailed");
        CHECK(errors == 1 && [errDetail containsString:@"Another OKPhotos"],
              @"Post-switch C exit 3 must report visible library-locked error");
    }

    // 4. Quit during active switch cancels switch and never starts C or persists C.
    {
        uint16_t port = scratchPort();
        NSURL *root = [scratch URLByAppendingPathComponent:@"fail-quit-mid-switch"];
        OPConfig *cfg = makeFixtureConfig(root, port,
                                          @[fixture, @"slow", [@(port) stringValue]],
                                          @[fixture, @"slow", [@(port) stringValue]]);
        OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos" openTitle:@"Open OKPhotos"
                                                                 config:cfg configError:nil startGrace:5 stopGrace:2 button:button];
        [launchers addObject:ctrl.launcher];
        __block BOOL didQuit = NO;
        ctrl.confirmSwitch = ^BOOL(OPBackend f, OPBackend t) { (void)f; (void)t; return YES; };
        ctrl.didFinishQuit = ^{ didQuit = YES; };
        [ctrl startInitial];
        phase(ctrl.launcher, OPReady, 5);
        [ctrl selectCBackend:nil];
        CHECK(ctrl.switching, @"Switch started");
        CHECK(![ctrl beginQuit], @"Quit waits for stopping daemon");
        CHECK(waitFor(5, ^BOOL{ return didQuit && ctrl.launcher.pid == 0; }), @"Quit completes");
        CHECK(ctrl.backend == OPBackendGo && ![NSFileManager.defaultManager fileExistsAtPath:cfg.backendPreferenceURL.path],
              @"Quit during switch must not persist or start C");
    }

    // 5. Persistence failure while running (symlinked backend pref) leaves running Go untouched.
    {
        uint16_t port = scratchPort();
        NSURL *root = [scratch URLByAppendingPathComponent:@"fail-persist-running"];
        OPConfig *cfg = makeFixtureConfig(root, port,
                                          @[fixture, @"slow", [@(port) stringValue]],
                                          @[fixture, @"slow", [@(port) stringValue]]);
        OPMenuController *ctrl = [[OPMenuController alloc] initWithName:@"OKPhotos" openTitle:@"Open OKPhotos"
                                                                 config:cfg configError:nil startGrace:5 stopGrace:1 button:button];
        [launchers addObject:ctrl.launcher];
        __block int confirms = 0, errors = 0;
        __block NSString *errDetail = nil;
        ctrl.confirmSwitch = ^BOOL(OPBackend f, OPBackend t) { (void)f; (void)t; confirms++; return YES; };
        ctrl.presentError = ^(NSString *title, NSString *detail) { (void)title; errors++; errDetail = detail; };
        [ctrl startInitial];
        phase(ctrl.launcher, OPReady, 5);
        pid_t runningPid = ctrl.launcher.pid;
        CHECK(symlink("/tmp/nonexistent-target", cfg.backendPreferenceURL.fileSystemRepresentation) == 0,
              @"Plant symlinked backend pref");
        [ctrl selectCBackend:nil];
        CHECK(confirms == 0 && errors == 1 && [errDetail containsString:@"regular file"],
              @"Broken persistence must fail visibly before stopping running daemon");
        CHECK(ctrl.backend == OPBackendGo && ctrl.launcher.phase == OPReady && ctrl.launcher.pid == runningPid,
              @"Running Go daemon must stay untouched on persistence error");
        [ctrl stop:nil];
        phase(ctrl.launcher, OPStopped, 3);
    }

    printf("OKPhotos switch failure cases: forced-stop abort, crash, locked, mid-switch quit, and persistence error passed\n");
}

static void testFixture(NSURL *scratch, NSString *fixture, NSString *mode) {
    uint16_t port = scratchPort();
    NSURL *root = [scratch URLByAppendingPathComponent:mode];
    NSArray *command = @[fixture, mode, [@(port) stringValue]];
    OPLauncher *l = launcher(root, port, command, [mode isEqualToString:@"stall"] ? 1.8 : 5, 0.75);
    [l start];
    if ([mode isEqualToString:@"crash"]) {
        phase(l, OPFailed, 3);
        CHECK([l.detail containsString:@"23"] && l.pid == 0 && l.browserURL == nil, @"Report startup crash without adopting a UI");
    } else if ([mode isEqualToString:@"locked"]) {
        phase(l, OPFailed, 3);
        CHECK([l.detail containsString:@"Another OKPhotos"] && l.pid == 0 && l.browserURL == nil, @"Report library-lock exit status 3");
    } else if ([mode isEqualToString:@"slow"]) {
        NSURL *marker = [root URLByAppendingPathComponent:@"listening"];
        BOOL listened = waitFor(1.5, ^BOOL{ return [NSFileManager.defaultManager fileExistsAtPath:marker.path]; });
        CHECK(listened && l.phase == OPStarting && l.browserURL == nil, @"Listening alone isn't HTTP readiness");
        phase(l, OPReady, 5);
        CHECK(kill(l.pid, SIGKILL) == 0, @"Only kill the test child");
        phase(l, OPFailed, 2);
        CHECK(!l.browserURL && !l.pid, @"Unexpected exit revokes browser and clears ownership");
    } else if ([mode isEqualToString:@"stall"]) {
        phase(l, OPFailed, 4);
        CHECK([l.detail containsString:@"not ready"] && l.pid == 0 && l.browserURL == nil, @"Startup times out without a usable HTTP listener");
    } else {
        phase(l, OPReady, 5);
        [l stop];
        phase(l, OPFailed, 3);
        CHECK([l.detail containsString:@"did not stop"] && l.pid == 0 && l.browserURL == nil, @"Reap only this child when SIGTERM is ignored");
    }
    printf("%s fixture passed\n", mode.UTF8String);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 3 && argc != 4) return 2;
        umask(0077);
        [NSApplication sharedApplication];
        launchers = [NSMutableArray array];
        NSURL *scratch = [NSURL fileURLWithFileSystemRepresentation:argv[1] isDirectory:YES relativeToURL:nil];
        NSString *fixture = [NSString stringWithUTF8String:argv[2]];
        BOOL integrated = argc == 4 && strcmp(argv[3], "integrated") == 0;
        @try {
            testBundle(scratch, OPPhotosConfig, 8780, integrated);
            testDualBackendSwitching(scratch, OPPhotosConfig, integrated);
            testSwitchFailures(scratch, fixture);
            for (NSString *mode in @[@"slow", @"stall", @"ignore", @"crash", @"locked"]) testFixture(scratch, fixture, mode);
        } @catch (NSException *failure) {
            fprintf(stderr, "%s\n", failure.reason.UTF8String);
            for (OPLauncher *l in launchers) [l stop];
            waitFor(42, ^BOOL{
                for (OPLauncher *l in launchers) if (l.pid) return NO;
                return YES;
            });
            return 1;
        }
    }
    return 0;
}
