package develop

import (
	"context"
	"image"
	"image/jpeg"
	"testing"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
)

func TestRenditionsFollowSavedEdit(t *testing.T) {
	e := newEnv(t, Options{Source: SyntheticSource{}})
	ctx := context.Background()
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	r := Renditions{Module: e.m, Cache: ssd}
	id := e.asset(2400, 1200, "")
	asset := func() catalog.Asset {
		a, err := e.cat.Asset(ctx, id)
		if err != nil {
			t.Fatal(err)
		}
		return a
	}
	check := func(a catalog.Asset, kind cache.Kind, want image.Point) {
		t.Helper()
		h, err := r.Render(ctx, kind, a)
		if err != nil {
			t.Fatal(err)
		}
		defer h.Release()
		f, err := h.Open()
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		img, err := jpeg.Decode(f)
		if err != nil {
			t.Fatal(err)
		}
		if got := img.Bounds().Size(); got != want {
			t.Fatalf("%s revision %d: got %v, want %v", kind, a.EditRev, got, want)
		}
		if !ssd.Contains(kind, cache.Key{SHA: a.SHA(), Rev: a.EditRev}) {
			t.Fatal("missing revision in cache")
		}
		if st := e.m.Stats(); st.Bases != 0 || st.Sources != 0 {
			t.Fatalf("library request kept its source pinned: %+v", st)
		}
	}
	before := asset()
	check(before, cache.Thumbs, image.Pt(384, 192))
	if _, _, err := e.cat.PutEdit(ctx, id, catalog.EditWrite{Params: []byte(`{"v":1,"rotate":90}`)}); err != nil {
		t.Fatal(err)
	}
	// A miss for a revision that changed between lookup and render must not cache the new pixels there.
	if h, err := r.Render(ctx, cache.Previews, before); err == nil {
		h.Release()
		t.Fatal("rendered a different edit under the old revision")
	}
	edited := asset()
	check(edited, cache.Thumbs, image.Pt(192, 384))
	check(edited, cache.Previews, image.Pt(1024, 2048))
	if _, _, err := e.cat.PutEdit(ctx, id, catalog.EditWrite{}); err != nil {
		t.Fatal(err)
	}
	check(asset(), cache.Previews, image.Pt(2048, 1024))
}
