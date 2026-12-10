package ingest

import (
	"context"
	"os"
	"path/filepath"
	"sort"
	"testing"
	"time"

	"okphotos/internal/samples"
)

// TestSamplesRenderTiming measures, on one core's worth of work per photo, what a rendered
// preview costs at import against the embedded-JPEG path (PLAN 7.7: thumbnail + 2048 px preview
// ≤ 250 ms per photo): the okphotoctl render child (decode, base at the chosen scale, develop with
// default parameters, orientation) plus the encoders, for the RX100 VII (rendered at import)
// and, for comparison, one file of each other body. It also checks that a file with an EXIF
// orientation of 5-8 renders upright (portrait).
func TestSamplesRenderTiming(t *testing.T) {
	set := samples.Open(t)
	c := ctl{path: ctlPath(t), timeout: time.Minute}
	render := CtlRender(c.path, time.Minute, t.TempDir())
	tmp := t.TempDir()
	ctx := context.Background()
	med := func(ds []time.Duration) time.Duration {
		sort.Slice(ds, func(i, j int) bool { return ds[i] < ds[j] })
		return ds[len(ds)/2].Round(time.Millisecond)
	}
	for _, body := range []string{"rx100m7", "q2", "a7c2", "a7m4"} {
		ss := set.Select(samples.Body(body), samples.Kind("raw"), samples.Intact())
		if len(ss) == 0 {
			continue
		}
		if body != "rx100m7" {
			ss = ss[:1]
		}
		var tRender, tEnc, tEmbedded []time.Duration
		for i, s := range ss {
			out := filepath.Join(tmp, "e.jpg")
			t0 := time.Now()
			fd, err := c.decodeFirst(ctx, s.Path, out)
			if err != nil || fd.meta == nil || fd.preview == "" {
				t.Fatalf("%s: %v %+v", s.ID, err, fd.problem)
			}
			if _, err := renditionsOfFile(fd.preview, fd.meta.Orientation, EncodeC); err != nil {
				t.Fatal(err)
			}
			t1 := time.Now()
			os.Remove(out)
			img, err := render(ctx, s.Path, fd.meta, PreviewSize)
			if err != nil {
				t.Fatalf("%s: %v", s.ID, err)
			}
			t2 := time.Now()
			if _, err := renditionsOfRGBA(img, EncodeC); err != nil {
				t.Fatal(err)
			}
			t3 := time.Now()
			if i > 0 || len(ss) == 1 { // the first of a series warms the page cache
				tEmbedded, tRender, tEnc = append(tEmbedded, t1.Sub(t0)), append(tRender, t2.Sub(t1)), append(tEnc, t3.Sub(t2))
			}
			w, h := fd.meta.Width, fd.meta.Height
			if fd.meta.Orientation >= 5 {
				w, h = h, w
			}
			if (img.Rect.Dx() >= img.Rect.Dy()) != (w >= h) || max(img.Rect.Dx(), img.Rect.Dy()) != PreviewSize {
				t.Errorf("%s: rendered %v for a %dx%d file with orientation %d", s.ID, img.Rect, fd.meta.Width,
					fd.meta.Height, fd.meta.Orientation)
			}
		}
		t.Logf("%-8s %2d files: embedded path (meta + preview children, decode, resize, encode) %s; rendered: render child %s + encode %s",
			body, len(ss), med(tEmbedded), med(tRender), med(tEnc))
	}
	// Orientation: every sample with an EXIF orientation of 5-8 renders portrait.
	for _, s := range set.Select(samples.Kind("raw"), samples.Intact()) {
		m, err := c.meta(ctx, s.Path)
		if err != nil || m.Orientation < 5 || !m.Developable {
			continue
		}
		img, err := render(ctx, s.Path, m, PreviewSize)
		if err != nil {
			t.Fatalf("%s: %v", s.ID, err)
		}
		if img.Rect.Dy() <= img.Rect.Dx() || img.Rect.Dy() != PreviewSize {
			t.Errorf("%s (orientation %d): rendered %v, want portrait %d high", s.ID, m.Orientation, img.Rect, PreviewSize)
		} else {
			t.Logf("%s: orientation %d renders upright, %v", s.ID, m.Orientation, img.Rect.Size())
		}
	}
}
