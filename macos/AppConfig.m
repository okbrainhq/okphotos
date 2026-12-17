#import "AppConfigInternal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void setError(NSString **error, NSString *message) {
    if (error) *error = message;
}

NSString *OPBackendIdentifier(OPBackend backend) {
    return backend == OPBackendC ? @"c" : @"go";
}

NSString *OPBackendDisplayName(OPBackend backend) {
    return backend == OPBackendC ? @"C" : @"Go";
}

BOOL OPBackendFromIdentifier(NSString *identifier, OPBackend *outBackend) {
    if ([identifier isEqualToString:@"go"]) {
        if (outBackend) *outBackend = OPBackendGo;
        return YES;
    }
    if ([identifier isEqualToString:@"c"]) {
        if (outBackend) *outBackend = OPBackendC;
        return YES;
    }
    return NO;
}

NSURL *OPHelpersURL(NSBundle *bundle) {
    return [[bundle.bundleURL URLByAppendingPathComponent:@"Contents" isDirectory:YES]
        URLByAppendingPathComponent:@"Helpers" isDirectory:YES];
}

static int openPrivateRoot(NSURL *root, BOOL createIfMissing, BOOL *missingOut, NSString **error) {
    if (missingOut) *missingOut = NO;
    const char *path = root.fileSystemRepresentation;
    if (createIfMissing && mkdir(path, 0700) < 0 && errno != EEXIST) {
        setError(error, [NSString stringWithFormat:@"Cannot create private state folder: %s", strerror(errno)]);
        return -1;
    }
    int dir = open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0) {
        if (!createIfMissing && errno == ENOENT) {
            if (missingOut) *missingOut = YES;
            return -1;
        }
        if (errno == ELOOP || errno == ENOTDIR) {
            setError(error, @"State folder must be a real directory owned by you with mode 0700");
        } else {
            setError(error, [NSString stringWithFormat:@"Cannot open private state folder: %s", strerror(errno)]);
        }
        return -1;
    }
    struct stat st;
    if (fstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) {
        close(dir);
        setError(error, @"State folder must be a real directory owned by you with mode 0700");
        return -1;
    }
    return dir;
}

static BOOL checkExistingPrefEntry(int dir, NSString **error) {
    struct stat st;
    if (fstatat(dir, "backend", &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return YES;
        setError(error, [NSString stringWithFormat:@"Cannot inspect backend preference: %s", strerror(errno)]);
        return NO;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0777) != 0600 || st.st_nlink != 1) {
        setError(error, @"Backend preference file must be a regular file owned by you with mode 0600");
        return NO;
    }
    return YES;
}

@implementation OPConfig

+ (instancetype)parseArguments:(NSArray<NSString *> *)argv defaultPort:(uint16_t)port error:(NSString **)error {
    OPConfig *c = [[self alloc] init];
    c->_port = port;
    for (NSUInteger i = 0; i < argv.count; i++) {
        NSString *flag = argv[i];
        if ([flag hasPrefix:@"-psn_"]) continue;  // older Launch Services process serial number
        NSString *value = i + 1 < argv.count ? argv[++i] : @"";
        if ([flag isEqualToString:@"--port"]) {
            int parsedPort = 0;
            NSScanner *scanner = [NSScanner scannerWithString:value];
            scanner.charactersToBeSkipped = nil;
            if ([scanner scanInt:&parsedPort] && scanner.isAtEnd && parsedPort >= 1 && parsedPort <= 65535) {
                c->_port = (uint16_t)parsedPort;
                continue;
            }
        } else if ([flag isEqualToString:@"--state-root"] && [value hasPrefix:@"/"] && value.length > 1) {
            c->_root = [NSURL fileURLWithPath:value.stringByStandardizingPath isDirectory:YES];
            continue;
        }
        setError(error, [NSString stringWithFormat:@"Invalid launch argument: %@", flag]);
        return nil;
    }
    return c;
}

- (NSArray<NSString *> *)command {
    return [self commandForBackend:self.initialBackend];
}

- (NSArray<NSString *> *)commandForBackend:(OPBackend)backend {
    return backend == OPBackendC ? self.cCommand : self.goCommand;
}

- (NSURL *)backendPreferenceURL {
    return [self.root URLByAppendingPathComponent:@"backend" isDirectory:NO];
}

