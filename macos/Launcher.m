#import "Launcher.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/proc_info.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static double now(void) { return NSProcessInfo.processInfo.systemUptime; }

static struct sockaddr_in loopback(uint16_t port) {
    return (struct sockaddr_in){ .sin_len = sizeof(struct sockaddr_in), .sin_family = AF_INET,
        .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
}

static int portError(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return errno;
    int on = 1;
    struct sockaddr_in addr = loopback(port);
    // Permit a restart through TIME_WAIT, not sharing a live listener (no SO_REUSEPORT).
    int rc = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 1) ? errno : 0;
    close(fd);
    return rc;
}

static BOOL ownsListener(pid_t pid, uint16_t port) {
    // Do not infer ownership from an open port, HTTP content, or a process name.
    int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (bytes <= 0 || bytes > 4 * 1024 * 1024) return NO;
    NSMutableData *fds = [NSMutableData dataWithLength:(NSUInteger)bytes + 1024];
    bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds.mutableBytes, (int)fds.length);
    const struct proc_fdinfo *entries = fds.bytes;
    for (int i = 0; i < bytes / (int)sizeof(*entries); i++) {
        if (entries[i].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
        struct socket_fdinfo info;
        if (proc_pidfdinfo(pid, entries[i].proc_fd, PROC_PIDFDSOCKETINFO, &info, sizeof(info)) != sizeof(info)) continue;
        if (info.psi.soi_family != AF_INET || info.psi.soi_kind != SOCKINFO_TCP) continue;
        const struct tcp_sockinfo *tcp = &info.psi.soi_proto.pri_tcp;
        if (tcp->tcpsi_state == TSI_S_LISTEN && tcp->tcpsi_ini.insi_lport == htons(port) &&
            tcp->tcpsi_ini.insi_laddr.ina_46.i46a_addr4.s_addr == htonl(INADDR_LOOPBACK)) return YES;
    }
    return NO;
}

static BOOL pollFor(int fd, short events, double deadline) {
    struct pollfd p = { .fd = fd, .events = events };
    int millis;
    while ((millis = (int)((deadline - now()) * 1000)) > 0) {
        int n = poll(&p, 1, millis);
        if (n < 0 && errno == EINTR) continue;
        return n > 0 && (p.revents & events);
    }
    return NO;
}

static BOOL httpReady(uint16_t port) {
    // Numeric loopback, no DNS, proxies, redirects, credentials, or cached responses.
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NO;
    BOOL ok = NO;
    int on = 1, error = 0;
    socklen_t len = sizeof(error);
    double deadline = now() + 0.8;
    struct sockaddr_in addr = loopback(port);
    if (fcntl(fd, F_SETFL, O_NONBLOCK) || setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on))) goto done;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) &&
        (errno != EINPROGRESS || !pollFor(fd, POLLOUT, deadline) ||
         getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error)) goto done;
    char request[128], line[128];
    size_t total = (size_t)snprintf(request, sizeof(request),
        "GET / HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", port);
    for (size_t sent = 0; sent < total;) {
        if (!pollFor(fd, POLLOUT, deadline)) goto done;
        ssize_t n = send(fd, request + sent, total - sent, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) goto done;
        sent += (size_t)n;
    }
    for (size_t used = 0; used < sizeof(line);) {
        if (!pollFor(fd, POLLIN, deadline)) goto done;
        ssize_t n = recv(fd, line + used, sizeof(line) - used, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) goto done;
        used += (size_t)n;
        if (memchr(line, '\n', used)) {
            ok = used >= 13 && (!memcmp(line, "HTTP/1.0 200 ", 13) || !memcmp(line, "HTTP/1.1 200 ", 13));
            break;
        }
    }
 done:
    close(fd);
    return ok;
}

