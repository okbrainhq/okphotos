#import <AppKit/AppKit.h>

typedef NS_ENUM(NSInteger, OPStatusGlyph) { OPStatusGlyphCamera };

NSImage *OPStatusImage(OPStatusGlyph glyph, BOOL preferSystemSymbol);
void OPConfigureStatusButton(NSButton *button, NSString *name, OPStatusGlyph glyph);
void OPSetStatusButtonDetail(NSButton *button, NSString *name, NSString *detail);
