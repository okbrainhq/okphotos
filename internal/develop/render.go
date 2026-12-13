package develop

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server"
	"okphotos/internal/sqlite"
)

// MaxOutDim is the API's limit on view.out_w and view.out_h (API.md 6.3).
const MaxOutDim = 8192

// RenderTiming describes one answered render request (Options.OnRender).
type RenderTiming struct {
	Seq    int64
	Scale  int
	Format string
	Width  int
	Height int
	Bytes  int
	Wait   time.Duration // waiting for the base and a worker slot
	Render time.Duration // okp_render
	Encode time.Duration // okp_jpeg_encode (jpeg only)
	Total  time.Duration // from the request's arrival to the frame being ready to send
}

// ---- open and close -----------------------------------------------------------------------

type sizeJSON struct {
	Width  int `json:"width"`
	Height int `json:"height"`
}

type baseJSON struct {
	Scale  int    `json:"scale"`
	Width  int    `json:"width"`
	Height int    `json:"height"`
	State  string `json:"state"`
}

type lensJSON struct {
	Distortion bool `json:"distortion"`
	Vignette   bool `json:"vignette"`
	CA         bool `json:"ca"`
}

type capsJSON struct {
	Develop  bool      `json:"develop"`
	Reason   *string   `json:"reason"`
	Lens     *lensJSON `json:"lens"`
	WBAsShot *wbPair   `json:"wb_as_shot"`
	FullRes  bool      `json:"full_res"`
}

type openJSON struct {
	Session      *string         `json:"session"`
	ID           int64           `json:"id"`
	SHA          string          `json:"sha"`
	EditRev      int64           `json:"edit_rev"`
	Params       json.RawMessage `json:"params"`
	Defaults     json.RawMessage `json:"defaults"`
	Size         *sizeJSON       `json:"size"`
	Full         *sizeJSON       `json:"full"`
	Base         *baseJSON       `json:"base"`
	Capabilities capsJSON        `json:"capabilities"`
}

func rawOrNull(b []byte) json.RawMessage {
	if len(b) == 0 {
		return json.RawMessage("null")
	}
	return json.RawMessage(b)
}

// useCatalog runs fn with the catalog (Options.Catalog). fn must not keep it.
func (m *Module) useCatalog(fn func(cat *catalog.Catalog) error) error {
	called := false
	err := m.opts.Catalog(func(cat *catalog.Catalog) error {
		called = true
		if cat == nil {
			return server.ErrNoLibrary
		}
		return fn(cat)
	})
	if err == nil && !called {
		err = server.ErrNoLibrary
	}
	return err
}

// catalogView runs fn in a read transaction of the catalog.
func (m *Module) catalogView(ctx context.Context, fn func(conn *sqlite.Conn) error) error {
	return m.useCatalog(func(cat *catalog.Catalog) error { return cat.View(ctx, fn) })
}

// catalogUpdate runs fn in a write transaction of the catalog.
func (m *Module) catalogUpdate(ctx context.Context, fn func(tx *catalog.Tx) error) error {
	return m.useCatalog(func(cat *catalog.Catalog) error { return cat.Update(ctx, fn) })
}

// editsChanged tells Options.EditsChanged that edits were written.
func (m *Module) editsChanged() {
	if m.opts.EditsChanged != nil {
		m.opts.EditsChanged()
	}
}

// openInputs returns a fresh snapshot for every open or hint. Never hold the
// catalog across a fetch or decode, and never cache edit state in a hint.
func (m *Module) openInputs(ctx context.Context, id int64) (catalog.Asset, catalog.Edit, error) {
	var a catalog.Asset
	var edit catalog.Edit
	err := m.useCatalog(func(cat *catalog.Catalog) error {
		var err error
		if a, err = cat.Asset(ctx, id); err != nil {
			return err
		}
		// edited is generated from edit_json IS NOT NULL. Avoid a second
		// read transaction on clean photos, preserving the rev after Reset.
		if !a.Edited {
			edit.EditRev = a.EditRev
			return nil
		}
		edit, err = cat.GetEdit(ctx, id)
		return err
	})
	return a, edit, err
}

