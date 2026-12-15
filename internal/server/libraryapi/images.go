package libraryapi

import (
	"context"
	"encoding/hex"
	"errors"
	"io"
	"net/http"
	"strconv"
	"strings"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/server"
)

// Renditions produces renditions that are missing from the cache (docs/API.md 5: "generated on
// demand … the request waits for it"). It is the hook for the code that decodes originals: the
// embedded-JPEG path of WP-B5 and the rendered previews of WP-C3/A4. Both methods return a
// pinned handle to the new cache entry (the API releases it when the response is written).
//
// Errors: ErrNoPreview when the asset has no such rendition (404 no_preview); an
// *server.HTTPError is sent as it is (for example 503 unavailable with "root" when the original
// is neither on the SSD nor on an online root); anything else is 503 unavailable. A failed
// thumbnail or preview falls back to an older rendition when the cache has one.
type Renditions interface {
	// Render writes the thumbnail (cache.Thumbs) or preview (cache.Previews) of a at its
	// current edit_rev.
	Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error)
	// Embedded writes the camera-embedded JPEG of a (cache.Embedded).
	Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error)
}

// ErrNoPreview: the asset kind has no rendition (video, HEIC, a file without an embedded JPEG).
var ErrNoPreview = errors.New("libraryapi: no preview for this asset")

// Cache-Control of the renditions (docs/API.md 5).
const (
	cacheImmutable = "private, max-age=31536000, immutable"
	cacheNoStore   = "no-store"
)

// maxStaleProbe bounds the search for an older rendition below the current edit_rev.
const maxStaleProbe = 1000

func shaParam(p server.Params) (string, [32]byte, *server.HTTPError) {
	var sum [32]byte
	s := p["sha"]
	if len(s) != 64 || strings.ToLower(s) != s {
		return "", sum, server.BadRequest("sha", "sha must be 64 lowercase hex characters")
	}
	if _, err := hex.Decode(sum[:], []byte(s)); err != nil {
		return "", sum, server.BadRequest("sha", "sha must be 64 lowercase hex characters")
	}
	return s, sum, nil
}

func revParam(p server.Params) (int64, *server.HTTPError) {
	s := p["rev"]
	v, err := strconv.ParseInt(s, 10, 64)
	if err != nil || v < 0 || s == "" || s[0] < '0' || s[0] > '9' {
		return 0, server.BadRequest("rev", "rev must be a non-negative integer")
	}
	return v, nil
}

// assetBySHA looks the asset up (404 asset_not_found for an unknown sha).
func (a *API) assetBySHA(w http.ResponseWriter, r *http.Request, sum [32]byte) (catalog.Asset, bool) {
	var asset catalog.Asset
	ok := a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		asset, err = c.AssetBySHA(r.Context(), sum)
		var nf *catalog.NotFoundError
		if errors.As(err, &nf) {
			return server.NewError(http.StatusNotFound, "asset_not_found", "no asset has this sha")
		}
		return err
	})
	return asset, ok
}

func etag(kind cache.Kind, sha string, rev int64) string {
	switch kind {
	case cache.Thumbs:
		return `"t-` + sha + "-" + strconv.FormatInt(rev, 10) + `"`
	case cache.Previews:
		return `"p-` + sha + "-" + strconv.FormatInt(rev, 10) + `"`
	}
	return `"e-` + sha + `"`
}

// notModified reports whether If-None-Match lists tag (or is "*"). Weak tags compare by their
// opaque part, as RFC 9110 13.1.2 prescribes for If-None-Match.
func notModified(r *http.Request, tag string) bool {
	for _, h := range r.Header.Values("If-None-Match") {
		for _, t := range strings.Split(h, ",") {
			t = strings.TrimSpace(t)
			t = strings.TrimPrefix(t, "W/")
			if t == "*" || t == tag {
				return true
			}
		}
	}
	return false
}

// serveEntry writes a pinned cache entry and releases the pin before returning, whatever
// happens. extra headers are set as given.
func (a *API) serveEntry(w http.ResponseWriter, r *http.Request, h *cache.Handle, tag, cacheControl string, extra map[string]string) {
	defer h.Release()
	f, err := h.Open()
	if err != nil {
		a.log.Printf("%s %s: open cache entry: %v", r.Method, r.URL.Path, err)
		server.WriteError(w, server.NewError(http.StatusServiceUnavailable, "unavailable", "the rendition could not be read from the cache"))
		return
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		a.log.Printf("%s %s: stat cache entry: %v", r.Method, r.URL.Path, err)
		server.WriteError(w, server.NewError(http.StatusServiceUnavailable, "unavailable", "the rendition could not be read from the cache"))
		return
	}
	hd := w.Header()
	hd.Set("Cache-Control", cacheControl)
	hd.Set("ETag", tag)
	for k, v := range extra {
		hd.Set(k, v)
	}
	if notModified(r, tag) {
		w.WriteHeader(http.StatusNotModified)
		return
	}
	hd.Set("Content-Type", "image/jpeg")
	hd.Set("Content-Length", strconv.FormatInt(st.Size(), 10))
	w.WriteHeader(http.StatusOK)
	if r.Method == http.MethodHead {
		return
	}
	_, _ = io.Copy(w, f)
}

// cached returns a pinned handle when the cache has the entry.
func (a *API) cached(kind cache.Kind, key cache.Key) *cache.Handle {
	if a.cache == nil {
		return nil
	}
	h, err := a.cache.Get(kind, key)
	if err != nil {
		return nil
	}
	return h
}

