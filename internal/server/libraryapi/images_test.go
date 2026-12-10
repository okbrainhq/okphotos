package libraryapi_test

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"net/http"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
)

// testJPEG returns a small valid JPEG whose pixels depend on seed.
func testJPEG(t *testing.T, seed int) []byte {
	t.Helper()
	img := image.NewRGBA(image.Rect(0, 0, 24, 16))
	for y := 0; y < 16; y++ {
		for x := 0; x < 24; x++ {
			img.Set(x, y, color.RGBA{uint8(seed * 40), uint8(x * 10), uint8(y * 15), 255})
		}
	}
	var b bytes.Buffer
	if err := jpeg.Encode(&b, img, nil); err != nil {
		t.Fatal(err)
	}
	return b.Bytes()
}

type imgAsset struct {
	id  int64
	sha string
}

// imageAssets inserts assets and sets their edit_rev and embedded size.
func (e *env) imageAsset(spec assetSpec, editRev int64, embedded bool) imgAsset {
	e.t.Helper()
	id := e.insertAssets(spec)[0]
	e.catalog(func(c *catalog.Catalog) error {
		return c.Update(context.Background(), func(tx *catalog.Tx) error {
			var ew any
			if embedded {
				ew = 1616
			}
			return tx.Conn().Exec(`UPDATE assets SET edit_rev = ?, embedded_width = ?, embedded_height = ?,
				edit_json = CASE WHEN ? > 0 THEN '{"v":1}' END WHERE id = ?`, editRev, ew, ew, editRev, id)
		})
	})
	var a catalog.Asset
	e.catalog(func(c *catalog.Catalog) error {
		var err error
		a, err = c.Asset(context.Background(), id)
		return err
	})
	return imgAsset{id, a.SHA()}
}

func (e *env) put(kind cache.Kind, key cache.Key, data []byte) {
	e.t.Helper()
	if _, err := e.cache.Put(kind, key, bytes.NewReader(data)); err != nil {
		e.t.Fatal(err)
	}
}

// noPins waits until no request holds a pin of the kinds (the handler releases its pin after
// the last byte, which can be just after the client has read it).
func (e *env) noPins(kinds ...cache.Kind) {
	e.t.Helper()
	deadline := time.Now().Add(2 * time.Second)
	for {
		busy := ""
		for _, k := range kinds {
			if st := e.cache.Stats(k); st.Pins != 0 {
				busy += fmt.Sprintf(" %s:%d", k, st.Pins)
			}
		}
		if busy == "" {
			return
		}
		if time.Now().After(deadline) {
			e.t.Fatalf("cache pins still held after the response:%s", busy)
		}
		time.Sleep(5 * time.Millisecond)
	}
}

func wantImage(t *testing.T, r response, body []byte, cacheControl, etag string) {
	t.Helper()
	if r.status != 200 {
		t.Fatalf("status %d: %s", r.status, r.body)
	}
	if ct := r.header.Get("Content-Type"); ct != "image/jpeg" {
		t.Fatalf("Content-Type %q", ct)
	}
	if cc := r.header.Get("Cache-Control"); cc != cacheControl {
		t.Fatalf("Cache-Control %q, want %q", cc, cacheControl)
	}
	if et := r.header.Get("ETag"); et != etag {
		t.Fatalf("ETag %q, want %q", et, etag)
	}
	if body != nil && !bytes.Equal(r.body, body) {
		t.Fatalf("body of %d bytes, want the %d cached bytes", len(r.body), len(body))
	}
	if r.header.Get("Content-Length") != fmt.Sprint(len(r.body)) || r.header.Get("Content-Security-Policy") == "" {
		t.Fatalf("headers %v", r.header)
	}
}

const immutable = "private, max-age=31536000, immutable"

