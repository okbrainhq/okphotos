package ingest

import (
	"image"
	"image/draw"
	"math"
)

// Downscaling for thumbnails and previews, in pure Go (the core's Lanczos resizer, okp__resize8,
// is internal to libokphoto and not part of okphoto.h).
//
// Method: exact area averaging (a box filter whose support is the output pixel's footprint, with
// fractional weights at the edges). For the reductions import makes (a 47-megapixel embedded
// JPEG to 2048 px, then 2048 px to 384 px) it is free of aliasing and as sharp as a box filter
// can be. A JPEG decodes to Y'CbCr; area averaging is linear and the Y'CbCr → R'G'B' conversion
// is affine, so the planes are averaged at their own resolution and converted once per output
// pixel. That keeps the cost near one multiply-add per source sample. Averaging happens on the
// encoded (gamma) values, which slightly darkens fine bright-dark detail; acceptable for a
// 384 px thumbnail and a 2048 px culling preview (rendered previews replace them when WP-A4 lands).

// fitSize is the largest size with w:h's aspect ratio inside max x max, never larger than w x h,
// each side at least 1.
func fitSize(w, h, max int) (int, int) {
	if w <= max && h <= max {
		return w, h
	}
	if w >= h {
		nh := int(math.Round(float64(h) * float64(max) / float64(w)))
		return max, clampMin1(nh)
	}
	nw := int(math.Round(float64(w) * float64(max) / float64(h)))
	return clampMin1(nw), max
}

func clampMin1(v int) int {
	if v < 1 {
		return 1
	}
	return v
}

// span is the footprint of one output sample in source samples: indices [first, first+len(w)).
type span struct {
	first int
	w     []float32
}

// spans computes, for n output samples over a source of extent ext (in source samples, at most
// size samples exist), each output sample's source indices and normalised weights.
func spans(ext float64, size, n int) []span {
	f := ext / float64(n)
	out := make([]span, n)
	for i := range out {
		a, b := float64(i)*f, float64(i+1)*f
		if b > float64(size) {
			b = float64(size)
		}
		i0 := int(math.Floor(a))
		i1 := int(math.Ceil(b))
		if i1 > size {
			i1 = size
		}
		if i0 >= i1 {
			i0 = i1 - 1
			if i0 < 0 {
				i0 = 0
			}
			out[i] = span{first: i0, w: []float32{1}}
			continue
		}
		ws := make([]float32, i1-i0)
		var sum float64
		for k := i0; k < i1; k++ {
			lo, hi := math.Max(a, float64(k)), math.Min(b, float64(k+1))
			if hi > lo {
				ws[k-i0] = float32(hi - lo)
				sum += hi - lo
			}
		}
		if sum <= 0 {
			ws = []float32{1}
			sum = 1
		}
		for k := range ws {
			ws[k] /= float32(sum)
		}
		out[i] = span{first: i0, w: ws}
	}
	return out
}

// boxPlane resamples an 8-bit image of nc interleaved channels (w x h samples per channel, rows
// stride bytes apart) covering a source extent extW x extH (in samples; extW <= w, extH <= h,
// fractional for subsampled chroma) to dw x dh, by area averaging. The result is interleaved
// float32 in 0..255.
func boxPlane(src []byte, stride, nc, w, h int, extW, extH float64, dw, dh int) []float32 {
	// Large reductions first average k x k blocks with integer sums (cheap), leaving a factor
	// between 1 and 2 for the fractional pass.
	if k := int(math.Min(extW/float64(dw), extH/float64(dh))); k >= 2 {
		src, w, h = boxInt(src, stride, nc, w, h, k)
		stride = w * nc
		extW, extH = extW/float64(k), extH/float64(k)
	}
	hs := spans(extW, w, dw)
	vs := spans(extH, h, dh)
	out := make([]float32, dw*dh*nc)
	row := make([]float32, dw*nc)
	// For each output row, the source rows it reads and their weights. Iterate source rows once,
	// scattering each horizontally resampled row into the output rows that cover it.
	type contrib struct {
		y int
		w float32
	}
	bySrc := make([][]contrib, h)
	for y, s := range vs {
		for k, wv := range s.w {
			if wv != 0 {
				bySrc[s.first+k] = append(bySrc[s.first+k], contrib{y, wv})
			}
		}
	}
	for j := 0; j < h; j++ {
		cs := bySrc[j]
		if len(cs) == 0 {
			continue
		}
		line := src[j*stride:]
		if nc == 1 {
			for x, s := range hs {
				var acc float32
				p := line[s.first:]
				for k, wv := range s.w {
					acc += wv * float32(p[k])
				}
				row[x] = acc
			}
		} else {
			for x, s := range hs {
				var a0, a1, a2 float32
				p := line[s.first*nc:]
				for k, wv := range s.w {
					q := p[k*nc:]
					a0 += wv * float32(q[0])
					a1 += wv * float32(q[1])
					a2 += wv * float32(q[2])
				}
				row[x*nc], row[x*nc+1], row[x*nc+2] = a0, a1, a2
			}
		}
		for _, c := range cs {
			o := out[c.y*dw*nc : (c.y+1)*dw*nc]
			for i, v := range row {
				o[i] += c.w * v
			}
		}
	}
	return out
}