// unavailable is the answer when nothing can be served for an asset that should have a
// rendition (docs/API.md 5: 503 unavailable with the root that would provide it).
func unavailable(asset *catalog.Asset, what string) *server.HTTPError {
	var root any
	if asset.Tier != "" {
		root = asset.Tier
	}
	return server.NewError(http.StatusServiceUnavailable, "unavailable",
		"the "+what+" is not in the cache and cannot be produced now").With("root", root)
}

// hasNoPreview reports whether the asset kind has no thumbnail or preview at all: videos and
// "other" files that are not TIFF scans (HEIC, …). TIFF scans get previews (WP-A8b).
func hasNoPreview(asset *catalog.Asset) bool {
	return asset.Kind == "video" || (asset.Kind == "other" && asset.DevelopReason != "tiff")
}

// renditionError maps a Renditions error.
func (a *API) renditionError(r *http.Request, asset *catalog.Asset, what string, err error) *server.HTTPError {
	var he *server.HTTPError
	switch {
	case errors.Is(err, ErrNoPreview):
		return server.NewError(http.StatusNotFound, "no_preview", "this asset has no "+what)
	case errors.As(err, &he):
		return he
	}
	if r.Context().Err() == nil {
		a.log.Printf("%s %s: %v", r.Method, r.URL.Path, err)
	}
	return unavailable(asset, what)
}

// GET /img/thumb/{sha}/{rev} and GET /img/preview/{sha}/{rev} (docs/API.md 5).
func (a *API) getRendition(kind cache.Kind) server.HandlerFunc {
	what := "thumbnail"
	if kind == cache.Previews {
		what = "preview"
	}
	return func(w http.ResponseWriter, r *http.Request, p server.Params) {
		if herr := server.CheckQuery(r); herr != nil {
			server.WriteError(w, herr)
			return
		}
		sha, sum, herr := shaParam(p)
		if herr != nil {
			server.WriteError(w, herr)
			return
		}
		rev, herr := revParam(p)
		if herr != nil {
			server.WriteError(w, herr)
			return
		}
		asset, ok := a.assetBySHA(w, r, sum)
		if !ok {
			return
		}
		cur := asset.EditRev
		extra := map[string]string{}
		cacheControl := cacheImmutable
		if rev != cur {
			// The client is behind or ahead: the current rendition, not cacheable under this URL.
			cacheControl = cacheNoStore
			extra["X-OKPhotos-Rev"] = strconv.FormatInt(cur, 10)
		}
		curTag := etag(kind, sha, cur)
		if rev == cur && notModified(r, curTag) {
			// Content-addressed: the URL's bytes never change, no need to touch the cache.
			hd := w.Header()
			hd.Set("Cache-Control", cacheImmutable)
			hd.Set("ETag", curTag)
			w.WriteHeader(http.StatusNotModified)
			return
		}
		h := a.cached(kind, cache.Key{SHA: sha, Rev: cur})
		var genErr error
		if h == nil && !hasNoPreview(&asset) {
			if gen := a.getRenditions(); gen != nil {
				h, genErr = gen.Render(r.Context(), kind, asset)
				if genErr != nil {
					h = nil
				}
			}
		}
		if h != nil {
			a.serveEntry(w, r, h, curTag, cacheControl, extra)
			return
		}
		// The current rendition cannot be produced now: an older one, flagged stale.
		if a.cache != nil {
			for older := cur - 1; older >= 0 && older >= cur-maxStaleProbe; older-- {
				key := cache.Key{SHA: sha, Rev: older}
				if !a.cache.Contains(kind, key) {
					continue
				}
				if h := a.cached(kind, key); h != nil {
					extra["X-OKPhotos-Stale"] = "1"
					extra["X-OKPhotos-Rev"] = strconv.FormatInt(cur, 10)
					a.serveEntry(w, r, h, etag(kind, sha, older), cacheNoStore, extra)
					return
				}
			}
		}
		switch {
		case genErr != nil:
			server.WriteError(w, a.renditionError(r, &asset, what, genErr))
		case hasNoPreview(&asset):
			server.WriteError(w, server.NewError(http.StatusNotFound, "no_preview", "this asset has no "+what))
		default:
			server.WriteError(w, unavailable(&asset, what))
		}
	}
}

// GET /img/embedded/{sha} (docs/API.md 5): the camera's bytes, immutable.
func (a *API) getEmbedded(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	_, sum, herr := shaParam(p)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	asset, ok := a.assetBySHA(w, r, sum)
	if !ok {
		return
	}
	if asset.EmbeddedWidth == 0 {
		server.WriteError(w, server.NewError(http.StatusNotFound, "no_preview", "this file has no embedded JPEG"))
		return
	}
	fileSHA := asset.FileSHA()
	tag := etag(cache.Embedded, fileSHA, 0)
	if notModified(r, tag) {
		hd := w.Header()
		hd.Set("Cache-Control", cacheImmutable)
		hd.Set("ETag", tag)
		w.WriteHeader(http.StatusNotModified)
		return
	}
	h := a.cached(cache.Embedded, cache.Key{SHA: fileSHA})
	if h == nil {
		gen := a.getRenditions()
		if gen == nil {
			server.WriteError(w, unavailable(&asset, "embedded JPEG"))
			return
		}
		var err error
		if h, err = gen.Embedded(r.Context(), asset); err != nil {
			server.WriteError(w, a.renditionError(r, &asset, "embedded JPEG", err))
			return
		}
	}
	a.serveEntry(w, r, h, tag, cacheImmutable, nil)
}