func TestRenditions(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	a := e.imageAsset(assetSpec{}, 2, true)
	thumb2, prev1 := testJPEG(t, 1), testJPEG(t, 2)
	e.put(cache.Thumbs, cache.Key{SHA: a.sha, Rev: 2}, thumb2)
	e.put(cache.Previews, cache.Key{SHA: a.sha, Rev: 1}, prev1)

	// Hit: immutable, strong ETag, the bytes of the cache.
	tag := `"t-` + a.sha + `-2"`
	r := e.get("/img/thumb/" + a.sha + "/2")
	wantImage(t, r, thumb2, immutable, tag)
	if r.header.Get("X-OKPhotos-Rev") != "" || r.header.Get("X-OKPhotos-Stale") != "" {
		t.Fatalf("current rendition flagged: %v", r.header)
	}
	e.noPins(cache.Thumbs)
	// HEAD: same headers, no body.
	h := e.do("HEAD", "/img/thumb/"+a.sha+"/2", nil)
	if h.status != 200 || len(h.body) != 0 || h.header.Get("Content-Length") != fmt.Sprint(len(thumb2)) || h.header.Get("ETag") != tag {
		t.Fatalf("HEAD: %d %v", h.status, h.header)
	}
	// If-None-Match: 304 with the validators, no body.
	for _, inm := range []string{tag, "W/" + tag, `"x", ` + tag, "*"} {
		r = e.do("GET", "/img/thumb/"+a.sha+"/2", nil, "If-None-Match", inm)
		if r.status != 304 || len(r.body) != 0 || r.header.Get("ETag") != tag || r.header.Get("Cache-Control") != immutable {
			t.Fatalf("If-None-Match %s: %d %v", inm, r.status, r.header)
		}
	}
	r = e.do("GET", "/img/thumb/"+a.sha+"/2", nil, "If-None-Match", `"t-`+a.sha+`-1"`)
	wantImage(t, r, thumb2, immutable, tag)
	e.noPins(cache.Thumbs)

	// Another rev: the current rendition, not cacheable under that URL.
	for _, rev := range []string{"1", "0", "7"} {
		r = e.get("/img/thumb/" + a.sha + "/" + rev)
		wantImage(t, r, thumb2, "no-store", tag)
		if r.header.Get("X-OKPhotos-Rev") != "2" || r.header.Get("X-OKPhotos-Stale") != "" {
			t.Fatalf("rev %s: headers %v", rev, r.header)
		}
	}
	// The current preview is missing and cannot be produced (no generator): the older one,
	// flagged stale.
	r = e.get("/img/preview/" + a.sha + "/2")
	wantImage(t, r, prev1, "no-store", `"p-`+a.sha+`-1"`)
	if r.header.Get("X-OKPhotos-Stale") != "1" || r.header.Get("X-OKPhotos-Rev") != "2" {
		t.Fatalf("stale: headers %v", r.header)
	}
	e.noPins(cache.Thumbs, cache.Previews)

	// Nothing to serve.
	b := e.imageAsset(assetSpec{}, 0, false)
	m := wantErr(t, e.get("/img/thumb/"+b.sha+"/0"), 503, "unavailable", "")
	if m["root"] != "working" {
		t.Fatalf("503 without root: %v", m)
	}
	inbox := e.imageAsset(assetSpec{name: "inbox"}, 0, false)
	if m := wantErr(t, e.get("/img/preview/"+inbox.sha+"/0"), 503, "unavailable", ""); m["root"] != nil {
		t.Fatalf("inbox asset: root %v", m["root"])
	}
	video := e.imageAsset(assetSpec{kind: "video", name: "CLIP.MP4"}, 0, false)
	wantErr(t, e.get("/img/thumb/"+video.sha+"/0"), 404, "no_preview", "")
	wantErr(t, e.get("/img/preview/"+video.sha+"/0"), 404, "no_preview", "")

	// Bad requests.
	for _, c := range []struct{ path, code, param string }{
		{"/img/thumb/" + strings.ToUpper(a.sha) + "/2", "bad_request", "sha"},
		{"/img/thumb/" + a.sha[:63] + "/2", "bad_request", "sha"},
		{"/img/thumb/" + a.sha[:63] + "g/2", "bad_request", "sha"},
		{"/img/thumb/" + a.sha + "/-1", "bad_request", "rev"},
		{"/img/thumb/" + a.sha + "/x", "bad_request", "rev"},
		{"/img/preview/" + a.sha + "/+1", "bad_request", "rev"},
		{"/img/thumb/" + a.sha + "/2?v=3", "bad_request", "v"},
	} {
		wantErr(t, e.get(c.path), 400, c.code, c.param)
	}
	wantErr(t, e.get("/img/thumb/"+strings.Repeat("0", 64)+"/0"), 404, "asset_not_found", "")
	wantErr(t, e.get("/img/thumb/"+a.sha), 404, "not_found", "")
	wantErr(t, e.do("POST", "/img/thumb/"+a.sha+"/2", map[string]any{}), 405, "method_not_allowed", "")
	e.noPins(cache.Thumbs, cache.Previews, cache.Embedded)
}