// boxInt averages k x k blocks of an 8-bit image of nc interleaved channels (1 or 3); blocks at
// the right and bottom edges average the samples they have.
func boxInt(src []byte, stride, nc, w, h, k int) ([]byte, int, int) {
	dw, dh := (w+k-1)/k, (h+k-1)/k
	out := make([]byte, dw*dh*nc)
	sums := make([]uint32, dw*nc)
	for oy := 0; oy < dh; oy++ {
		clear(sums)
		y0, y1 := oy*k, min(oy*k+k, h)
		for y := y0; y < y1; y++ {
			row := src[y*stride : y*stride+w*nc]
			if nc == 1 {
				x := 0
				for ox := 0; ox < dw; ox++ {
					end := min(x+k, w)
					var a uint32
					for ; x < end; x++ {
						a += uint32(row[x])
					}
					sums[ox] += a
				}
				continue
			}
			x := 0
			for ox := 0; ox < dw; ox++ {
				end := min(x+k, w)
				var a0, a1, a2 uint32
				for ; x < end; x++ {
					p := row[x*nc:]
					a0 += uint32(p[0])
					a1 += uint32(p[1])
					a2 += uint32(p[2])
				}
				sums[ox*nc] += a0
				sums[ox*nc+1] += a1
				sums[ox*nc+2] += a2
			}
		}
		o := out[oy*dw*nc:]
		for ox := 0; ox < dw; ox++ {
			cnt := uint32((y1 - y0) * (min(ox*k+k, w) - ox*k))
			for c := 0; c < nc; c++ {
				o[ox*nc+c] = uint8((sums[ox*nc+c] + cnt/2) / cnt)
			}
		}
	}
	return out, dw, dh
}

// toRGBA downsizes any decoded image to dw x dh RGBA (alpha 255).
func toRGBA(img image.Image, dw, dh int) *image.RGBA {
	b := img.Bounds()
	w, h := b.Dx(), b.Dy()
	dst := image.NewRGBA(image.Rect(0, 0, dw, dh))
	switch m := img.(type) {
	case *image.YCbCr:
		ycbcrToRGBA(m, dst)
		return dst
	case *image.Gray:
		g := boxPlane(m.Pix, m.Stride, 1, w, h, float64(w), float64(h), dw, dh)
		for i, v := range g {
			c := clamp8(v)
			dst.Pix[4*i], dst.Pix[4*i+1], dst.Pix[4*i+2], dst.Pix[4*i+3] = c, c, c, 255
		}
		return dst
	}
	// Other models (CMYK JPEGs): convert to RGBA at full size first.
	full := image.NewRGBA(image.Rect(0, 0, w, h))
	draw.Draw(full, full.Bounds(), img, b.Min, draw.Src)
	rgb := make([]byte, w*h*3)
	for i := 0; i < w*h; i++ {
		copy(rgb[3*i:3*i+3], full.Pix[4*i:4*i+3])
	}
	writeRGB(boxPlane(rgb, 3*w, 3, w, h, float64(w), float64(h), dw, dh), dst)
	return dst
}

// resizeRGBA downsizes an RGBA image (alpha ignored) to dw x dh.
func resizeRGBA(src *image.RGBA, dw, dh int) *image.RGBA {
	return resizeRGBAExtent(src, float64(src.Rect.Dx()), float64(src.Rect.Dy()), dw, dh)
}

