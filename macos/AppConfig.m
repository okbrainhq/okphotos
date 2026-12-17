#import "AppConfigInternal.h"

static void setError(NSString **error, NSString *message) {
    if (error) *error = message;
}

NSURL *OPHelpersURL(NSBundle *bundle) {
    return [[bundle.bundleURL URLByAppendingPathComponent:@"Contents" isDirectory:YES]
        URLByAppendingPathComponent:@"Helpers" isDirectory:YES];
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

@end
