// Package server is the HTTP layer of okphotosd: guards, routing, JSON errors, the embedded web
// UI, server-sent events, the job endpoints and the system endpoints of docs/API.md.
//
// Layout of the package:
//
//	server.go     Server: construction, listen/serve/shutdown, the request pipeline
//	guards.go     docs/API.md 1.2 (Host, Origin, Sec-Fetch-Site, X-OKPhotos)
//	httpx.go      errors, JSON bodies, query parameters, response helpers (1.3–1.5)
//	router.go     the route table matcher
//	routes.go     the endpoint index of docs/API.md 12 and Handle, the registration point
//	status.go     GET /api/status and the Library interface
//	sse.go        GET /api/events
//	jobs_api.go   /api/jobs*, StartJob
//	handlers.go   GET /api/dev/chart
//	static.go     "/" and "/static/*"
//
// Subpackages: events (the event hub and typed events, importable by any package) and config
// (STATE/config.json, directory rules, the state lock).
//
// Plugging in an API package (C2, C3, C4):
//
//   - Routes: a Register(srv *server.Server, deps…) function calls srv.Handle(method, pattern, h)
//     for each endpoint of docs/API.md section 12 it implements; cmd/okphotosd/modules.go calls
//     it before Serve. Guards, the 1 MiB body limit, panic recovery, logging and the
//     no_library gate (docs/API.md 1.5) are applied before h runs. Use DecodeJSONBody,
//     DecodeEmptyBody, CheckQuery, QueryInt, QueryList, WriteJSON, WriteError, BadRequest and
//     NewError for the conventions of docs/API.md 1.4 and 1.5.
//   - Events: srv.Events().Publish(events.Assets(…)) and the other constructors of package
//     events; packages below the server take an events.Publisher.
//   - Jobs: srv.StartJob(kind, fn) then WriteJobStarted(w, job, extra); the job function
//     reports with jobs.Task and returns its result.
//   - Catalog: srv.SetLibrary(l) once a catalog exists (status, no_library gate).
//   - Resources to release at exit: srv.OnShutdown(fn).
//   - Settings and root paths: srv.Settings().Get / Update (STATE/config.json).
package server

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"runtime/debug"
	"strconv"
	"sync"
	"sync/atomic"
	"time"

	"okphotos/internal/imaging"
	"okphotos/internal/jobs"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
)

// Version is the daemon version reported by GET /api/status and okphotosd --version. A variable
// so that the build can stamp it from git (`-ldflags -X okphotos/internal/server.Version=…`,
// root Makefile and packaging/); unstamped builds and tests report the default.
var Version = "0.1.0-dev"

// APIVersion is the version of docs/API.md this server implements.
const APIVersion = 1

// Config is what the daemon needs to start.
type Config struct {
	StateDir   string // absolute; exists; locked by the caller (config.Lock)
	CacheDir   string // absolute; exists
	TempDir    string // optional CLI/env override for temporary runtime var storage
	TempSource string // "cli" or "env" when TempDir is set
	Port       int    // 0 picks a free port (tests)

	// Settings is STATE/config.json. Nil: New opens it with config.Open.
	Settings *config.Store
	// Logger is the daemon log. Nil: standard error.
	Logger *log.Logger
	// LogRequests logs every request. Otherwise only requests other than GET/HEAD, errors and
	// slow requests are logged.
	LogRequests bool
	// Heartbeat is the SSE heartbeat interval. Zero: 15 seconds (docs/API.md 2).
	Heartbeat time.Duration
}

// Server is one running daemon instance.
type Server struct {
	cfg      Config
	log      *log.Logger
	started  time.Time
	core     *imaging.Context
	settings *config.Store
	hub      *events.Hub
	jobs     *jobs.Manager
	router   router

	chart ChartRenderer // GET /api/dev/chart; nil renders on core directly

	library  atomic.Pointer[libraryBox]
	onInput  atomic.Pointer[func()]
	serving  atomic.Bool
	stopping atomic.Bool

	mu        sync.Mutex
	ln        net.Listener
	port      int
	http      *http.Server
	onStopped []func()

	tempMu   sync.RWMutex
	tempInfo TempInfo
}