static int privateLog(NSURL *root, int *lock, NSString **error) {
    // Do not chmod or follow a preexisting directory/log. Refuse insecure paths.
    const char *path = root.fileSystemRepresentation;
    if (mkdir(path, 0700) < 0 && errno != EEXIST) {
        *error = [NSString stringWithFormat:@"Cannot create private state folder: %s", strerror(errno)];
        return -1;
    }
    int dir = open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    struct stat st;
    if (dir < 0 || fstat(dir, &st) || st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) {
        if (dir >= 0) close(dir);
        *error = @"State folder must be a real directory owned by you with mode 0700";
        return -1;
    }
    // Hold the root lock until the child is reaped, including during graceful shutdown.
    if (flock(dir, LOCK_EX | LOCK_NB) < 0) {
        close(dir);
        *error = @"State folder could not be locked (another launcher may be using it)";
        return -1;
    }
    int fd = openat(dir, "service.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0777) != 0600 || st.st_nlink != 1) {
        if (fd >= 0) close(fd);
        close(dir);
        *error = @"service.log must be a regular file owned by you with mode 0600";
        return -1;
    }
    *lock = dir;
    return fd;
}

static int makeRootsCapability(NSString **outToken, int *outReadFD) {
    static const char hx[] = "0123456789abcdef";
    uint8_t raw[32];
    char hex[65];
    arc4random_buf(raw, sizeof(raw));
    for (size_t i = 0; i < sizeof(raw); i++) {
        hex[2 * i] = hx[raw[i] >> 4];
        hex[2 * i + 1] = hx[raw[i] & 15];
    }
    hex[64] = '\n';
    int fds[2] = {-1, -1};
    int rc = 0;
    if (pipe(fds) != 0) {
        rc = errno;
        goto wipe;
    }
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
        rc = errno;
        close(fds[0]);
        close(fds[1]);
        goto wipe;
    }
    // Ensure the read FD is not already 3 so posix_spawn_file_actions_adddup2(..., 3)
    // always clears FD_CLOEXEC cleanly on child FD 3.
    if (fds[0] == 3) {
        int moved = fcntl(fds[0], F_DUPFD_CLOEXEC, 4);
        if (moved < 0) {
            rc = errno;
            close(fds[0]);
            close(fds[1]);
            goto wipe;
        }
        close(fds[0]);
        fds[0] = moved;
    }
    for (size_t off = 0; off < sizeof(hex);) {
        ssize_t w = write(fds[1], hex + off, sizeof(hex) - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            rc = w < 0 ? errno : EIO;
            close(fds[0]);
            close(fds[1]);
            goto wipe;
        }
        off += (size_t)w;
    }
    close(fds[1]);
    *outToken = [[NSString alloc] initWithBytes:hex length:64 encoding:NSASCIIStringEncoding];
    *outReadFD = fds[0];
wipe:
    memset_s(raw, sizeof(raw), 0, sizeof(raw));
    memset_s(hex, sizeof(hex), 0, sizeof(hex));
    return rc;
}

static int spawnChild(pid_t *pid, NSArray<NSString *> *command, NSURL *root, int logFD, int capReadFD) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attrs;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc) return rc;
    rc = posix_spawnattr_init(&attrs);
    if (rc) { posix_spawn_file_actions_destroy(&actions); return rc; }
    sigset_t defaults, mask;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGTERM);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGPIPE);
    sigemptyset(&mask);
    rc = posix_spawnattr_setsigdefault(&attrs, &defaults) ?:
         posix_spawnattr_setsigmask(&attrs, &mask) ?:
         posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT) ?:
         posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) ?:
         posix_spawn_file_actions_adddup2(&actions, logFD, STDOUT_FILENO) ?:
         posix_spawn_file_actions_adddup2(&actions, logFD, STDERR_FILENO);
    if (!rc && capReadFD >= 0) {
        rc = posix_spawn_file_actions_adddup2(&actions, capReadFD, 3);
    }
    if (!rc) {
#if defined(__MAC_26_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
        if (@available(macOS 26.0, *)) rc = posix_spawn_file_actions_addchdir(&actions, root.fileSystemRepresentation);
        else
#endif
        {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            rc = posix_spawn_file_actions_addchdir_np(&actions, root.fileSystemRepresentation);
#pragma clang diagnostic pop
        }
    }
    NSArray<NSString *> *effective = capReadFD >= 0
        ? [command arrayByAddingObjectsFromArray:@[@"--okdisk-roots-cap-fd", @"3"]]
        : command;
    char *argv[effective.count + 1];
    for (NSUInteger i = 0; i < effective.count; i++) argv[i] = (char *)[effective[i] fileSystemRepresentation];
    argv[effective.count] = NULL;
    if (!rc) rc = posix_spawn(pid, argv[0], &actions, &attrs, argv, environ);
    posix_spawnattr_destroy(&attrs);
    posix_spawn_file_actions_destroy(&actions);
    return rc;
}

