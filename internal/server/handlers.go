package server

import (
	"errors"
	"math"
	"net/http"
	"os"
	"strconv"

	"okphotos/internal/imaging"
)

// GET /api/status (docs/API.md section 2).
func (s *Server) handleStatus(w http.ResponseWriter, r *http.Request, _ map[string]string) {
	if herr := checkQuery(r); herr != nil {
		WriteError(w, herr)
		return
	}
	WriteJSON(w, http.StatusOK, map[string]any{
		"app":        "okphotos",
		"version":    Version,
		"api":        APIVersion,
		"pid":        os.Getpid(),
		"started_at": s.started.Format("2006-01-02T15:04:05Z"),
		"port":       s.Port(),
		"state_dir":  s.cfg.StateDir,
		"cache_dir":  s.cfg.CacheDir,
		"core": map[string]any{
			"version": imaging.Version(),
			"abi":     imaging.ABI(),
			"stub":    imaging.Stub(),
			"caps":    imaging.Capabilities(),
		},
		"library": nil, // WP-B1/C4: the catalog summary
	})
}

func queryInt(r *http.Request, name string, def, lo, hi int) (int, *HTTPError) {
	raw := r.URL.Query()[name]
	if len(raw) == 0 {
		return def, nil
	}
	v, err := strconv.Atoi(raw[0])
	if len(raw) > 1 || err != nil || v < lo || v > hi {
		return 0, BadRequest(name, name+" must be an integer from "+strconv.Itoa(lo)+" to "+strconv.Itoa(hi))
	}
	return v, nil
}

func queryFloat(r *http.Request, name string, def, lo, hi float64) (float64, *HTTPError) {
	raw := r.URL.Query()[name]
	if len(raw) == 0 {
		return def, nil
	}
	v, err := strconv.ParseFloat(raw[0], 64)
	if len(raw) > 1 || err != nil || math.IsNaN(v) || v < lo || v > hi {
		return 0, BadRequest(name, name+" must be a number from "+strconv.FormatFloat(lo, 'g', -1, 64)+
			" to "+strconv.FormatFloat(hi, 'g', -1, 64))
	}
	return v, nil
}

// writeFrame writes a raw RGBA8 frame (docs/API.md 6.3, "Raw frames").
func writeFrame(w http.ResponseWriter, pix []byte, width, height int) {
	h := w.Header()
	h.Set("Content-Type", "application/octet-stream")
	h.Set("Content-Length", strconv.Itoa(len(pix)))
	h.Set("X-OKPhotos-Width", strconv.Itoa(width))
	h.Set("X-OKPhotos-Height", strconv.Itoa(height))
	h.Set("X-OKPhotos-Format", "rgba8")
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(pix)
}

// coreError maps a failure of the C core to an API error.
func coreError(err error) *HTTPError {
	var ce *imaging.Error
	if !errors.As(err, &ce) {
		return NewError(http.StatusInternalServerError, "internal_error", "internal error; see the daemon log")
	}
	switch ce.Code {
	case "params":
		return NewError(http.StatusBadRequest, "bad_params", ce.Msg).With("field", ce.Field)
	case "invalid":
		return NewError(http.StatusBadRequest, "bad_request", ce.Msg).With("param", "")
	case "not_implemented":
		return NewError(http.StatusNotImplemented, "not_implemented", ce.Msg)
	case "nomem", "limit":
		return NewError(http.StatusServiceUnavailable, "unavailable", ce.Msg)
	default:
		return NewError(http.StatusUnprocessableEntity, "decode_failed", ce.Msg)
	}
}

// GET /api/dev/chart?w=&h=&exposure= : the synthetic test chart rendered by the C core through
// cgo, as a raw RGBA8 frame. It proves the browser -> API -> cgo -> C path and stays as a
// diagnostics endpoint.
func (s *Server) handleChart(w http.ResponseWriter, r *http.Request, _ map[string]string) {
	if herr := checkQuery(r, "w", "h", "exposure"); herr != nil {
		WriteError(w, herr)
		return
	}
	width, herr := queryInt(r, "w", 960, 16, 4096)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	height, herr := queryInt(r, "h", 640, 16, 4096)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	exposure, herr := queryFloat(r, "exposure", 0, -5, 5)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	params := []byte(`{"v":1,"exposure":` + strconv.FormatFloat(exposure, 'f', 4, 64) + `}`)
	pix, pw, ph, err := s.core.RenderChart(width, height, params)
	if err != nil {
		WriteError(w, coreError(err))
		return
	}
	writeFrame(w, pix, pw, ph)
}
