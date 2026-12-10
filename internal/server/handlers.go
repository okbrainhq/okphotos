package server

import (
	"context"
	"errors"
	"net/http"
	"strconv"

	"okphotos/internal/imaging"
)

// WriteFrame writes a raw RGBA8 frame (docs/API.md 6.3, "Raw frames"), for C3.
func WriteFrame(w http.ResponseWriter, pix []byte, width, height int) {
	h := w.Header()
	h.Set("Content-Type", "application/octet-stream")
	h.Set("Content-Length", strconv.Itoa(len(pix)))
	h.Set("X-OKPhotos-Width", strconv.Itoa(width))
	h.Set("X-OKPhotos-Height", strconv.Itoa(height))
	h.Set("X-OKPhotos-Format", "rgba8")
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(pix)
}

// CoreError maps a failure of the C core to an API error (for C3). An *HTTPError passes
// through unchanged.
func CoreError(err error) *HTTPError {
	var he *HTTPError
	if errors.As(err, &he) {
		return he
	}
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

// ChartRenderer renders the synthetic chart of GET /api/dev/chart: an RGBA8 frame and its size
// for a width x height chart developed with a params document. Cancelling ctx (the client went
// away) should stop the render.
type ChartRenderer func(ctx context.Context, width, height int, params []byte) (pix []byte, w, h int, err error)

// SetChartRenderer replaces the chart renderer. WP-C3 installs one that runs on its render
// worker pool and base cache; without it the chart is rendered directly on the core context.
// It must be called before Serve.
func (s *Server) SetChartRenderer(fn ChartRenderer) {
	if s.serving.Load() {
		panic("server: SetChartRenderer after Serve")
	}
	s.chart = fn
}

// GET /api/dev/chart?w=&h=&exposure= : the synthetic test chart rendered by the C core through
// cgo, as a raw RGBA8 frame. It proves the browser -> API -> cgo -> C path and stays as a
// diagnostics endpoint.
func (s *Server) handleChart(w http.ResponseWriter, r *http.Request, _ Params) {
	if herr := CheckQuery(r, "w", "h", "exposure"); herr != nil {
		WriteError(w, herr)
		return
	}
	width, herr := QueryInt(r, "w", 960, 16, 4096)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	height, herr := QueryInt(r, "h", 640, 16, 4096)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	exposure, herr := QueryFloat(r, "exposure", 0, -5, 5)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	// Look "linear" shows the chart's own values (docs/PIPELINE.md section 9): no base curve.
	params := []byte(`{"v":1,"look":"linear","exposure":` + strconv.FormatFloat(exposure, 'f', 4, 64) + `}`)
	render := s.chart
	if render == nil {
		render = s.core.RenderChartContext
	}
	pix, pw, ph, err := render(r.Context(), width, height, params)
	if err != nil {
		WriteError(w, CoreError(err))
		return
	}
	WriteFrame(w, pix, pw, ph)
}
