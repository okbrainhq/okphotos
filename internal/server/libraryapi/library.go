package libraryapi

import (
	"context"
	"errors"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sync"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/sqlite"
)

// CatalogPath returns the catalog file of a state directory: STATE/catalog/okphotos.db
// (STORAGE.md 4).
func CatalogPath(stateDir string) string {
	return filepath.Join(stateDir, "catalog", "okphotos.db")
}

// ErrLibraryExists is returned by Create when a library already exists.
var ErrLibraryExists = errors.New("libraryapi: a library already exists")

var reLibraryID = regexp.MustCompile(`^[0-9a-f]{32}$`)

// Library holds the daemon's catalog and implements server.Library (the "library" member of
// GET /api/status and the no_library gate of docs/API.md 1.5).
//
// A library exists when the catalog file exists and carries a library_id (catalog setting
// "library_id"). The first PUT /api/storage/roots (C4) makes one with Create; a restore (B6/C4)
// swaps the file with Replace while the daemon runs. Requests use the catalog through Use, which
// Replace waits for, so the catalog is never closed under a running request.
type Library struct {
	path string
	opt  *catalog.Options

	// mu: Use holds it shared for the duration of the callback; Create, Replace and Close hold it
	// exclusively.
	mu  sync.RWMutex
	cat *catalog.Catalog
	id  string // library_id; "" = no library yet

	// state is read by Ready without taking mu, so the gate never waits behind a swap.
	state struct {
		sync.Mutex
		replacing bool
		closed    bool
	}

	hookMu     sync.Mutex
	statusHook StatusHook
}

// StatusHook completes the library status computed from the catalog with what other packages
// know: the roots and their state (C4, fsx), the plan's pending_ops and held_demotions (B4), the
// last backup (B6). It may overwrite any member; RunningJobs is filled in by the server.
type StatusHook func(ctx context.Context, c *catalog.Catalog, st *server.LibraryStatus) error

// OpenLibrary opens the catalog of a state directory when it exists (migrating it to the
// current schema). Without a catalog file nothing is created: the daemon then reports
// "library": null until Create. opt is passed to catalog.Open (nil for the defaults).
func OpenLibrary(stateDir string, opt *catalog.Options) (*Library, error) {
	l := &Library{path: CatalogPath(stateDir), opt: opt}
	if _, err := os.Stat(l.path); errors.Is(err, os.ErrNotExist) {
		return l, nil
	} else if err != nil {
		return nil, fmt.Errorf("catalog: %w", err)
	}
	if err := l.openLocked(); err != nil {
		return nil, err
	}
	return l, nil
}

// openLocked opens l.path and reads the library id. The caller holds mu (or owns l alone).
func (l *Library) openLocked() error {
	c, err := catalog.Open(l.path, l.opt)
	if err != nil {
		return fmt.Errorf("catalog %s: %w", l.path, err)
	}
	id, _, err := c.Setting(context.Background(), catalog.SettingLibraryID)
	if err != nil {
		c.Close()
		return fmt.Errorf("catalog %s: %w", l.path, err)
	}
	l.cat, l.id = c, id
	return nil
}

// Path is the catalog file.
func (l *Library) Path() string { return l.path }

// ID returns the library id, or "" when no library exists.
func (l *Library) ID() string {
	l.mu.RLock()
	defer l.mu.RUnlock()
	return l.id
}

// SetStatusHook installs the hook that completes GET /api/status (nil removes it).
func (l *Library) SetStatusHook(h StatusHook) {
	l.hookMu.Lock()
	l.statusHook = h
	l.hookMu.Unlock()
}

// Create makes the library: it creates (or opens) the catalog file and records libraryID (32
// lowercase hex characters, the id written into the root markers). ErrLibraryExists when a
// library already exists. Callers publish their own events.
func (l *Library) Create(ctx context.Context, libraryID string) error {
	if !reLibraryID.MatchString(libraryID) {
		return fmt.Errorf("libraryapi: library id %q is not 32 lowercase hex characters", libraryID)
	}
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.isClosed() {
		return errors.New("libraryapi: library is closed")
	}
	if l.id != "" {
		return ErrLibraryExists
	}
	if l.cat == nil {
		if err := l.openLocked(); err != nil {
			return err
		}
		if l.id != "" {
			return ErrLibraryExists
		}
	}
	if err := l.cat.SetSetting(ctx, catalog.SettingLibraryID, libraryID); err != nil {
		return err
	}
	l.id = libraryID
	return nil
}

