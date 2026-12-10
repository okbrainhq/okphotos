#import "AppConfig.h"

@interface OPConfig ()
@property(nonatomic, readwrite, copy) NSArray<NSString *> *command;
@property(nonatomic, readwrite, copy) NSURL *root;
// root is nil unless --state-root was given; the factory then picks the default layout.
+ (instancetype)parseArguments:(NSArray<NSString *> *)argv defaultPort:(uint16_t)port error:(NSString **)error;
@end

NSURL *OPHelpersURL(NSBundle *bundle);
