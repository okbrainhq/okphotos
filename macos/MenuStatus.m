#import "MenuStatus.h"

static NSImage *fallbackImage(OPStatusGlyph glyph) {
    (void)glyph;
    return [NSImage imageWithSize:NSMakeSize(18, 16) flipped:NO drawingHandler:^BOOL(NSRect rect) {
        (void)rect;
        // Only the alpha mask matters for a template image. The UI's "brand" camera
        // (internal/server/static/lib/icons.js): a body with a raised top and a round lens.
        [NSColor.blackColor set];
        NSBezierPath *body = [NSBezierPath bezierPath];
        [body moveToPoint:NSMakePoint(2, 2)];
        [body lineToPoint:NSMakePoint(16, 2)];
        [body lineToPoint:NSMakePoint(16, 11)];
        [body lineToPoint:NSMakePoint(12.5, 11)];
        [body lineToPoint:NSMakePoint(11, 13.5)];
        [body lineToPoint:NSMakePoint(7, 13.5)];
        [body lineToPoint:NSMakePoint(5.5, 11)];
        [body lineToPoint:NSMakePoint(2, 11)];
        [body closePath];
        body.lineWidth = 1.25;
        [body stroke];
        NSBezierPath *lens = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(6, 3.75, 6, 6)];
        lens.lineWidth = 1.25;
        [lens stroke];
        return YES;
    }];
}

NSImage *OPStatusImage(OPStatusGlyph glyph, BOOL preferSystemSymbol) {
    NSImage *image = nil;
    if (preferSystemSymbol) {
        NSImageSymbolConfiguration *config = [NSImageSymbolConfiguration configurationWithPointSize:14
                                                                                             weight:NSFontWeightMedium];
        image = [[NSImage imageWithSystemSymbolName:@"camera" accessibilityDescription:nil] imageWithSymbolConfiguration:config];
    }
    if (!image) image = fallbackImage(glyph);
    image.template = YES;
    return image;
}

void OPSetStatusButtonDetail(NSButton *button, NSString *name, NSString *detail) {
    button.toolTip = [NSString stringWithFormat:@"%@: %@", name, detail];
}

void OPConfigureStatusButton(NSButton *button, NSString *name, OPStatusGlyph glyph) {
    button.title = @"";
    button.image = OPStatusImage(glyph, YES);
    button.imagePosition = NSImageOnly;
    button.imageScaling = NSImageScaleNone;
    [button setAccessibilityLabel:name];
    OPSetStatusButtonDetail(button, name, @"Stopped");
}