// Replace swaps the catalog file while the daemon runs (restore, B6). From the call on, every
// endpoint that needs the catalog answers 503 unavailable; Replace waits for the requests that
// are using the catalog, closes it, calls swap (which replaces the file at Path, for example by
// renaming a verified snapshot over it), then opens the new file. If swap fails, the previous file
// is opened again and swap's error returned. If the new file cannot be opened, the error is
// returned and the daemon reports no library.
func (l *Library) Replace(ctx context.Context, swap func(path string) error) error {
	l.setReplacing(true)
	defer l.setReplacing(false)
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.isClosed() {
		return errors.New("libraryapi: library is closed")
	}
	if l.cat != nil {
		if err := l.cat.Close(); err != nil {
			return fmt.Errorf("catalog close: %w", err)
		}
		l.cat, l.id = nil, ""
	}
	swapErr := swap(l.path)
	if _, err := os.Stat(l.path); err != nil {
		if swapErr != nil {
			return swapErr
		}
		return fmt.Errorf("catalog after replace: %w", err)
	}
	if err := l.openLocked(); err != nil {
		if swapErr != nil {
			return errors.Join(swapErr, err)
		}
		return err
	}
	return swapErr
}

// Close closes the catalog (daemon shutdown). Later calls of Use fail with ErrNoLibrary.
func (l *Library) Close() error {
	l.state.Lock()
	l.state.closed = true
	l.state.Unlock()
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.cat == nil {
		return nil
	}
	err := l.cat.Close()
	l.cat, l.id = nil, ""
	return err
}

func (l *Library) isClosed() bool {
	l.state.Lock()
	defer l.state.Unlock()
	return l.state.closed
}

func (l *Library) setReplacing(v bool) {
	l.state.Lock()
	l.state.replacing = v
	l.state.Unlock()
}

// errSwapping is the gate's answer while Replace runs (docs/API.md 11: unavailable, "restore in
// progress"). One shared value, so Status can tell it from other errors; it is never modified.
var errSwapping = server.NewError(http.StatusServiceUnavailable, "unavailable", "the catalog is being replaced (restore in progress)")

func errReplacing() *server.HTTPError { return errSwapping }

// Ready implements server.Library: nil when the catalog can be used, server.ErrNoLibrary before
// a library exists, 503 unavailable while Replace runs.
func (l *Library) Ready() error {
	l.state.Lock()
	replacing, closed := l.state.replacing, l.state.closed
	l.state.Unlock()
	switch {
	case replacing:
		return errReplacing()
	case closed:
		return server.NewError(http.StatusServiceUnavailable, "unavailable", "the daemon is shutting down")
	}
	if !l.mu.TryRLock() {
		// Create or Replace holds the catalog for a moment.
		return errReplacing()
	}
	defer l.mu.RUnlock()
	if l.cat == nil || l.id == "" {
		return server.ErrNoLibrary
	}
	return nil
}

// Use runs fn with the catalog. It returns server.ErrNoLibrary when no library exists, and the
// 503 of Ready while a Replace is pending. The catalog stays open until fn returns; fn must not
// keep it.
func (l *Library) Use(fn func(c *catalog.Catalog) error) error {
	l.state.Lock()
	replacing := l.state.replacing
	l.state.Unlock()
	if replacing {
		return errReplacing()
	}
	l.mu.RLock()
	defer l.mu.RUnlock()
	if l.cat == nil || l.id == "" {
		return server.ErrNoLibrary
	}
	return fn(l.cat)
}