@implementation OPLauncher {
    NSURL *_root;
    NSArray<NSString *> *_command;
    NSString *_rootsCap;
    NSTimer *_timer;
    uint16_t _port;
    int _lock;
    NSUInteger _generation;
    BOOL _probing, _forced;
    double _deadline, _startGrace, _stopGrace;
    NSString *_stopError;
}

- (instancetype)initWithRoot:(NSURL *)root port:(uint16_t)port command:(NSArray<NSString *> *)command
                 startGrace:(NSTimeInterval)startGrace stopGrace:(NSTimeInterval)stopGrace {
    if ((self = [super init])) {
        _root = root; _port = port; _command = [command copy];
        _lock = -1;
        _startGrace = startGrace; _stopGrace = stopGrace;
        _detail = @"Stopped";
    }
    return self;
}

- (NSArray<NSString *> *)command { return _command; }

- (BOOL)setCommand:(NSArray<NSString *> *)command {
    if (_pid || _phase == OPStarting || _phase == OPReady || _phase == OPStopping) return NO;
    _command = [command copy];
    return YES;
}

- (BOOL)resetToStopped {
    if (_pid || _phase == OPStarting || _phase == OPReady || _phase == OPStopping) return NO;
    _stopError = nil;
    _forced = NO;
    _probing = NO;
    _phase = OPStopped;
    _detail = @"Stopped";
    return YES;
}

- (NSURL *)logURL { return [_root URLByAppendingPathComponent:@"service.log"]; }

- (void)setPhase:(OPPhase)phase detail:(NSString *)detail {
    _phase = phase;
    _detail = [detail copy];
    if (self.changed) self.changed();
}

- (NSString *)portFailure:(int)err {
    return err == EADDRINUSE ? [NSString stringWithFormat:@"Port %u is already in use", _port] :
        [NSString stringWithFormat:@"Cannot use port %u: %s", _port, strerror(err)];
}