func TestEmbedded(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	a := e.imageAsset(assetSpec{}, 3, true)
	data := testJPEG(t, 3)
	e.put(cache.Embedded, cache.Key{SHA: a.sha}, data)
	tag := `"e-` + a.sha + `"`
	wantImage(t, e.get("/img/embedded/"+a.sha), data, immutable, tag)
	if r := e.do("GET", "/img/embedded/"+a.sha, nil, "If-None-Match", tag); r.status != 304 || len(r.body) != 0 {
		t.Fatalf("304: %d", r.status)
	}
	e.noPins(cache.Embedded)
	none := e.imageAsset(assetSpec{}, 0, false)
	wantErr(t, e.get("/img/embedded/"+none.sha), 404, "no_preview", "")
	evicted := e.imageAsset(assetSpec{}, 0, true)
	wantErr(t, e.get("/img/embedded/"+evicted.sha), 503, "unavailable", "")
	wantErr(t, e.get("/img/embedded/"+strings.Repeat("f", 64)), 404, "asset_not_found", "")
	wantErr(t, e.get("/img/embedded/xyz"), 400, "bad_request", "sha")
	e.noPins(cache.Embedded)
}

// fakeRenditions writes a JPEG into the cache on demand, like the generator of WP-B5 will.
type fakeRenditions struct {
	t     *testing.T
	c     *cache.Cache
	calls atomic.Int32
	err   error
}

func (f *fakeRenditions) write(kind cache.Kind, key cache.Key) (*cache.Handle, error) {
	f.calls.Add(1)
	if f.err != nil {
		return nil, f.err
	}
	w, err := f.c.Create(kind, key)
	if err != nil {
		return nil, err
	}
	if _, err := w.Write(testJPEG(f.t, int(key.Rev)+5)); err != nil {
		w.Abort()
		return nil, err
	}
	return w.CommitPinned()
}

func (f *fakeRenditions) Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	return f.write(kind, cache.Key{SHA: a.SHA(), Rev: a.EditRev})
}

func (f *fakeRenditions) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	return f.write(cache.Embedded, cache.Key{SHA: a.SHA()})
}

func TestRenditionGenerator(t *testing.T) {
	gen := &fakeRenditions{t: t}
	e := newEnv(t, envOpt{blank: true, renderer: gen})
	gen.c = e.cache
	a := e.imageAsset(assetSpec{}, 1, true)
	// A miss is generated on demand; the request waits and gets the immutable answer.
	r := e.get("/img/preview/" + a.sha + "/1")
	wantImage(t, r, testJPEG(t, 6), immutable, `"p-`+a.sha+`-1"`)
	e.get("/img/preview/" + a.sha + "/1")
	if n := gen.calls.Load(); n != 1 {
		t.Fatalf("generator called %d times, want 1 (then a cache hit)", n)
	}
	wantImage(t, e.get("/img/embedded/"+a.sha), testJPEG(t, 5), immutable, `"e-`+a.sha+`"`)
	// rev mismatch: generated current one, no-store.
	r = e.get("/img/thumb/" + a.sha + "/0")
	wantImage(t, r, testJPEG(t, 6), "no-store", `"t-`+a.sha+`-1"`)
	e.noPins(cache.Thumbs, cache.Previews, cache.Embedded)

	// Generator errors.
	b := e.imageAsset(assetSpec{}, 2, true)
	gen.err = libraryapi.ErrNoPreview
	wantErr(t, e.get("/img/thumb/"+b.sha+"/2"), 404, "no_preview", "")
	gen.err = server.NewError(http.StatusServiceUnavailable, "unavailable", "root offline").With("root", "picked")
	if m := wantErr(t, e.get("/img/thumb/"+b.sha+"/2"), 503, "unavailable", ""); m["root"] != "picked" {
		t.Fatalf("root %v", m["root"])
	}
	// A failing render with an older rendition in the cache: the older one, stale.
	gen.err = errors.New("decode failed")
	old := testJPEG(t, 9)
	e.put(cache.Thumbs, cache.Key{SHA: b.sha, Rev: 1}, old)
	r = e.get("/img/thumb/" + b.sha + "/2")
	wantImage(t, r, old, "no-store", `"t-`+b.sha+`-1"`)
	if r.header.Get("X-OKPhotos-Stale") != "1" {
		t.Fatalf("stale header missing: %v", r.header)
	}
	gen.err = errors.New("decode failed")
	wantErr(t, e.get("/img/embedded/"+b.sha), 503, "unavailable", "")
	e.noPins(cache.Thumbs, cache.Previews, cache.Embedded)
}