// POST /api/develop/open {"id": N}
func (m *Module) handleOpen(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		ID *int64 `json:"id"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.ID == nil {
		server.WriteError(w, server.BadRequest("id", "id is required"))
		return
	}
	ctx := r.Context()
	a, edit, err := m.openInputs(ctx, *req.ID)
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	out := openJSON{ID: a.ID, SHA: a.SHA(), EditRev: edit.EditRev, Params: rawOrNull(edit.Params),
		Defaults: rawOrNull(nil)}
	if a.DevelopReason != "" {
		reason := a.DevelopReason
		out.Capabilities = capsJSON{Reason: &reason}
		server.WriteJSON(w, http.StatusOK, out)
		return
	}
	s, err := m.openSession(a, edit.Params)
	if err != nil {
		server.WriteError(w, errUnavailable("the daemon is shutting down"))
		return
	}
	t := time.NewTimer(m.opts.OpenWait)
	defer t.Stop()
	select {
	case <-s.opened:
	case <-t.C:
	case <-ctx.Done():
	}
	state, serr, src, prev := s.snapshot()
	var ro *RootOfflineError
	if state == stateFailed && errors.As(serr, &ro) {
		m.closeSession(s)
		server.WriteError(w, baseFailure(serr))
		return
	}
	if state == stateFailed && src != nil && !src.isDone() {
		src = nil
	}
	id := s.id
	out.Session = &id
	out.Capabilities.Develop = true
	out.Capabilities.FullRes = imaging.HasCapability(imaging.CapBase)

	var info imaging.ImageInfo
	var defaults []byte
	if src != nil && src.isDone() && src.err == nil {
		info, defaults = src.info, src.defaults
		d, v, c := info.LensData()
		out.Capabilities.Lens = &lensJSON{d, v, c}
		out.Capabilities.WBAsShot = src.wbAsShot
		out.Capabilities.FullRes = out.Capabilities.FullRes || info.Synthetic()
		if src.proxy != nil {
			// Opened from a proxy (WP-E3): 1:1 needs the original, and it may not be at hand.
			s.mu.Lock()
			out.Capabilities.FullRes = s.fullRes
			s.mu.Unlock()
		}
	} else {
		// Still fetching (or the original failed to open): what the catalog knows.
		info = imaging.ImageInfo{Width: a.Width, Height: a.Height, Orientation: max(a.Orientation, 1)}
		// No file is opened for this answer (the session is doing that): the hook when
		// there is one, else the generic defaults until the original is open.
		defaults = imaging.DefaultParams()
		if m.opts.ImageDefaults != nil {
			if d, err := m.opts.ImageDefaults(ctx, a.ID); err == nil {
				defaults = d
			}
		}
		out.Capabilities.Lens = &lensJSON{}
	}
	out.Defaults = rawOrNull(defaults)
	p, err := imaging.ParseParams(edit.Params)
	if edit.Params == nil || err != nil {
		if p, err = imaging.ParseParams(defaults); err != nil {
			p = imaging.DefaultParamsValue()
		}
	}
	if info.Width > 0 && info.Height > 0 {
		sw, sh := imaging.DevelopedSize(info.Width, info.Height, info.Orientation, p.Geometry(), false)
		fw, fh := imaging.DevelopedSize(info.Width, info.Height, info.Orientation, p.Geometry(), true)
		out.Size, out.Full = &sizeJSON{sw, sh}, &sizeJSON{fw, fh}
		scale := previewScale(info, m.opts.PreviewEdge)
		if prev != nil {
			scale = prev.key.scale
		}
		bw, bh := info.BaseSize(scale)
		if info.Orientation >= 5 {
			bw, bh = bh, bw
		}
		out.Base = &baseJSON{Scale: scale, Width: bw, Height: bh, State: state}
	}
	server.WriteJSON(w, http.StatusOK, out)
}

// POST /api/develop/close {"session": ID}
func (m *Module) handleClose(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Session *string `json:"session"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Session == nil {
		server.WriteError(w, server.BadRequest("session", "session is required"))
		return
	}
	if s := m.session(*req.Session); s != nil {
		m.closeSession(s)
	}
	server.WriteJSON(w, http.StatusOK, map[string]bool{"closed": true})
}

// decode reads a JSON body with no query parameters allowed.
func decode(r *http.Request, v any) *server.HTTPError {
	if herr := server.CheckQuery(r); herr != nil {
		return herr
	}
	return server.DecodeJSONBody(r, v, false)
}

// ---- base selection -----------------------------------------------------------------------