- (BOOL)validateBackendPersistence:(NSString **)error {
    BOOL missing = NO;
    int dir = openPrivateRoot(self.root, NO, &missing, error);
    if (dir < 0) return missing;
    BOOL ok = checkExistingPrefEntry(dir, error);
    if (ok && faccessat(dir, ".", W_OK, 0) != 0) {
        setError(error, [NSString stringWithFormat:@"State folder is not writable: %s", strerror(errno)]);
        ok = NO;
    }
    close(dir);
    return ok;
}

- (BOOL)loadPersistedBackend:(OPBackend *)outBackend error:(NSString **)error {
    if (outBackend) *outBackend = OPBackendGo;
    BOOL missing = NO;
    int dir = openPrivateRoot(self.root, NO, &missing, error);
    if (dir < 0) return missing;
    int fd = openat(dir, "backend", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        int err = errno;
        close(dir);
        if (err == ENOENT) return YES;
        if (err == ELOOP) {
            setError(error, @"Backend preference file must be a regular file owned by you with mode 0600");
        } else {
            setError(error, [NSString stringWithFormat:@"Cannot read backend preference: %s", strerror(err)]);
        }
        return NO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0777) != 0600 || st.st_nlink != 1) {
        close(fd);
        close(dir);
        setError(error, @"Backend preference file must be a regular file owned by you with mode 0600");
        return NO;
    }
    if (st.st_size > 64) {
        close(fd);
        close(dir);
        setError(error, @"Saved backend preference is invalid (expected 'go' or 'c')");
        return NO;
    }
    char buf[65];
    size_t used = 0;
    while (used < sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            int err = errno;
            close(fd);
            close(dir);
            setError(error, [NSString stringWithFormat:@"Cannot read backend preference: %s", strerror(err)]);
            return NO;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    close(dir);
    while (used > 0 && (buf[used - 1] == '\n' || buf[used - 1] == '\r')) used--;
    buf[used] = '\0';
    NSString *value = [NSString stringWithUTF8String:buf];
    OPBackend parsed = OPBackendGo;
    if (!value || !OPBackendFromIdentifier(value, &parsed)) {
        setError(error, @"Saved backend preference is invalid (expected 'go' or 'c')");
        return NO;
    }
    if (outBackend) *outBackend = parsed;
    return YES;
}

- (BOOL)savePersistedBackend:(OPBackend)backend error:(NSString **)error {
    int dir = openPrivateRoot(self.root, YES, NULL, error);
    if (dir < 0) return NO;
    if (!checkExistingPrefEntry(dir, error)) {
        close(dir);
        return NO;
    }
    char payload[8];
    int plen = snprintf(payload, sizeof(payload), "%s\n", OPBackendIdentifier(backend).UTF8String);
    if (plen <= 0 || (size_t)plen >= sizeof(payload)) {
        close(dir);
        setError(error, @"Cannot encode backend preference");
        return NO;
    }
    static unsigned int counter = 0;
    char tmpName[64];
    int fd = -1;
    for (int attempt = 0; attempt < 32; attempt++) {
        snprintf(tmpName, sizeof(tmpName), ".backend.tmp.%ld.%u", (long)getpid(), ++counter);
        fd = openat(dir, tmpName, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) {
        int err = errno;
        close(dir);
        setError(error, [NSString stringWithFormat:@"Cannot save backend preference: %s", strerror(err)]);
        return NO;
    }
    size_t sent = 0;
    while (sent < (size_t)plen) {
        ssize_t n = write(fd, payload + sent, (size_t)plen - sent);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            int err = n < 0 ? errno : EIO;
            close(fd);
            unlinkat(dir, tmpName, 0);
            close(dir);
            setError(error, [NSString stringWithFormat:@"Cannot write backend preference: %s", strerror(err)]);
            return NO;
        }
        sent += (size_t)n;
    }
    if (fsync(fd) != 0) {
        int err = errno;
        close(fd);
        unlinkat(dir, tmpName, 0);
        close(dir);
        setError(error, [NSString stringWithFormat:@"Cannot flush backend preference: %s", strerror(err)]);
        return NO;
    }
    close(fd);
    if (!checkExistingPrefEntry(dir, error)) {
        unlinkat(dir, tmpName, 0);
        close(dir);
        return NO;
    }
    if (renameat(dir, tmpName, dir, "backend") != 0) {
        int err = errno;
        unlinkat(dir, tmpName, 0);
        close(dir);
        setError(error, [NSString stringWithFormat:@"Cannot install backend preference: %s", strerror(err)]);
        return NO;
    }
    (void)fsync(dir);
    close(dir);
    return YES;
}

@end
