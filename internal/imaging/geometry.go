package imaging

import "math"

// DevelopedSize returns the size of the developed image (docs/PIPELINE.md 6, PARAMS.md 6) of a
// width x height base in sensor orientation with the given EXIF orientation: the crop rectangle
// of the upright image rounded to nearest (at least 1 x 1), exchanged for rotate 90 and 270.
// With noCrop the crop is ignored. It is the arithmetic of okp_render_size
// (core/src/geometry/developed.c), done in Go so that sizes at scale 1 are known without
// building a scale-1 base; TestDevelopedSizeMatchesCore pins the two together.
func DevelopedSize(width, height, orientation int, g Geometry, noCrop bool) (w, h int) {
	upW, upH := width, height
	if orientation >= 5 {
		upW, upH = height, width
	}
	cw, ch := g.CropW*float64(upW), g.CropH*float64(upH)
	if noCrop {
		cw, ch = float64(upW), float64(upH)
	}
	dw, dh := math.Max(math.Floor(cw+0.5), 1), math.Max(math.Floor(ch+0.5), 1)
	if g.Rotate == 90 || g.Rotate == 270 {
		dw, dh = dh, dw
	}
	return int(dw), int(dh)
}
