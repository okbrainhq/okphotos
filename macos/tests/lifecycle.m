#import "Launcher.h"
#import "AppConfig.h"
#include <arpa/inet.h>
#include <signal.h>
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

static NSDictionary *fetchStatus(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    struct sockaddr_in address = { .sin_len = sizeof(address), .sin_family = AF_INET,
        .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) { close(fd); return nil; }
    char req[128];
    int len = snprintf(req, sizeof(req),
        "GET /api/status HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", port);
    if (len <= 0 || send(fd, req, (size_t)len, 0) != len) { close(fd); return nil; }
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
    if (![head hasPrefix:@"HTTP/1.1 200 "]) return nil;
    NSData *body = [raw subdataWithRange:NSMakeRange(NSMaxRange(split), raw.length - NSMaxRange(split))];
    id json = [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL];
    return [json isKindOfClass:NSDictionary.class] ? json : nil;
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
    CHECK(stat(url.fileSystemRepresentation, &st) == 0 && (st.st_mode & 0777) == mode, url.path);
}

// Ported from OKDisk's macos/tests/lifecycle.m (WP-E4). Exercises the launcher with the real
// relocated bundle (integrated: okphotosd and okphotoctl) or with stand-ins, then with fixture.c.
static void testBundle(NSURL *scratch, OPConfigFactory makeConfig, uint16_t defaultPort, BOOL integrated) {
    NSURL *app = [scratch URLByAppendingPathComponent:@"Relocated Apps/OKPhotos.app"];
    NSURL *root = [scratch URLByAppendingPathComponent:@"OKPhotos State"];
    NSBundle *bundle = [NSBundle bundleWithURL:app];
    NSString *error = nil;
    OPConfig *defaults = makeConfig(bundle, @[], &error);
    CHECK(defaults != nil && defaults.port == defaultPort, error ?: @"Default port");
    CHECK([defaults.root.lastPathComponent isEqualToString:@"OKPhotos"] &&
          [defaults.root.URLByDeletingLastPathComponent.lastPathComponent isEqualToString:@"Logs"], @"Private default root in ~/Library/Logs");
    CHECK([defaults.command containsObject:@"--state"] && [defaults.command containsObject:@"--cache"], @"STATE and CACHE are passed explicitly");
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
    // The real daemon creates its catalog on the first start: allow it more than a stand-in.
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
        launchers = [NSMutableArray array];
        NSURL *scratch = [NSURL fileURLWithFileSystemRepresentation:argv[1] isDirectory:YES relativeToURL:nil];
        NSString *fixture = [NSString stringWithUTF8String:argv[2]];
        BOOL integrated = argc == 4 && strcmp(argv[3], "integrated") == 0;
        @try {
            testBundle(scratch, OPPhotosConfig, 8780, integrated);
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
