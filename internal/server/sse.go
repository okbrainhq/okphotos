package server

import (
	"errors"
	"net/http"
	"time"

	"okphotos/internal/server/events"
)

// sseWriteTimeout bounds one write to an event stream. A client that does not read for this
// long is disconnected; it reconnects and gets a fresh hello.
const sseWriteTimeout = 30 * time.Second

// GET /api/events (docs/API.md 2): server-sent events. Every connection starts with `hello`
// carrying the status and the queued and running jobs; there is no replay and Last-Event-ID is
// ignored. Publishing never waits for a stream: see package events.
func (s *Server) handleEvents(w http.ResponseWriter, r *http.Request, _ Params) {
	if herr := CheckQuery(r); herr != nil {
		WriteError(w, herr)
		return
	}
	if r.Method == http.MethodHead {
		w.Header().Set("Content-Type", "text/event-stream")
		w.WriteHeader(http.StatusOK)
		return
	}
	c, helloID, err := s.hub.Subscribe()
	switch {
	case errors.Is(err, events.ErrTooManyClients):
		WriteError(w, NewError(http.StatusServiceUnavailable, "unavailable", "too many event streams are open (at most 16)"))
		return
	case err != nil:
		WriteError(w, NewError(http.StatusServiceUnavailable, "unavailable", "the daemon is shutting down"))
		return
	}
	defer c.Close()
	st, herr := s.status(r.Context())
	if herr != nil {
		WriteError(w, herr)
		return
	}
	hello, err := events.Hello(helloID, events.HelloData{API: APIVersion, ServerTime: time.Now(), Status: st, Jobs: s.jobs.Active()})
	if err != nil {
		WriteError(w, err)
		return
	}
	h := w.Header()
	h.Set("Content-Type", "text/event-stream")
	h.Set("Cache-Control", "no-store")
	h.Set("X-Accel-Buffering", "no")
	w.WriteHeader(http.StatusOK)
	rc := http.NewResponseController(w)
	// The stream outlives the server's ReadTimeout. net/http already clears the read deadline
	// once the request is read; clearing it here does not depend on that detail
	// (TestEventStreamOutlivesReadTimeout).
	_ = rc.SetReadDeadline(time.Time{})
	// When the hub drops the client (its queue overflowed, or shutdown) while a write is
	// blocked on a client that stopped reading, end that write now instead of after
	// sseWriteTimeout.
	streamDone := make(chan struct{})
	defer close(streamDone)
	go func() {
		select {
		case <-c.Done():
			_ = rc.SetWriteDeadline(time.Now())
		case <-streamDone:
		}
	}()
	_ = c.Stream(r.Context(), &sseWriter{w: w, rc: rc}, hello, s.cfg.Heartbeat)
}

type sseWriter struct {
	w  http.ResponseWriter
	rc *http.ResponseController
}

func (s *sseWriter) Write(b []byte) (int, error) {
	_ = s.rc.SetWriteDeadline(time.Now().Add(sseWriteTimeout))
	return s.w.Write(b)
}

func (s *sseWriter) Flush() error { return s.rc.Flush() }
