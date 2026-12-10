package ingest

import (
	"bytes"
	"context"
	"fmt"
	"image"
	"math"
	"os"
	"path/filepath"
	"sort"
	"testing"
	"time"

	"okphotos/internal/imaging"
	"okphotos/internal/samples"
)

func clampF(f float32) float32 { return max(0, min(f, 255)) }

// lanczosReference is the high-quality reference of the rendition comparison: the full-size
// image/jpeg decode, converted to R'G'B' with the JFIF equations in float (no rounding), reduced
// to dw x dh with a separable Lanczos-3 filter widened by the reduction factor (edges
// replicated). Same size copies. The reference shares image/jpeg's IDCT rounding with the old
// path, and for a picture that is not reduced it is the old path's own arithmetic.
func lanczosReference(img image.Image, dw, dh int) *image.RGBA {
	b := img.Bounds()
	w, h := b.Dx(), b.Dy()
	type tap struct {
		first int
		w     []float32
	}
	taps := func(n, dn int) []tap {
		f := math.Max(float64(n)/float64(dn), 1)
		out := make([]tap, dn)
		for i := range out {
			c := (float64(i)+0.5)*float64(n)/float64(dn) - 0.5
			lo, hi := int(math.Ceil(c-3*f)), int(math.Floor(c+3*f))
			ws := make([]float32, hi-lo+1)
			var sum float64
			for j := lo; j <= hi; j++ {
				x := (float64(j) - c) / f
				v := 1.0
				if x != 0 {
					v = 3 * math.Sin(math.Pi*x) * math.Sin(math.Pi*x/3) / (math.Pi * math.Pi * x * x)
				}
				if math.Abs(x) >= 3 {
					v = 0
				}
				ws[j-lo] = float32(v)
				sum += v
			}
			for k := range ws {
				ws[k] /= float32(sum)
			}
			out[i] = tap{lo, ws}
		}
		return out
	}
	clampI := func(v, n int) int { return max(0, min(v, n-1)) }
	hs, vs := taps(w, dw), taps(h, dh)
	rows := make([]float32, h*dw*3)
	line := make([]float32, w*3)
	for y := 0; y < h; y++ {
		switch m := img.(type) {
		case *image.YCbCr:
			for x := 0; x < w; x++ {
				yi, ci := m.YOffset(b.Min.X+x, b.Min.Y+y), m.COffset(b.Min.X+x, b.Min.Y+y)
				yy, u, v := float32(m.Y[yi]), float32(m.Cb[ci])-128, float32(m.Cr[ci])-128
				line[3*x], line[3*x+1], line[3*x+2] = clampF(yy+1.402*v), clampF(yy-0.344136*u-0.714136*v), clampF(yy+1.772*u)
			}
		case *image.Gray:
			for x := 0; x < w; x++ {
				v := float32(m.Pix[m.PixOffset(b.Min.X+x, b.Min.Y+y)])
				line[3*x], line[3*x+1], line[3*x+2] = v, v, v
			}
		default:
			for x := 0; x < w; x++ {
				r, g, bl, _ := img.At(b.Min.X+x, b.Min.Y+y).RGBA()
				line[3*x], line[3*x+1], line[3*x+2] = float32(r>>8), float32(g>>8), float32(bl>>8)
			}
		}
		o := rows[y*dw*3:]
		for x, t := range hs {
			var r, g, bl float32
			for k, wv := range t.w {
				j := 3 * clampI(t.first+k, w)
				r += wv * line[j]
				g += wv * line[j+1]
				bl += wv * line[j+2]
			}
			o[3*x], o[3*x+1], o[3*x+2] = r, g, bl
		}
	}
	dst := image.NewRGBA(image.Rect(0, 0, dw, dh))
	acc := make([]float32, dw*3)
	for y, t := range vs {
		clear(acc)
		for k, wv := range t.w {
			src := rows[clampI(t.first+k, h)*dw*3:][:dw*3]
			for i, v := range src {
				acc[i] += wv * v
			}
		}
		o := dst.Pix[y*dst.Stride:]
		for x := 0; x < dw; x++ {
			o[4*x], o[4*x+1], o[4*x+2], o[4*x+3] = clamp8(acc[3*x]), clamp8(acc[3*x+1]), clamp8(acc[3*x+2]), 255
		}
	}
	return dst
}