// New prepares a server: the C core context, config.json, the event hub and the job manager
// (whose history lives in STATE/jobs). Register the handlers of other packages with Handle,
// then call Listen and Serve.
func New(cfg Config) (*Server, error) {
	logger := cfg.Logger
	if logger == nil {
		logger = log.New(os.Stderr, "okphotosd: ", log.LstdFlags)
	}
	settings := cfg.Settings
	if settings == nil {
		var err error
		if settings, err = config.Open(cfg.StateDir, cfg.CacheDir); err != nil {
			return nil, err
		}
	}
	hub := events.NewHub(events.Options{Logf: logger.Printf})
	jm, err := jobs.New(jobs.Options{Dir: filepath.Join(cfg.StateDir, "jobs"), Publisher: hub, Logf: logger.Printf})
	if err != nil {
		return nil, err
	}
	core, err := imaging.NewContext()
	if err != nil {
		return nil, err
	}
	s := &Server{cfg: cfg, log: logger, started: time.Now().UTC(), core: core, settings: settings, hub: hub, jobs: jm}
	s.RefreshTempDir()
	s.registerRoutes()
	return s, nil
}

// Events returns the event hub. Other packages publish through it (it is an events.Publisher).
func (s *Server) Events() *events.Hub { return s.hub }

// Jobs returns the job manager. Endpoints that start jobs should use StartJob.
func (s *Server) Jobs() *jobs.Manager { return s.jobs }

// Settings returns STATE/config.json.
func (s *Server) Settings() *config.Store { return s.settings }

// Logger returns the daemon log.
func (s *Server) Logger() *log.Logger { return s.log }

// Core returns the C core context of the daemon (diagnostics, Develop).
func (s *Server) Core() *imaging.Context { return s.core }

// StateDir and CacheDir return the local directories.
func (s *Server) StateDir() string { return s.cfg.StateDir }
func (s *Server) CacheDir() string { return s.cfg.CacheDir }

