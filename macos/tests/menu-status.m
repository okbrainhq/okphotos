#import "MenuStatus.h"

#define CHECK(predicate, message) do { if (!(predicate)) { fprintf(stderr, "%s\n", message); return 1; } } while (0)

int main(void) {
    @autoreleasepool {
        // Exercise a real AppKit button without creating a status item or running the app.
        [NSApplication sharedApplication];
        NSButton *button = [[NSButton alloc] initWithFrame:NSZeroRect];
        NSString *name = @"OKPhotos";
        OPConfigureStatusButton(button, name, OPStatusGlyphCamera);
        CHECK(button.title.length == 0 && button.imagePosition == NSImageOnly, "Status button must be icon-only");
        CHECK(button.image != nil && button.image.isTemplate, "Status icon must be a template image");
        CHECK([button.accessibilityLabel isEqualToString:name], "Status button must expose its app name to accessibility");
        CHECK([button.toolTip isEqualToString:[name stringByAppendingString:@": Stopped"]], "Initial tooltip must name the app and state");
        OPSetStatusButtonDetail(button, name, @"Running");
        CHECK([button.toolTip isEqualToString:[name stringByAppendingString:@": Running"]], "Tooltip must refresh without losing the app name");
        CHECK([button.accessibilityLabel isEqualToString:name], "A status change must preserve the accessibility label");
        NSData *buttonIcon = button.image.TIFFRepresentation;
        CHECK(buttonIcon.length > 0, "Status icon must render");
        NSImage *fallback = OPStatusImage(OPStatusGlyphCamera, NO);
        NSData *bitmap = fallback.TIFFRepresentation;
        CHECK(fallback.isTemplate && bitmap.length > 0, "Fallback glyph must also render as a template image");
        puts("PASS: icon-only OKPhotos status button, template glyph/fallback, accessible name and tooltip");
    }
    return 0;
}