// resizeRGBAExtent downsizes the top-left extW x extH samples of an RGBA image (alpha ignored;
// the extent may end inside the last column and row) to dw x dh. A reduction below 2 on both
// axes (what is left after the core's scaled JPEG decode) takes a path with at most three
// samples per output pixel and axis; the result is the same area average.
func resizeRGBAExtent(src *image.RGBA, extW, extH float64, dw, dh int) *image.RGBA {
	w, h := src.Rect.Dx(), src.Rect.Dy()
	dst := image.NewRGBA(image.Rect(0, 0, dw, dh))
	if w >= 3 && h >= 3 && extW < 2*float64(dw) && extH < 2*float64(dh) {
		resizeSmall(src, extW, extH, dst)
		return dst
	}
	rgb := make([]byte, w*h*3)
	for y := 0; y < h; y++ {
		line := src.Pix[y*src.Stride:]
		for x := 0; x < w; x++ {
			copy(rgb[(y*w+x)*3:], line[4*x:4*x+3])
		}
	}
	writeRGB(boxPlane(rgb, 3*w, 3, w, h, extW, extH, dw, dh), dst)
	return dst
}

// tap3 is the footprint of one output sample as three consecutive source samples from first
// (weights of samples outside the footprint are zero).
type tap3 struct {
	first      int
	w0, w1, w2 float32
}

// taps3 are the spans of a reduction below 2 (at most three source samples each) in fixed form.
func taps3(ext float64, size, n int) []tap3 {
	out := make([]tap3, n)
	for i, s := range spans(ext, size, n) {
		first := min(s.first, size-3)
		var w [3]float32
		for k, wv := range s.w {
			if j := s.first + k - first; j < 3 {
				w[j] += wv
			}
		}
		out[i] = tap3{first, w[0], w[1], w[2]}
	}
	return out
}

// resizeSmall is the area average of resizeRGBAExtent for reductions below 2: every output pixel
// reads 3 x 3 source pixels (some with weight zero). Source rows are filtered horizontally once
// and kept while output rows still need them.
func resizeSmall(src *image.RGBA, extW, extH float64, dst *image.RGBA) {
	w, h := src.Rect.Dx(), src.Rect.Dy()
	dw, dh := dst.Rect.Dx(), dst.Rect.Dy()
	hs, vs := taps3(extW, w, dw), taps3(extH, h, dh)
	rows := [3][]float32{make([]float32, 3*dw), make([]float32, 3*dw), make([]float32, 3*dw)}
	have := [3]int{-1, -1, -1} // the source row each buffer holds
	hrow := func(j int) []float32 {
		slot := j % 3
		if have[slot] == j {
			return rows[slot]
		}
		have[slot] = j
		line := src.Pix[j*src.Stride : j*src.Stride+4*w]
		out := rows[slot]
		for x, t := range hs {
			p := line[4*t.first : 4*t.first+12]
			o := out[3*x : 3*x+3]
			o[0] = t.w0*float32(p[0]) + t.w1*float32(p[4]) + t.w2*float32(p[8])
			o[1] = t.w0*float32(p[1]) + t.w1*float32(p[5]) + t.w2*float32(p[9])
			o[2] = t.w0*float32(p[2]) + t.w1*float32(p[6]) + t.w2*float32(p[10])
		}
		return out
	}
	for y, t := range vs {
		r0, r1, r2 := hrow(t.first), hrow(t.first+1), hrow(t.first+2)
		o := dst.Pix[y*dst.Stride : y*dst.Stride+4*dw]
		r1, r2 = r1[:len(r0)], r2[:len(r0)]
		for x := 0; x < dw; x++ {
			i := 3 * x
			a := r0[i : i+3]
			b := r1[i : i+3]
			c := r2[i : i+3]
			q := o[4*x : 4*x+4]
			q[0] = clamp8(t.w0*a[0] + t.w1*b[0] + t.w2*c[0])
			q[1] = clamp8(t.w0*a[1] + t.w1*b[1] + t.w2*c[1])
			q[2] = clamp8(t.w0*a[2] + t.w1*b[2] + t.w2*c[2])
			q[3] = 255
		}
	}
}