// Listen binds 127.0.0.1:<port>. The address is fixed: this server is never reachable from
// another machine (PLAN.md goal 6), and nothing in Config can change that.
func (s *Server) Listen() error {
	ln, err := net.Listen("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(s.cfg.Port)))
	if err != nil {
		return fmt.Errorf("cannot bind 127.0.0.1:%d: %w", s.cfg.Port, err)
	}
	if a, ok := ln.Addr().(*net.TCPAddr); !ok || !a.IP.IsLoopback() {
		ln.Close()
		return fmt.Errorf("refusing to listen on %v: not loopback", ln.Addr())
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.ln = ln
	s.port = ln.Addr().(*net.TCPAddr).Port
	s.http = &http.Server{
		Handler:           s,
		ReadHeaderTimeout: 10 * time.Second,
		ReadTimeout:       readTimeout, // bodies are at most 1 MiB; no WriteTimeout: SSE streams are long
		IdleTimeout:       2 * time.Minute,
		MaxHeaderBytes:    64 << 10,
		ErrorLog:          log.New(s.log.Writer(), s.log.Prefix()+"http: ", s.log.Flags()),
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
	s.serving.Store(true)
	if err := srv.Serve(ln); err != nil && !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	return nil
}

// Shutdown stops the daemon in order: event streams end, new jobs are refused and running ones
// are cancelled (recorded as interrupted), the HTTP server stops accepting and waits for the
// requests in flight, then the C core context is freed once no job can use it any more.
func (s *Server) Shutdown(ctx context.Context) error {
	s.stopping.Store(true)
	s.hub.Close()
	jobsDone := make(chan error, 1)
	go func() { jobsDone <- s.jobs.Shutdown(ctx) }()
	s.mu.Lock()
	srv := s.http
	s.mu.Unlock()
	var err error
	if srv != nil {
		if err = srv.Shutdown(ctx); err != nil {
			_ = srv.Close()
		}
	}
	if jerr := <-jobsDone; jerr != nil {
		// A job may still be inside the C core; leave the context to the process exit.
		s.log.Printf("shutdown: %v", jerr)
		if err == nil {
			err = jerr
		}
		return err
	}
	s.mu.Lock()
	hooks := s.onStopped
	s.onStopped = nil
	s.mu.Unlock()
	if err == nil {
		// Only when every request finished: a handler cut off by the deadline may still run.
		for i := len(hooks) - 1; i >= 0; i-- {
			hooks[i]()
		}
	}
	s.core.Close()
	return err
}

// OnShutdown registers fn to run during Shutdown once no request and no job can be running any
// more (for example closing the catalog). Hooks run in reverse order of registration. They are
// skipped when requests or jobs did not stop in time: one may still be using what they would
// close, and the process exit cleans up instead.
func (s *Server) OnShutdown(fn func()) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.onStopped = append(s.onStopped, fn)
}

// OnInput installs fn, called before every request to an endpoint with a method other than GET
// and HEAD (input from the owner, as opposed to the UI polling). The storage engine's idle apply
// policy counts from it (docs/API.md 10, apply.policy idle). fn must be cheap and must not
// block; nil removes it.
func (s *Server) OnInput(fn func()) {
	if fn == nil {
		s.onInput.Store(nil)
		return
	}
	s.onInput.Store(&fn)
}

// readTimeout bounds reading a request (headers and body); it must not end event streams.
var readTimeout = 2 * time.Minute

// slowRequest is the duration after which a request is logged even when it succeeded.
const slowRequest = time.Second

// ServeHTTP is the single entry point: base headers, guards, body limit, then static files or
// the route table. Panics are recovered into 500 internal_error, and requests are logged.
func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	start := time.Now()
	rw := &responseWriter{ResponseWriter: w}
	setBaseHeaders(w.Header())
	defer func() {
		p := recover()
		if p != nil && p != http.ErrAbortHandler {
			s.log.Printf("panic in %s %s: %v\n%s", r.Method, r.URL.Path, p, debug.Stack())
			if !rw.wroteHeader {
				WriteError(rw, NewError(http.StatusInternalServerError, "internal_error", "internal error; see the daemon log"))
				p = nil
			}
		}
		s.logRequest(r, rw, time.Since(start))
		if p != nil {
			// The response had started: abort the connection so the client sees a failure,
			// not a truncated success.
			panic(http.ErrAbortHandler)
		}
	}()
	s.serve(rw, r)
}

func (s *Server) serve(w http.ResponseWriter, r *http.Request) {
	if herr := s.checkGuards(r); herr != nil {
		w.Header().Set("Connection", "close")
		WriteError(w, herr)
		return
	}
	if s.stopping.Load() {
		w.Header().Set("Connection", "close")
		WriteError(w, NewError(http.StatusServiceUnavailable, "unavailable", "the daemon is shutting down"))
		return
	}
	if r.ContentLength > MaxJSONBody {
		w.Header().Set("Connection", "close")
		WriteError(w, NewError(http.StatusRequestEntityTooLarge, "too_large", "request body is larger than 1 MiB"))
		return
	}
	if r.Body != nil && r.Body != http.NoBody {
		r.Body = http.MaxBytesReader(w, r.Body, MaxJSONBody+1)
	}
	path := r.URL.Path
	if r.Method == http.MethodGet || r.Method == http.MethodHead {
		if s.serveStatic(w, path) {
			return
		}
	}
	rt, params, known := s.router.find(r.Method, path)
	if rt != nil && r.Method != http.MethodGet && r.Method != http.MethodHead {
		if fn := s.onInput.Load(); fn != nil {
			(*fn)()
		}
	}
	switch {
	case rt != nil:
		if rt.needsLibrary && rt.implemented {
			if herr := s.libraryReady(); herr != nil {
				WriteError(w, herr)
				return
			}
		}
		rt.handle(w, r, params)
	case known || (r.Method != http.MethodGet && r.Method != http.MethodHead && staticName(path) != ""):
		WriteError(w, NewError(http.StatusMethodNotAllowed, "method_not_allowed", r.Method+" is not allowed for "+path))
	default:
		WriteError(w, NewError(http.StatusNotFound, "not_found", "no such path: "+path))
	}
}

func (s *Server) logRequest(r *http.Request, rw *responseWriter, d time.Duration) {
	status := rw.status
	if status == 0 {
		status = http.StatusOK
	}
	if !s.cfg.LogRequests && (r.Method == http.MethodGet || r.Method == http.MethodHead) &&
		status < 400 && (d < slowRequest || r.URL.Path == "/api/events") {
		return
	}
	target := r.URL.Path
	if q := r.URL.RawQuery; q != "" {
		if len(q) > 200 {
			q = q[:200] + "…"
		}
		target += "?" + q
	}
	s.log.Printf("%s %s %d %s %dB", r.Method, target, status, d.Round(100*time.Microsecond), rw.bytes)
}

// responseWriter records the status and size for the request log and whether the response has
// started (for panic recovery). It unwraps for http.ResponseController (SSE flushing and write
// deadlines).
type responseWriter struct {
	http.ResponseWriter
	status      int
	bytes       int64
	wroteHeader bool
}

func (w *responseWriter) WriteHeader(code int) {
	if !w.wroteHeader {
		w.status = code
		w.wroteHeader = true
	}
	w.ResponseWriter.WriteHeader(code)
}

func (w *responseWriter) Write(b []byte) (int, error) {
	if !w.wroteHeader {
		w.WriteHeader(http.StatusOK)
	}
	n, err := w.ResponseWriter.Write(b)
	w.bytes += int64(n)
	return n, err
}

func (w *responseWriter) Flush() {
	if f, ok := w.ResponseWriter.(http.Flusher); ok {
		f.Flush()
	}
}

func (w *responseWriter) Unwrap() http.ResponseWriter { return w.ResponseWriter }