- (void)start {
    if (_pid) return;
    _stopError = nil; _forced = NO; _probing = NO; _rootsCap = nil; _generation++;
    int busy = portError(_port);
    if (busy) { [self setPhase:OPFailed detail:[self portFailure:busy]]; return; }
    NSString *error = nil;
    int fd = privateLog(_root, &_lock, &error);
    if (fd < 0) { [self setPhase:OPFailed detail:error]; return; }
    NSString *cap = nil;
    int capReadFD = -1;
    if ([_command containsObject:@"--okdisk-mac-app"]) {
        int crc = makeRootsCapability(&cap, &capReadFD);
        if (crc) {
            close(fd);
            close(_lock);
            _lock = -1;
            [self setPhase:OPFailed detail:[NSString stringWithFormat:@"Could not create roots capability: %s", strerror(crc)]];
            return;
        }
    }
    dprintf(fd, "\n--- OKPhotos start: %s on 127.0.0.1:%u ---\n", _command.firstObject.fileSystemRepresentation, _port);
    pid_t child = 0;
    int rc = spawnChild(&child, _command, _root, fd, capReadFD);
    close(fd);
    if (capReadFD >= 0) close(capReadFD);
    if (rc) {
        close(_lock);
        _lock = -1;
        [self setPhase:OPFailed detail:[NSString stringWithFormat:@"Could not launch service: %s", strerror(rc)]];
        return;
    }
    _rootsCap = cap;
    _pid = child;
    _deadline = now() + _startGrace;
    _timer = [NSTimer timerWithTimeInterval:0.15 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [NSRunLoop.mainRunLoop addTimer:_timer forMode:NSRunLoopCommonModes];
    [self setPhase:OPStarting detail:@"Starting…"];
}

- (void)stop {
    if (!_pid || _phase == OPStopping) return;
    // Only this main-thread controller reaps the direct child. Its pid cannot be reused
    // between spawn and waitpid, including if it exited just before this signal.
    kill(_pid, SIGTERM);
    _deadline = now() + _stopGrace;
    [self setPhase:OPStopping detail:@"Stopping…"];
}

- (BOOL)reapIfExited {
    if (!_pid) return YES;
    int status = 0;
    pid_t result = waitpid(_pid, &status, WNOHANG);
    if (result == 0 || (result < 0 && errno == EINTR)) return NO;
    BOOL waiting = _phase == OPStarting;
    BOOL stopped = _phase == OPStopping;
    _pid = 0;
    _rootsCap = nil;
    close(_lock);
    _lock = -1;
    [_timer invalidate];
    _timer = nil;
    NSString *error = _stopError;
    if (!error && _forced) error = @"Service did not stop in time and was terminated";
    if (!error && result < 0) error = @"Lost the service process";
    if (!error && waiting) {
        int busy = portError(_port);
        if (busy == EADDRINUSE) error = [self portFailure:busy];
    }
    BOOL graceful = stopped && ((WIFEXITED(status) && WEXITSTATUS(status) == 0) ||
                                (WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM));
    if (!error && !graceful) {
        // okphotosd exits with 3 when another daemon holds its state folder (cmd/okphotosd).
        error = WIFEXITED(status) && WEXITSTATUS(status) == 3 ? @"Another OKPhotos is using the library; see log" :
            WIFEXITED(status) ? [NSString stringWithFormat:@"Service exited (%d); see log", WEXITSTATUS(status)] :
            [NSString stringWithFormat:@"Service stopped (signal %d); see log", WTERMSIG(status)];
    }
    [self setPhase:error ? OPFailed : OPStopped detail:error ?: @"Stopped"];
    return YES;
}

- (void)tick:(NSTimer *)timer {
    (void)timer;
    if ([self reapIfExited]) return;
    if (_phase == OPStopping) {
        if (!_forced && now() >= _deadline) {
            _forced = YES;
            kill(_pid, SIGKILL);
        }
        return;
    }
    if (_phase == OPReady) {
        if (ownsListener(_pid, _port)) return;
        _deadline = now() + _startGrace;
        [self setPhase:OPStarting detail:@"Waiting for the service listener…"];
    }
    if (now() >= _deadline) {
        _stopError = [NSString stringWithFormat:@"Service was not ready on port %u; see log", _port];
        [self stop];
        return;
    }
    if (_probing || !ownsListener(_pid, _port)) return;
    uint16_t port = _port;
    NSUInteger generation = _generation;
    _probing = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        BOOL ready = httpReady(port);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != self->_generation) return;
            self->_probing = NO;
            if (ready && self->_phase == OPStarting && ![self reapIfExited] &&
                ownsListener(self->_pid, port))
                [self setPhase:OPReady detail:[NSString stringWithFormat:@"Running on port %u", port]];
        });
    });
}

- (NSURL *)browserURL {
    if (_phase != OPReady || [self reapIfExited] || !ownsListener(_pid, _port)) return nil;
    if (_rootsCap.length > 0) {
        return [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%u/#okphotos-cap=%@", _port, _rootsCap]];
    }
    return [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%u/", _port]];
}
@end