func writeRGB(f []float32, dst *image.RGBA) {
	n := len(f) / 3
	for i := 0; i < n; i++ {
		dst.Pix[4*i] = clamp8(f[3*i])
		dst.Pix[4*i+1] = clamp8(f[3*i+1])
		dst.Pix[4*i+2] = clamp8(f[3*i+2])
		dst.Pix[4*i+3] = 255
	}
}

func clamp8(v float32) uint8 {
	v += 0.5
	if v <= 0 {
		return 0
	}
	if v >= 255 {
		return 255
	}
	return uint8(v)
}

// ycbcrToRGBA area-averages the three planes of m to dst's size and converts to R'G'B' (JFIF).
func ycbcrToRGBA(m *image.YCbCr, dst *image.RGBA) {
	b := m.Rect
	w, h := b.Dx(), b.Dy()
	dw, dh := dst.Rect.Dx(), dst.Rect.Dy()
	sx, sy := 1, 1
	switch m.SubsampleRatio {
	case image.YCbCrSubsampleRatio422:
		sx = 2
	case image.YCbCrSubsampleRatio420:
		sx, sy = 2, 2
	case image.YCbCrSubsampleRatio440:
		sy = 2
	case image.YCbCrSubsampleRatio411:
		sx = 4
	case image.YCbCrSubsampleRatio410:
		sx, sy = 4, 2
	}
	yp := boxPlane(m.Y[m.YOffset(b.Min.X, b.Min.Y):], m.YStride, 1, w, h, float64(w), float64(h), dw, dh)
	cw, ch := (w+sx-1)/sx, (h+sy-1)/sy
	ext := func(n, s int) float64 { return float64(n) / float64(s) }
	co := m.COffset(b.Min.X, b.Min.Y)
	cb := boxPlane(m.Cb[co:], m.CStride, 1, cw, ch, ext(w, sx), ext(h, sy), dw, dh)
	cr := boxPlane(m.Cr[co:], m.CStride, 1, cw, ch, ext(w, sx), ext(h, sy), dw, dh)
	for i := range yp {
		y, u, v := yp[i], cb[i]-128, cr[i]-128
		dst.Pix[4*i] = clamp8(y + 1.402*v)
		dst.Pix[4*i+1] = clamp8(y - 0.344136*u - 0.714136*v)
		dst.Pix[4*i+2] = clamp8(y + 1.772*u)
		dst.Pix[4*i+3] = 255
	}
}

// orient applies EXIF orientation o (1..8) to img, returning an upright image.
func orient(img *image.RGBA, o int) *image.RGBA {
	if o <= 1 || o > 8 {
		return img
	}
	w, h := img.Rect.Dx(), img.Rect.Dy()
	ow, oh := w, h
	if o >= 5 {
		ow, oh = h, w
	}
	dst := image.NewRGBA(image.Rect(0, 0, ow, oh))
	// Source pixel (x, y) goes to (dx, dy) = (x0 + x*xx + y*xy, y0 + x*yx + y*yy); written as a
	// walk over the destination offset so the inner loop is one 4-byte copy and one add.
	var x0, y0, xx, xy, yx, yy int
	switch o {
	case 2: // mirror horizontal
		x0, xx, yy = w-1, -1, 1
	case 3: // rotate 180
		x0, y0, xx, yy = w-1, h-1, -1, -1
	case 4: // mirror vertical
		y0, xx, yy = h-1, 1, -1
	case 5: // transpose
		xy, yx = 1, 1
	case 6: // rotate 90 clockwise
		x0, xy, yx = h-1, -1, 1
	case 7: // transverse
		x0, y0, xy, yx = h-1, w-1, -1, -1
	case 8: // rotate 90 counter-clockwise
		y0, xy, yx = w-1, 1, -1
	}
	step := 4*xx + dst.Stride*yx // destination offset change per source x
	for y := 0; y < h; y++ {
		src := img.Pix[y*img.Stride : y*img.Stride+4*w]
		at := (y0+y*yy)*dst.Stride + 4*(x0+y*xy)
		for x := 0; x < 4*w; x += 4 {
			d := dst.Pix[at : at+4 : at+4]
			s := src[x : x+4 : x+4]
			d[0], d[1], d[2], d[3] = s[0], s[1], s[2], s[3]
			at += step
		}
	}
	return dst
}
