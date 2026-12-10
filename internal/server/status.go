package server

import (
	"context"
	"errors"
	"net/http"
	"os"
	"time"

	"okphotos/internal/imaging"
)

// ErrNoLibrary is what Library.Ready returns while there is no catalog yet; the server answers
// 409 no_library.
var ErrNoLibrary = errors.New("no library exists yet")

// Library is the catalog seen from the system endpoints. The package that owns the catalog and
// the roots provides it with SetLibrary (C4 wires it); until then the daemon reports
// "library": null and every endpoint that needs a catalog answers 409 no_library.
type Library interface {
	// Ready is called before every endpoint that needs a catalog. It returns nil when the
	// catalog can be used, ErrNoLibrary when none exists yet, or an *HTTPError to send instead
	// (for example 503 unavailable while a restore replaces the catalog). It must be cheap.
	Ready() error
	// Status returns the "library" member of GET /api/status, or nil when no library exists.
	// RunningJobs is filled in by the server.
	Status(ctx context.Context) (*LibraryStatus, error)
}

// LibraryStatus is the "library" object of GET /api/status (docs/API.md 2).
type LibraryStatus struct {
	LibraryID     string       `json:"library_id"`
	Schema        int          `json:"schema"`
	Assets        int64        `json:"assets"`
	Picked        int64        `json:"picked"`
	Trashed       int64        `json:"trashed"`
	Inbox         InboxStatus  `json:"inbox"`
	Roots         []RootStatus `json:"roots"`
	PendingOps    int64        `json:"pending_ops"`
	HeldDemotions int64        `json:"held_demotions"`
	RunningJobs   int          `json:"running_jobs"`
	LastBackupAt  *time.Time   `json:"last_backup_at"`
}

// InboxStatus is library.inbox.
type InboxStatus struct {
	Count int64 `json:"count"`
	Bytes int64 `json:"bytes"`
}

// RootStatus is one entry of library.roots.
type RootStatus struct {
	Role  string  `json:"role"`
	Path  *string `json:"path"`
	State string  `json:"state"` // docs/API.md 8.1
}

type libraryBox struct{ l Library }

// SetLibrary installs the catalog view (nil removes it). It may be called at any time, for
// example when the first PUT /api/storage/roots creates the library or a restore replaces it.
func (s *Server) SetLibrary(l Library) {
	if l == nil {
		s.library.Store(nil)
		return
	}
	s.library.Store(&libraryBox{l})
}

// Library returns the installed catalog view, or nil.
func (s *Server) Library() Library {
	if b := s.library.Load(); b != nil {
		return b.l
	}
	return nil
}

// libraryReady is the no_library gate of docs/API.md 1.5.
func (s *Server) libraryReady() *HTTPError {
	l := s.Library()
	var err error
	if l == nil {
		err = ErrNoLibrary
	} else {
		err = l.Ready()
	}
	if err == nil {
		return nil
	}
	var he *HTTPError
	if errors.As(err, &he) {
		return he
	}
	if errors.Is(err, ErrNoLibrary) {
		return NewError(http.StatusConflict, "no_library", "there is no library yet: set the storage roots or restore a backup")
	}
	s.log.Printf("library check: %v", err)
	return NewError(http.StatusServiceUnavailable, "unavailable", "the catalog is not available; see the daemon log")
}

// Status is the body of GET /api/status.
type Status struct {
	App       string         `json:"app"`
	Version   string         `json:"version"`
	API       int            `json:"api"`
	PID       int            `json:"pid"`
	StartedAt time.Time      `json:"started_at"`
	Port      int            `json:"port"`
	StateDir  string         `json:"state_dir"`
	CacheDir  string         `json:"cache_dir"`
	Core      CoreStatus     `json:"core"`
	Library   *LibraryStatus `json:"library"`
}

// CoreStatus is status.core.
type CoreStatus struct {
	Version string   `json:"version"`
	ABI     int      `json:"abi"`
	Stub    bool     `json:"stub"`
	Caps    []string `json:"caps"`
}

// status builds the body of GET /api/status (also the `status` of the SSE hello event).
func (s *Server) status(ctx context.Context) (*Status, *HTTPError) {
	st := &Status{
		App:       "okphotos",
		Version:   Version,
		API:       APIVersion,
		PID:       os.Getpid(),
		StartedAt: s.started.Truncate(time.Second),
		Port:      s.Port(),
		StateDir:  s.cfg.StateDir,
		CacheDir:  s.cfg.CacheDir,
		Core: CoreStatus{
			Version: imaging.Version(),
			ABI:     imaging.ABI(),
			Stub:    imaging.Stub(),
			Caps:    imaging.Capabilities(),
		},
	}
	if st.Core.Caps == nil {
		st.Core.Caps = []string{}
	}
	if l := s.Library(); l != nil {
		lib, err := l.Status(ctx)
		if err != nil {
			var he *HTTPError
			if errors.As(err, &he) {
				return nil, he
			}
			s.log.Printf("library status: %v", err)
			return nil, NewError(http.StatusInternalServerError, "internal_error", "cannot read the library status; see the daemon log")
		}
		if lib != nil {
			c := *lib
			c.RunningJobs = s.jobs.RunningCount()
			if c.Roots == nil {
				c.Roots = []RootStatus{}
			}
			if c.LastBackupAt != nil {
				t := c.LastBackupAt.UTC().Truncate(time.Second)
				c.LastBackupAt = &t
			}
			st.Library = &c
		}
	}
	return st, nil
}

// GET /api/status (docs/API.md section 2). Never needs a library.
func (s *Server) handleStatus(w http.ResponseWriter, r *http.Request, _ Params) {
	if herr := CheckQuery(r); herr != nil {
		WriteError(w, herr)
		return
	}
	st, herr := s.status(r.Context())
	if herr != nil {
		WriteError(w, herr)
		return
	}
	WriteJSON(w, http.StatusOK, st)
}