// sampleJPEG is one JPEG stream of the sample set: an embedded preview or a JPEG original.
type sampleJPEG struct {
	id, body, kind string
	damaged        bool
	data           []byte
	orientation    int
}

// sampleJPEGs extracts the embedded JPEG of every RAW sample (through okphotoctl, as the import
// does) and reads every JPEG original. Samples without one (empty files) are skipped.
func sampleJPEGs(t *testing.T) []sampleJPEG {
	set := samples.Open(t)
	c := ctl{path: ctlPath(t), timeout: time.Minute}
	tmp := t.TempDir()
	var out []sampleJPEG
	for _, s := range set.Select() {
		switch s.Kind {
		case "raw":
			p := filepath.Join(tmp, "e.jpg")
			os.Remove(p)
			fd, err := c.decodeFirst(context.Background(), s.Path, p)
			if err != nil || fd.preview == "" || fd.meta == nil {
				continue
			}
			b, err := os.ReadFile(fd.preview)
			if err != nil {
				t.Fatal(err)
			}
			out = append(out, sampleJPEG{s.ID, s.Body, "embedded", s.Damaged != "", b, fd.meta.Orientation})
		case "jpeg":
			b, err := os.ReadFile(s.Path)
			if err != nil {
				t.Fatal(err)
			}
			out = append(out, sampleJPEG{s.ID, s.Body, "original", s.Damaged != "", b, 1})
		}
	}
	return out
}

// Rendition quality bounds (TestSamplesJPEGDecoder), PSNR against the Lanczos reference.
//
// A reduced picture (Q2, A7C II, A7 IV): the scaled decode path may be at most
// renditionMaxLossDB below the image/jpeg path and must reach renditionMinPSNR. Measured: Q2
// preview 56.16 against 56.04 dB (+0.13), Q2 JPEG original 45.53 against 45.38 (+0.15), A7 IV
// 47.77 against 44.49 (+3.28), A7C II 53.68 against 55.00 (-1.32). The A7C II difference is
// rounding, not filtering: both are within a third of a level RMS of the reference, which is
// made from image/jpeg's decode and so shares the old path's IDCT rounding, and the new path
// rounds to 8 bits once more (after the decode, before the last resize).
//
// A picture that is not reduced (RX100 VII, 1616 px): the image/jpeg path is the reference
// itself there, so only the absolute bound renditionMinPSNRSameSize applies. Measured: 61.03 dB,
// the difference of two integer IDCTs.
const (
	renditionMaxLossDB       = 1.5
	renditionMinPSNR         = 45.0
	renditionMinPSNRSameSize = 58.0
)

