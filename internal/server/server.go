// Package server is the HTTP layer of okphotosd: guards, routing, JSON errors, the embedded web
// UI and the API of docs/API.md.
//
// WP-00 provides the frame: the guards of docs/API.md 1.2, the response headers of 1.3, the
// error format of 1.5, a router that answers every contract endpoint (501 until its work
// package lands), GET /api/status, the diagnostic GET /api/dev/chart and the static shell.
package server

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"strconv"
	"sync"
	"time"

	"okphotos/internal/imaging"
)

// Version is the daemon version reported by GET /api/status.
const Version = "0.1.0-dev"

// APIVersion is the version of docs/API.md this server implements.
const APIVersion = 1

// Config is what the daemon needs to start.
type Config struct {
	StateDir string // absolute; exists
	CacheDir string // absolute; exists
	Port     int    // 0 picks a free port (tests)
}

// Server is one running daemon instance.
type Server struct {
	cfg     Config
	started time.Time
	core    *imaging.Context
	router  router

	mu   sync.Mutex
	ln   net.Listener
	port int
	http *http.Server
}

// New prepares a server. Call Listen, then Serve.
func New(cfg Config) (*Server, error) {
	core, err := imaging.NewContext()
	if err != nil {
		return nil, err
	}
	s := &Server{cfg: cfg, started: time.Now().UTC(), core: core}
	s.registerRoutes()
	return s, nil
}

// Listen binds 127.0.0.1:<port>. The address is fixed: this server is never reachable from
// another machine (PLAN.md goal 6).
func (s *Server) Listen() error {
	ln, err := net.Listen("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(s.cfg.Port)))
	if err != nil {
		return fmt.Errorf("cannot bind 127.0.0.1:%d: %w", s.cfg.Port, err)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.ln = ln
	s.port = ln.Addr().(*net.TCPAddr).Port
	s.http = &http.Server{
		Handler:           s,
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       2 * time.Minute,
		MaxHeaderBytes:    64 << 10,
		ErrorLog:          log.New(os.Stderr, "okphotosd http: ", log.LstdFlags),
	}
	return nil
}

// Port returns the bound port (after Listen).
func (s *Server) Port() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.port
}

// URL returns the address of the web UI.
func (s *Server) URL() string { return "http://127.0.0.1:" + strconv.Itoa(s.Port()) + "/" }

// Serve handles requests until Shutdown. It returns nil after a clean shutdown.
func (s *Server) Serve() error {
	s.mu.Lock()
	srv, ln := s.http, s.ln
	s.mu.Unlock()
	if srv == nil {
		return errors.New("server: Serve called before Listen")
	}
	if err := srv.Serve(ln); err != nil && !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	return nil
}

// Shutdown stops accepting requests, waits for the running ones, then frees the core context.
func (s *Server) Shutdown(ctx context.Context) error {
	s.mu.Lock()
	srv := s.http
	s.mu.Unlock()
	var err error
	if srv != nil {
		if err = srv.Shutdown(ctx); err != nil {
			_ = srv.Close()
		}
	}
	s.core.Close()
	return err
}

// ServeHTTP is the single entry point: base headers, guards, then routing.
func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	setBaseHeaders(w.Header())
	defer func() {
		if p := recover(); p != nil {
			log.Printf("okphotosd: panic in %s %s: %v", r.Method, r.URL.Path, p)
			WriteError(w, NewError(http.StatusInternalServerError, "internal_error", "internal error; see the daemon log"))
		}
	}()
	if herr := s.checkGuards(r); herr != nil {
		w.Header().Set("Connection", "close")
		WriteError(w, herr)
		return
	}
	path := r.URL.Path
	if r.Method == http.MethodGet || r.Method == http.MethodHead {
		if s.serveStatic(w, path) {
			return
		}
	}
	rt, params, known := s.router.find(r.Method, path)
	switch {
	case rt != nil:
		rt.handle(w, r, params)
	case known || (r.Method != http.MethodGet && r.Method != http.MethodHead && staticName(path) != ""):
		WriteError(w, NewError(http.StatusMethodNotAllowed, "method_not_allowed", r.Method+" is not allowed for "+path))
	default:
		WriteError(w, NewError(http.StatusNotFound, "not_found", "no such path: "+path))
	}
}