// acquire waits for the session's preview base and returns referenced source and preview
// entries (release with release).
func (m *Module) acquire(ctx context.Context, s *session) (*sourceEntry, *baseEntry, *server.HTTPError) {
	t := time.NewTimer(m.opts.ReadyTimeout)
	defer t.Stop()
	select {
	case <-s.ready:
	case <-t.C:
		return nil, nil, errNotReady()
	case <-ctx.Done():
		return nil, nil, requestEnded(ctx)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	switch {
	case s.closed:
		return nil, nil, errSessionGoneHTTP()
	case s.state == stateFailed:
		return nil, nil, baseFailure(s.err)
	}
	m.sources.retain(s.src)
	m.bases.retain(s.preview)
	return s.src, s.preview, nil
}

func (m *Module) release(src *sourceEntry, bases ...*baseEntry) {
	for _, b := range bases {
		if b != nil {
			m.bases.release(b)
		}
	}
	if src != nil {
		m.sources.release(src)
	}
}

// pickBase returns a referenced base for rendering view v with p: the coarsest scale, from the
// preview's down to 1, whose developed pixel density covers the output size
// (docs/PIPELINE.md 7), built with p's lens flags. A finer base that does not fit in the cache
// falls back to a coarser one.
func (m *Module) pickBase(ctx context.Context, s *session, src *sourceEntry, prev *baseEntry, p *imaging.Params, v imaging.View) (*baseEntry, error) {
	lens := p.LensFlags()
	pscale := prev.key.scale
	info := src.info
	dw, dh := imaging.DevelopedSize(info.Width, info.Height, info.Orientation, p.Geometry(), v.NoCrop)
	want := pscale
	for sc := pscale; sc >= 1; sc /= 2 {
		want = sc
		if v.W*float64(dw)/float64(sc) >= float64(v.OutW) && v.H*float64(dh)/float64(sc) >= float64(v.OutH) {
			break
		}
	}
	return m.sessionBase(ctx, s, src, prev, want, lens)
}

// sessionBase returns a referenced base of the session at scale (or coarser) with lens. A
// session opened from a proxy (WP-E3) uses the proxy's base when it covers the request, else
// its original; when the original's root is offline, a request for a finer base than the
// proxy's (but not scale 1) gets the proxy's, and the rest answer root_offline.
func (m *Module) sessionBase(ctx context.Context, s *session, src *sourceEntry, prev *baseEntry, scale int, lens uint32) (*baseEntry, error) {
	if src.proxy == nil {
		return m.baseAt(ctx, src, prev, scale, lens)
	}
	lensOK := proxyLensOK(src, lens)
	if lensOK && scale >= prev.key.scale {
		m.bases.retain(prev)
		return prev, nil
	}
	full, err := s.original(ctx)
	if err != nil {
		var ro *RootOfflineError
		if errors.As(err, &ro) && lensOK && scale > 1 {
			m.bases.retain(prev)
			return prev, nil
		}
		return nil, err
	}
	defer m.sources.release(full)
	return m.baseAt(ctx, full, prev, scale, lens)
}

// baseAt returns a referenced base at scale (or coarser, when the cache is full) with lens.
func (m *Module) baseAt(ctx context.Context, src *sourceEntry, prev *baseEntry, scale int, lens uint32) (*baseEntry, error) {
	var err error
	for sc := scale; sc <= 8; sc *= 2 {
		if sc == prev.key.scale && lens == prev.key.lens {
			m.bases.retain(prev)
			return prev, nil
		}
		var e *baseEntry
		if e, err = m.bases.get(ctx, src, sc, lens); err == nil {
			return e, nil
		}
		if !errors.Is(err, errCacheFull) {
			return nil, err
		}
	}
	return nil, err
}

// ---- render -------------------------------------------------------------------------------

type viewJSON struct {
	X     *float64 `json:"x"`
	Y     *float64 `json:"y"`
	W     *float64 `json:"w"`
	H     *float64 `json:"h"`
	OutW  *int     `json:"out_w"`
	OutH  *int     `json:"out_h"`
	Flags []string `json:"flags"`
}

// parseView validates the view object of a render request (API.md 6.3).
func parseView(raw json.RawMessage) (imaging.View, *server.HTTPError) {
	var v imaging.View
	if len(raw) == 0 || string(raw) == "null" {
		return v, server.BadRequest("view", "view is required")
	}
	var vj viewJSON
	if herr := strictJSON(raw, &vj, "view."); herr != nil {
		return v, herr
	}
	num := func(name string, p *float64, def float64, required bool) (float64, *server.HTTPError) {
		if p == nil {
			if required {
				return 0, server.BadRequest("view."+name, "view."+name+" is required")
			}
			return def, nil
		}
		if math.IsNaN(*p) || math.IsInf(*p, 0) {
			return 0, server.BadRequest("view."+name, "view."+name+" must be a number")
		}
		return *p, nil
	}
	var herr *server.HTTPError
	if v.X, herr = num("x", vj.X, 0, false); herr != nil {
		return v, herr
	}
	if v.Y, herr = num("y", vj.Y, 0, false); herr != nil {
		return v, herr
	}
	if v.W, herr = num("w", vj.W, 0, true); herr != nil {
		return v, herr
	}
	if v.H, herr = num("h", vj.H, 0, true); herr != nil {
		return v, herr
	}
	const tol = 1e-6
	switch {
	case v.X < 0 || v.X >= 1:
		return v, server.BadRequest("view.x", "view.x must be from 0 to below 1")
	case v.Y < 0 || v.Y >= 1:
		return v, server.BadRequest("view.y", "view.y must be from 0 to below 1")
	case !(v.W > 0) || v.X+v.W > 1+tol:
		return v, server.BadRequest("view.w", "view.w must be above 0 with x + w at most 1")
	case !(v.H > 0) || v.Y+v.H > 1+tol:
		return v, server.BadRequest("view.h", "view.h must be above 0 with y + h at most 1")
	}
	v.W, v.H = min(v.W, 1-v.X), min(v.H, 1-v.Y)
	for _, d := range []struct {
		name string
		p    *int
		dst  *int
	}{{"out_w", vj.OutW, &v.OutW}, {"out_h", vj.OutH, &v.OutH}} {
		if d.p == nil {
			return v, server.BadRequest("view."+d.name, "view."+d.name+" is required")
		}
		if *d.p < 1 || *d.p > MaxOutDim {
			return v, server.BadRequest("view."+d.name, fmt.Sprintf("view.%s must be from 1 to %d", d.name, MaxOutDim))
		}
		*d.dst = *d.p
	}
	noCrop, herr := parseFlags(vj.Flags, "view.flags")
	v.NoCrop = noCrop
	return v, herr
}

func parseFlags(flags []string, param string) (noCrop bool, herr *server.HTTPError) {
	for _, f := range flags {
		if f != "no_crop" {
			return false, server.BadRequest(param, param+` may only hold "no_crop"`)
		}
		noCrop = true
	}
	return noCrop, nil
}

// strictJSON decodes a nested object, rejecting unknown fields and naming them with prefix.
func strictJSON(raw json.RawMessage, v any, prefix string) *server.HTTPError {
	dec := json.NewDecoder(bytes.NewReader(raw))
	dec.DisallowUnknownFields()
	if err := dec.Decode(v); err != nil {
		const marker = `json: unknown field "`
		if msg := err.Error(); strings.HasPrefix(msg, marker) {
			name := prefix + strings.TrimSuffix(strings.TrimPrefix(msg, marker), `"`)
			return server.BadRequest(name, "unknown field "+name)
		}
		var te *json.UnmarshalTypeError
		if errors.As(err, &te) {
			name := strings.TrimSuffix(prefix, ".")
			if te.Field != "" {
				name = prefix + te.Field
			}
			return server.BadRequest(name, name+" has the wrong type")
		}
		return server.BadRequest(strings.TrimSuffix(prefix, "."), strings.TrimSuffix(prefix, ".")+" must be an object")
	}
	return nil
}

func isNull(raw json.RawMessage) bool {
	t := bytes.TrimSpace(raw)
	return len(t) == 0 || string(t) == "null"
}

// paramsBody parses a params member that is not null; nil means "use the stored edit".
func paramsBody(raw json.RawMessage) (*imaging.Params, *server.HTTPError) {
	if isNull(raw) {
		return nil, nil
	}
	if bytes.TrimSpace(raw)[0] != '{' {
		return nil, server.BadRequest("params", "params must be an object or null")
	}
	p, err := imaging.ParseParams(raw)
	if err != nil {
		return nil, paramsError(err)
	}
	return p, nil
}

// storedParams returns the asset's stored edit, or its image defaults when it has none.
func (m *Module) storedParams(ctx context.Context, s *session, src *sourceEntry) (*imaging.Params, *server.HTTPError) {
	var edit catalog.Edit
	err := m.useCatalog(func(cat *catalog.Catalog) error {
		var err error
		edit, err = cat.GetEdit(ctx, s.asset.ID)
		return err
	})
	if err != nil {
		return nil, catalogError(err)
	}
	doc := []byte(edit.Params)
	if doc == nil {
		doc = src.defaults
	}
	p, err := imaging.ParseParams(doc)
	if err != nil {
		return nil, paramsError(err)
	}
	return p, nil
}

var framePool sync.Pool // *[]byte

func getFrame(n int) *[]byte {
	if b, ok := framePool.Get().(*[]byte); ok && cap(*b) >= n {
		*b = (*b)[:n]
		return b
	}
	b := make([]byte, n)
	return &b
}

func putFrame(b *[]byte) { framePool.Put(b) }

// POST /api/develop/render
func (m *Module) handleRender(w http.ResponseWriter, r *http.Request, _ server.Params) {
	start := time.Now()
	var req struct {
		Session *string         `json:"session"`
		Seq     *int64          `json:"seq"`
		Params  json.RawMessage `json:"params"`
		View    json.RawMessage `json:"view"`
		Fmt     *string         `json:"fmt"`
		Quality *int            `json:"quality"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	format, quality := "rgba8", 85
	switch {
	case req.Session == nil:
		server.WriteError(w, server.BadRequest("session", "session is required"))
		return
	case req.Seq == nil || *req.Seq < 0:
		server.WriteError(w, server.BadRequest("seq", "seq is required: an integer of 0 or more"))
		return
	case req.Fmt != nil && *req.Fmt != "rgba8" && *req.Fmt != "jpeg":
		server.WriteError(w, server.BadRequest("fmt", `fmt must be "rgba8" or "jpeg"`))
		return
	case req.Quality != nil && (*req.Quality < 1 || *req.Quality > 100):
		server.WriteError(w, server.BadRequest("quality", "quality must be from 1 to 100"))
		return
	}
	if req.Fmt != nil {
		format = *req.Fmt
	}
	if req.Quality != nil {
		quality = *req.Quality
	}
	view, herr := parseView(req.View)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	p, herr := paramsBody(req.Params)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	s := m.session(*req.Session)
	if s == nil {
		server.WriteError(w, errSessionGoneHTTP())
		return
	}
	ctx, end := s.render.begin(r.Context(), s, *req.Seq)
	if ctx == nil {
		server.WriteError(w, errSupersededHTTP())
		return
	}
	defer end()

	src, prev, herr := m.acquire(ctx, s)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	defer m.release(src, prev)
	if p == nil {
		if p, herr = m.storedParams(ctx, s, src); herr != nil {
			server.WriteError(w, herr)
			return
		}
	}
	be, err := m.pickBase(ctx, s, src, prev, p, view)
	if err != nil {
		server.WriteError(w, runError(ctx, err))
		return
	}
	defer m.release(nil, be)
	if err := m.pool.acquire(ctx); err != nil {
		server.WriteError(w, requestEnded(ctx))
		return
	}
	timing := RenderTiming{Seq: *req.Seq, Scale: be.key.scale, Format: format, Width: view.OutW, Height: view.OutH,
		Wait: time.Since(start)}
	frame := getFrame(view.OutW * view.OutH * 4)
	t0 := time.Now()
	err = be.base.Render(ctx, p, view, imaging.RGBA8, *frame, view.OutW*4)
	timing.Render = time.Since(t0)
	var body []byte
	var jpg *bytes.Buffer
	if err == nil && format == "jpeg" {
		t1 := time.Now()
		jpg = getJPEGBuffer()
		err = imaging.EncodeJPEGTo(ctx, *frame, view.OutW, view.OutH, view.OutW*4, imaging.RGBA8,
			imaging.JPEGOptions{Quality: quality}, jpg)
		timing.Encode = time.Since(t1)
		body = jpg.Bytes()
	} else {
		body = *frame
	}
	m.pool.release()
	defer putFrame(frame)
	if jpg != nil {
		defer jpegPool.Put(jpg)
	}
	if err == nil && ctx.Err() != nil {
		err = context.Cause(ctx) // finished, but a newer request arrived meanwhile
	}
	if err != nil {
		server.WriteError(w, runError(ctx, err))
		return
	}
	timing.Bytes = len(body)
	timing.Total = time.Since(start)
	if m.opts.OnRender != nil {
		m.opts.OnRender(timing)
	}
	h := w.Header()
	h.Set("X-OKPhotos-Seq", strconv.FormatInt(*req.Seq, 10))
	h.Set("X-OKPhotos-Scale", strconv.Itoa(be.key.scale))
	if format == "rgba8" {
		server.WriteFrame(w, body, view.OutW, view.OutH)
		return
	}
	h.Set("Content-Type", "image/jpeg")
	h.Set("Content-Length", strconv.Itoa(len(body)))
	h.Set("X-OKPhotos-Width", strconv.Itoa(view.OutW))
	h.Set("X-OKPhotos-Height", strconv.Itoa(view.OutH))
	h.Set("X-OKPhotos-Format", "jpeg")
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(body)
}

var jpegPool = sync.Pool{New: func() any { return new(bytes.Buffer) }}

func getJPEGBuffer() *bytes.Buffer {
	b := jpegPool.Get().(*bytes.Buffer)
	b.Reset()
	return b
}

// ---- histogram ----------------------------------------------------------------------------

// POST /api/develop/histogram {"session", "seq", "params"}
func (m *Module) handleHistogram(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Session *string         `json:"session"`
		Seq     *int64          `json:"seq"`
		Params  json.RawMessage `json:"params"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	switch {
	case req.Session == nil:
		server.WriteError(w, server.BadRequest("session", "session is required"))
		return
	case req.Seq == nil || *req.Seq < 0:
		server.WriteError(w, server.BadRequest("seq", "seq is required: an integer of 0 or more"))
		return
	}
	p, herr := paramsBody(req.Params)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	s := m.session(*req.Session)
	if s == nil {
		server.WriteError(w, errSessionGoneHTTP())
		return
	}
	ctx, end := s.hist.begin(r.Context(), s, *req.Seq)
	if ctx == nil {
		server.WriteError(w, errSupersededHTTP())
		return
	}
	defer end()
	src, prev, herr := m.acquire(ctx, s)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	defer m.release(src, prev)
	if p == nil {
		if p, herr = m.storedParams(ctx, s, src); herr != nil {
			server.WriteError(w, herr)
			return
		}
	}
	// At the preview scale (API.md 6.4), with the lens corrections of these params.
	be, err := m.sessionBase(ctx, s, src, prev, prev.key.scale, p.LensFlags())
	if err != nil {
		server.WriteError(w, runError(ctx, err))
		return
	}
	defer m.release(nil, be)
	if err := m.pool.acquire(ctx); err != nil {
		server.WriteError(w, requestEnded(ctx))
		return
	}
	hist, err := be.base.Histogram(ctx, p)
	m.pool.release()
	if err == nil && ctx.Err() != nil {
		err = context.Cause(ctx)
	}
	if err != nil {
		server.WriteError(w, runError(ctx, err))
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{
		"seq": *req.Seq, "bins": 256, "pixels": hist.Pixels(),
		"r": hist.R[:], "g": hist.G[:], "b": hist.B[:], "luma": hist.Luma[:],
	})
}

// ---- white-balance picker -----------------------------------------------------------------

// wbPickJSON is the answer of wb-pick (API.md 6.4).
type wbPickJSON struct {
	WB     *wbPickWB `json:"wb"`
	Reason *string   `json:"reason"`
}

// Temp and Tint are the core's float32 values; encoding/json writes a float32 in the shortest
// form that reads back as the same float32, so sending them back as params is exact.
type wbPickWB struct {
	Mode string  `json:"mode"`
	Temp float32 `json:"temp"`
	Tint float32 `json:"tint"`
}

// POST /api/develop/wb-pick {"session", "params", "x", "y", "flags"}: the white balance that
// makes the point (x, y) of the developed image neutral, from a 5 x 5 sample of the preview
// base before white balance (okp_base_wb_pick, docs/PIPELINE.md 16.10). params (or the stored
// edit) fix the geometry and the profile. Waits for the base like render; no seq, so nothing
// supersedes it, but closing the session or dropping the request ends it.
func (m *Module) handleWBPick(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Session *string         `json:"session"`
		Params  json.RawMessage `json:"params"`
		X       *float64        `json:"x"`
		Y       *float64        `json:"y"`
		Flags   []string        `json:"flags"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	switch {
	case req.Session == nil:
		server.WriteError(w, server.BadRequest("session", "session is required"))
		return
	case req.X == nil || !(*req.X >= 0 && *req.X <= 1):
		server.WriteError(w, server.BadRequest("x", "x must be a number from 0 to 1"))
		return
	case req.Y == nil || !(*req.Y >= 0 && *req.Y <= 1):
		server.WriteError(w, server.BadRequest("y", "y must be a number from 0 to 1"))
		return
	}
	noCrop, herr := parseFlags(req.Flags, "flags")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	p, herr := paramsBody(req.Params)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	s := m.session(*req.Session)
	if s == nil {
		server.WriteError(w, errSessionGoneHTTP())
		return
	}
	ctx, cancel := context.WithCancelCause(r.Context())
	stop := context.AfterFunc(s.ctx, func() { cancel(errSessionGone) })
	defer func() {
		stop()
		cancel(context.Canceled)
	}()
	src, prev, herr := m.acquire(ctx, s)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	defer m.release(src, prev)
	if p == nil {
		if p, herr = m.storedParams(ctx, s, src); herr != nil {
			server.WriteError(w, herr)
			return
		}
	}
	// The preview base (API.md 6.4), with the lens corrections of these params: the point is
	// the pixel the user sees.
	be, err := m.sessionBase(ctx, s, src, prev, prev.key.scale, p.LensFlags())
	if err != nil {
		server.WriteError(w, runError(ctx, err))
		return
	}
	defer m.release(nil, be)
	if err := m.pool.acquire(ctx); err != nil {
		server.WriteError(w, requestEnded(ctx))
		return
	}
	pick, err := be.base.WBPick(ctx, p, *req.X, *req.Y, noCrop)
	m.pool.release()
	if err == nil && ctx.Err() != nil {
		err = context.Cause(ctx)
	}
	if err != nil {
		server.WriteError(w, runError(ctx, err))
		return
	}
	var out wbPickJSON
	if pick.OK() {
		out.WB = &wbPickWB{Mode: "custom", Temp: float32(pick.Temp), Tint: float32(pick.Tint)}
	} else {
		reason := pick.Reason
		out.Reason = &reason
	}
	server.WriteJSON(w, http.StatusOK, out)
}

// ---- the synthetic chart ------------------------------------------------------------------

// RenderChart renders the synthetic chart for GET /api/dev/chart on the worker pool, with the
// chart's base kept in the base cache (repeated requests at one size reuse it). Errors are
// *imaging.Error or *server.HTTPError.
func (m *Module) RenderChart(ctx context.Context, width, height int, params []byte) ([]byte, int, int, error) {
	p, err := imaging.ParseParams(params)
	if err != nil {
		return nil, 0, 0, err
	}
	src := m.sources.get(syntheticKey(width, height), func(context.Context) (Original, error) {
		return Original{SyntheticWidth: width, SyntheticHeight: height}, nil
	})
	defer m.sources.release(src)
	if err := src.wait(ctx); err != nil {
		return nil, 0, 0, chartError(ctx, err)
	}
	be, err := m.bases.get(ctx, src, 1, p.LensFlags())
	if err != nil {
		return nil, 0, 0, chartError(ctx, err)
	}
	defer m.bases.release(be)
	w, h, err := be.base.RenderSize(p, false)
	if err != nil {
		return nil, 0, 0, err
	}
	if err := m.pool.acquire(ctx); err != nil {
		return nil, 0, 0, chartError(ctx, err)
	}
	defer m.pool.release()
	pix := make([]byte, w*h*4)
	if err := be.base.Render(ctx, p, imaging.FullView(w, h), imaging.RGBA8, pix, w*4); err != nil {
		return nil, 0, 0, chartError(ctx, err)
	}
	return pix, w, h, nil
}

func chartError(ctx context.Context, err error) error {
	var ce *imaging.Error
	if ctx.Err() == nil && errors.As(err, &ce) {
		return err
	}
	return runError(ctx, err)
}