// TestSamplesJPEGDecoder runs the core's JPEG decoder over every embedded preview and JPEG
// original of the sample set. Each stream must decode at the scale the import uses, or be
// refused as "unsupported" and decode through image/jpeg (the explained fallback); a stream
// image/jpeg cannot read either (a preview cut off by a truncated file) is reported. It logs the
// variants found, and for one stream per body and kind compares both rendition paths with a
// high-quality reference (PSNR of the 2048 px preview against lanczosReference).
func TestSamplesJPEGDecoder(t *testing.T) {
	all := sampleJPEGs(t)
	if len(all) == 0 {
		t.Fatal("no JPEG streams in the sample set")
	}
	variants := map[string]int{}
	compared := map[string]bool{}
	var fast, fallback, unreadable int
	for _, s := range all {
		info, err := imaging.ReadJPEGInfo(s.data)
		key := s.body + " " + s.kind
		if err != nil {
			e, ok := err.(*imaging.Error)
			_, _, _, gerr := previewOfJPEG(s.data, true)
			switch {
			case ok && e.Code == "unsupported" && gerr == nil:
				fallback++
				variants[key+": fallback to image/jpeg ("+e.Msg+")"]++
			case gerr != nil:
				unreadable++
				t.Logf("%s: unreadable by both decoders (core: %v)", s.id, err)
			default:
				t.Errorf("%s: the core refuses a stream image/jpeg decodes: %v", s.id, err)
			}
			continue
		}
		scale := decodeScale(info.Width, info.Height, PreviewSize)
		variants[fmt.Sprintf("%s: %dx%d, %d component(s), luma %dx%d, restart interval %d, decoded at 1/%d", key,
			info.Width, info.Height, info.Components, info.HSamp, info.VSamp, info.Restart, scale)]++
		prev, w, h, err := scaledPreview(s.data, PreviewSize)
		if err != nil {
			if _, _, _, gerr := previewOfJPEG(s.data, true); gerr != nil {
				unreadable++
				t.Logf("%s: damaged for both decoders (core: %v)", s.id, err)
				continue
			}
			t.Errorf("%s: the core fails on a stream image/jpeg decodes: %v", s.id, err)
			continue
		}
		fast++
		pw, ph := fitSize(info.Width, info.Height, PreviewSize)
		if w != info.Width || h != info.Height || prev.Rect.Dx() != pw || prev.Rect.Dy() != ph {
			t.Errorf("%s: preview %v of %dx%d, want %dx%d", s.id, prev.Rect, w, h, pw, ph)
		}
		// Every scale decodes, and the scalar kernels give the same picture as the SIMD ones
		// (checked byte for byte in core/tests; here only that all four scales succeed).
		for _, sc := range []int{1, 2, 4, 8} {
			if sc == scale || info.Width*info.Height > 30_000_000 && sc == 1 {
				continue
			}
			if _, err := imaging.DecodeJPEG(s.data, sc); err != nil {
				t.Errorf("%s at 1/%d: %v", s.id, sc, err)
			}
		}
		if compared[key] || s.damaged {
			continue
		}
		compared[key] = true
		old, _, _, err := previewOfJPEG(s.data, true)
		if err != nil {
			t.Fatalf("%s: image/jpeg path: %v", s.id, err)
		}
		full, err := decodeJPEG(bytes.NewReader(s.data))
		if err != nil {
			t.Fatal(err)
		}
		ref := lanczosReference(full, pw, ph)
		pNew, pOld := psnrRGBA(prev, ref), psnrRGBA(old, ref)
		t.Logf("%-18s %-10s %dx%d: PSNR against the Lanczos reference: scaled decode %.2f dB, image/jpeg + area resize %.2f dB (%+.2f); the two paths %.2f dB apart",
			s.id, s.kind, info.Width, info.Height, pNew, pOld, pNew-pOld, psnrRGBA(prev, old))
		if pw == info.Width && ph == info.Height {
			if pNew < renditionMinPSNRSameSize {
				t.Errorf("%s: scaled decode %.2f dB against the image/jpeg decode of the same size, bound %.0f dB", s.id, pNew, renditionMinPSNRSameSize)
			}
		} else if pNew < pOld-renditionMaxLossDB || pNew < renditionMinPSNR {
			t.Errorf("%s: scaled decode %.2f dB against the reference, image/jpeg path %.2f dB: bound is %.1f dB below it and %.0f dB absolute",
				s.id, pNew, pOld, renditionMaxLossDB, renditionMinPSNR)
		}
	}
	keys := make([]string, 0, len(variants))
	for k := range variants {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	for _, k := range keys {
		t.Logf("%3d x %s", variants[k], k)
	}
	t.Logf("%d streams: %d decoded by the core, %d fall back to image/jpeg, %d unreadable by both", len(all), fast, fallback, unreadable)
	if fast == 0 {
		t.Error("the core decoded no sample")
	}
}
