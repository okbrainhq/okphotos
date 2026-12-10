#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

// Vector master in a 100 x 100, y-down grid (ported from OKDisk's macos/assets/render-icon.m,
// WP-E4). The tile keeps OKDisk's charcoal and amber, which OKPhotos' theme shares; the glyph is
// the UI's "brand" camera (internal/server/static/lib/icons.js, a 24 x 24 path mapped by
// x' = 14 + 3x, y' = 14 + 3y) and echoes MenuStatus.m's template.
static CGColorRef color(CGColorSpaceRef space, unsigned rgb) CF_RETURNS_RETAINED {
    CGFloat rgba[] = { ((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0,
                       (rgb & 255) / 255.0, 1 };
    return CGColorCreate(space, rgba);
}

static void solid(CGContextRef ctx, CGColorSpaceRef space, unsigned rgb) {
    CGColorRef c = color(space, rgb);
    CGContextSetFillColorWithColor(ctx, c);
    CGColorRelease(c);
}

static void gradient(CGContextRef ctx, CGColorSpaceRef space, CGPathRef path,
                     unsigned top, unsigned bottom, CGFloat y0, CGFloat y1) {
    CGColorRef first = color(space, top), last = color(space, bottom);
    const void *stops[] = { first, last };
    CFArrayRef colors = CFArrayCreate(NULL, stops, 2, &kCFTypeArrayCallBacks);
    CGGradientRef ramp = CGGradientCreateWithColors(space, colors, NULL);
    CGContextSaveGState(ctx);
    CGContextAddPath(ctx, path);
    CGContextClip(ctx);
    CGContextDrawLinearGradient(ctx, ramp, CGPointMake(50, y0), CGPointMake(50, y1),
                                kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGContextRestoreGState(ctx);
    CGGradientRelease(ramp);
    CFRelease(colors);
    CGColorRelease(last);
    CGColorRelease(first);
}

static CGPathRef tilePath(CGFloat scale, CGFloat dy) CF_RETURNS_RETAINED {
    CGMutablePathRef path = CGPathCreateMutable();
    // The two Béziers of each corner blend into straight sides. Rotate the
    // same top-right corner around the center to keep the tile symmetric.
    CGPathMoveToPoint(path, NULL, 63, 10);
    const CGAffineTransform turns[] = {
        { 1, 0, 0, 1, 0, 0 }, { 0, 1, -1, 0, 100, 0 },
        { -1, 0, 0, -1, 100, 100 }, { 0, -1, 1, 0, 0, 100 }
    };
    for (size_t i = 0; i < sizeof(turns) / sizeof(turns[0]); i++) {
        CGPathAddLineToPoint(path, &turns[i], 63, 10);
        CGPathAddCurveToPoint(path, &turns[i], 75.5, 10, 79.5, 12.5, 83.5, 16.5);
        CGPathAddCurveToPoint(path, &turns[i], 87.5, 20.5, 90, 24.5, 90, 37);
    }
    CGPathCloseSubpath(path);
    CGAffineTransform transform = CGAffineTransformMake(scale, 0, 0, scale,
                                                        50 * (1 - scale), 50 * (1 - scale) + dy);
    CGPathRef result = CGPathCreateCopyByTransformingPath(path, &transform);
    CGPathRelease(path);
    return result;
}

static void fill(CGContextRef ctx, CGPathRef path) {
    CGContextAddPath(ctx, path);
    CGContextFillPath(ctx);
}

static void drawTile(CGContextRef ctx, CGColorSpaceRef space, BOOL compact) {
    CGPathRef rim = tilePath(1, 0), face = tilePath(compact ? 0.96 : 0.975, 0);
    if (!compact) {
        CGPathRef shadow = tilePath(1, 1.7);
        CGContextSetRGBFillColor(ctx, 0, 0, 0, 0.25);
        fill(ctx, shadow);
        CGPathRelease(shadow);
    }
    gradient(ctx, space, rim, 0x856c47, 0x4f4435, 10, 90);
    gradient(ctx, space, face, 0x3c3022, 0x161615, 10, 86);
    CGPathRelease(face);
    CGPathRelease(rim);
}

static void drawCamera(CGContextRef ctx, CGColorSpaceRef space, BOOL compact) {
    // Body with the raised top: M3 7h4l2-3h6l2 3h4v13H3z in the UI's 24 x 24 grid.
    CGMutablePathRef body = CGPathCreateMutable();
    CGPathMoveToPoint(body, NULL, 23, 35);
    CGPathAddLineToPoint(body, NULL, 35, 35);
    CGPathAddLineToPoint(body, NULL, 41, 26);
    CGPathAddLineToPoint(body, NULL, 59, 26);
    CGPathAddLineToPoint(body, NULL, 65, 35);
    CGPathAddLineToPoint(body, NULL, 77, 35);
    CGPathAddLineToPoint(body, NULL, 77, 74);
    CGPathAddLineToPoint(body, NULL, 23, 74);
    CGPathCloseSubpath(body);
    gradient(ctx, space, body, 0xffd489, 0xe3a443, 26, 74);
    CGPathRelease(body);
    // The lens: a dark well, an amber ring, a dark centre (the UI's circle of radius 3.5).
    CGFloat well = compact ? 30 : 27;
    solid(ctx, space, 0x211b15);
    CGContextFillEllipseInRect(ctx, CGRectMake(50 - well / 2, 56 - well / 2, well, well));
    if (!compact) {
        solid(ctx, space, 0x9e733b);
        CGContextFillEllipseInRect(ctx, CGRectMake(50 - 10.5, 56 - 10.5, 21, 21));
        solid(ctx, space, 0x211b15);
        CGContextFillEllipseInRect(ctx, CGRectMake(50 - 7, 56 - 7, 14, 14));
        solid(ctx, space, 0xffd489);
        CGContextFillEllipseInRect(ctx, CGRectMake(53, 50, 3.5, 3.5));
    }
}

static BOOL writePNG(NSURL *url, size_t pixels) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = space ? CGBitmapContextCreate(NULL, pixels, pixels, 8, 0, space,
                                                      (CGBitmapInfo)kCGImageAlphaPremultipliedLast) : NULL;
    if (!ctx) {
        if (space) CGColorSpaceRelease(space);
        return NO;
    }
    const CGFloat unit = (CGFloat)pixels / 100.0;
    CGContextClearRect(ctx, CGRectMake(0, 0, pixels, pixels));
    CGContextTranslateCTM(ctx, 0, pixels);
    CGContextScaleCTM(ctx, unit, -unit);
    BOOL compact = pixels <= 32;
    drawTile(ctx, space, compact);
    drawCamera(ctx, space, compact);

    CGImageRef image = CGBitmapContextCreateImage(ctx);
    CGImageDestinationRef png = image ? CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                                         CFSTR("public.png"), 1, NULL) : NULL;
    BOOL success = NO;
    if (png) {
        CGImageDestinationAddImage(png, image, NULL);
        success = CGImageDestinationFinalize(png);
        CFRelease(png);
    }
    if (image) CGImageRelease(image);
    CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    return success;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc != 3 || strcmp(argv[1], "OKPhotos") != 0) {
            fprintf(stderr, "usage: render-icon OKPhotos OUTPUT.iconset\n");
            return 2;
        }
        NSURL *folder = [NSURL fileURLWithFileSystemRepresentation:argv[2] isDirectory:YES relativeToURL:nil];
        const size_t sizes[] = { 16, 32, 128, 256, 512 };
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            for (size_t scale = 1; scale <= 2; scale++) {
                NSString *name = [NSString stringWithFormat:@"icon_%zux%zu%@.png", sizes[i], sizes[i],
                                  scale == 2 ? @"@2x" : @""];
                if (!writePNG([folder URLByAppendingPathComponent:name], sizes[i] * scale)) {
                    fprintf(stderr, "Could not write %s/%s\n", argv[2], name.UTF8String);
                    return 1;
                }
            }
        }
    }
    return 0;
}