// Status implements server.Library: the "library" member of GET /api/status, or nil when no
// library exists.
//
// Computed here from the catalog: assets (not trashed), picked (not trashed, actual tier
// picked), trashed, inbox (actual tier inbox: count and bytes), pending_ops (non-terminal ops
// plus assets whose desired and actual state differ and that have no live operation, the plan
// rows of STORAGE.md 7.3), held_demotions (planned demotions while auto_demote is off), and
// last_backup_at (the newest backup in state ok). roots lists the three roles with the paths of
// the catalog copy of config.json and state "unset" or "offline" until the storage package
// reports the real state through the status hook.
func (l *Library) Status(ctx context.Context) (*server.LibraryStatus, error) {
	l.hookMu.Lock()
	hook := l.statusHook
	l.hookMu.Unlock()
	var st *server.LibraryStatus
	err := l.Use(func(c *catalog.Catalog) error {
		var err error
		if st, err = libraryStatus(ctx, c, l.id); err != nil {
			return err
		}
		if hook != nil {
			return hook(ctx, c, st)
		}
		return nil
	})
	if errors.Is(err, server.ErrNoLibrary) {
		return nil, nil
	}
	if errors.Is(err, errSwapping) {
		// A restore is running: report no library rather than failing GET /api/status.
		return nil, nil
	}
	return st, err
}

func libraryStatus(ctx context.Context, c *catalog.Catalog, id string) (*server.LibraryStatus, error) {
	st := &server.LibraryStatus{LibraryID: id, Schema: catalog.SchemaVersion()}
	settings, err := c.Settings(ctx)
	if err != nil {
		return nil, err
	}
	autoDemote := autoDemoteOf(settings[catalog.SettingConfig])
	var lastBackup string
	err = c.View(ctx, func(conn *sqlite.Conn) error {
		// Every count runs on an index. The plan rows are found through the pending bit of
		// assets.facet_key (bit 14, the highest: facet_key >= 16384 exactly when pending, see
		// the schema), which narrows them to the few assets that differ before the rows are
		// read. An asset with a live operation gets nothing new in the plan (STORAGE.md 7.4);
		// the operation counts instead: pending_ops = plan operations + live operations.
		var all int64
		err := conn.QueryRow(`SELECT
			(SELECT count(*) FROM assets),
			(SELECT count(*) FROM assets WHERE trashed = 1),
			(SELECT count(*) FROM assets WHERE tier = 'picked' AND trashed = 0),
			(SELECT count(*) FROM assets WHERE copy_of IS NULL AND tier = ''),
			(SELECT ifnull(sum(size), 0) FROM assets WHERE copy_of IS NULL AND tier = ''),
			(SELECT count(*) FROM assets a INDEXED BY assets_facets WHERE a.trashed IN (0, 1) AND a.stack_top IN (0, 1)
				AND a.facet_key >= 16384 AND a.sync_pending = 1 AND a.tier <> '' AND a.live_ops = 0)
			  + (SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked')),
			(SELECT count(*) FROM assets a INDEXED BY assets_facets WHERE a.trashed = 0 AND a.stack_top IN (0, 1)
				AND a.facet_key >= 16384 AND a.tier = 'picked' AND a.want_tier = 'working' AND a.live_ops = 0),
			(SELECT ifnull(max(at), '') FROM backups WHERE state = 'ok')`).
			Scan(&all, &st.Trashed, &st.Picked, &st.Inbox.Count, &st.Inbox.Bytes, &st.PendingOps, &st.HeldDemotions, &lastBackup)
		st.Assets = all - st.Trashed
		return err
	})
	if err != nil {
		return nil, err
	}
	if autoDemote {
		st.HeldDemotions = 0
	}
	if lastBackup != "" {
		if t, err := catalog.ParseTime(lastBackup); err == nil {
			st.LastBackupAt = &t
		}
	}
	for _, role := range []string{"working", "picked", "backup"} {
		rs := server.RootStatus{Role: role, State: "unset"}
		if p := settings["root."+role]; p != "" {
			p := p
			rs.Path, rs.State = &p, "offline"
		}
		st.Roots = append(st.Roots, rs)
	}
	return st, nil
}
