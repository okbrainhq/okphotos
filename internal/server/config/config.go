// Package config is STATE/config.json (docs/STORAGE.md 4, docs/API.md 10): the storage root
// paths and the settings object, read at start, validated, and replaced atomically on every
// change. It also owns the rules for the local directories (STATE and CACHE on a local disk, not
// inside a storage root, roots distinct and non-nested), the default directories for Linux and
// macOS, and the `lock` file that allows one daemon per state directory.
//
// config.json is the authoritative copy of these values while the daemon runs (STORAGE.md 7.1);
// the catalog keeps a copy for backups, written by the packages that own the catalog.
package config

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"

	"okphotos/internal/cache"
)

// FileName is the name of the file under STATE.
const FileName = "config.json"

// Version is the format version of config.json.
const Version = 1

// Roles are the storage root roles in contract order.
var Roles = []string{"working", "picked", "backup", "previews"}

// Roots are the configured storage root paths; nil means unset.
type Roots struct {
	Working  *string `json:"working"`
	Picked   *string `json:"picked"`
	Backup   *string `json:"backup"`
	Previews *string `json:"previews,omitempty"`
}

// Get returns the path of a role ("" when unset or the role is unknown).
func (r Roots) Get(role string) string {
	var p *string
	switch role {
	case "working":
		p = r.Working
	case "picked":
		p = r.Picked
	case "backup":
		p = r.Backup
	case "previews":
		p = r.Previews
	}
	if p == nil {
		return ""
	}
	return *p
}

// Set sets the path of a role; "" unsets it.
func (r *Roots) Set(role, path string) {
	var v *string
	if path != "" {
		v = &path
	}
	switch role {
	case "working":
		r.Working = v
	case "picked":
		r.Picked = v
	case "backup":
		r.Backup = v
	case "previews":
		r.Previews = v
	}
}

// File is the content of config.json.
type File struct {
	Version  int      `json:"version"`
	Roots    Roots    `json:"roots"`
	Settings Settings `json:"settings"`
	TempDir  *string  `json:"temp_dir,omitempty"`
}

// Default returns the file a new state directory starts with: no roots, default settings.
func Default() File {
	return File{Version: Version, Settings: DefaultSettings()}
}

// clone returns a deep copy (pointers included), so callers can never change the stored file.
func (f File) clone() File {
	c := f
	cp := func(p *string) *string {
		if p == nil {
			return nil
		}
		v := *p
		return &v
	}
	c.Roots = Roots{Working: cp(f.Roots.Working), Picked: cp(f.Roots.Picked), Backup: cp(f.Roots.Backup), Previews: cp(f.Roots.Previews)}
	c.TempDir = cp(f.TempDir)
	if f.Settings.Backup.Schedule.IntervalMinutes != nil {
		v := *f.Settings.Backup.Schedule.IntervalMinutes
		c.Settings.Backup.Schedule.IntervalMinutes = &v
	}
	return c
}

// Validate checks the whole file against the local directories.
func (f File) Validate(stateDir, cacheDir string) error {
	if f.Version != Version {
		return &FieldError{Param: "version", Message: fmt.Sprintf("unsupported config.json version %d (this daemon reads %d)", f.Version, Version)}
	}
	if err := ValidateRoots(f.Roots, stateDir, cacheDir); err != nil {
		return err
	}
	if err := ValidateTempDirPath(f.TempDir, stateDir, cacheDir, f.Roots); err != nil {
		return err
	}
	return f.Settings.Validate()
}

// FieldError is a validation failure. Param is the dotted key (settings: "apply.policy") or the
// role (roots); Reason is set for roots (docs/API.md 8.1: not_absolute, overlap, inside_state).
type FieldError struct {
	Param   string
	Reason  string
	Message string
}

func (e *FieldError) Error() string { return e.Message }

// Store holds the current config.json of one state directory. It is safe for concurrent use.
type Store struct {
	path     string
	stateDir string
	cacheDir string

	mu  sync.Mutex
	cur File
}

// Open reads STATE/config.json, or writes the defaults when it does not exist. The file is
// decoded strictly: an unknown key, a wrong type or an invalid value stops the daemon with an
// error naming the file, so the owner's root paths are never silently replaced by defaults.
func Open(stateDir, cacheDir string) (*Store, error) {
	return openWithFreeSpace(stateDir, cacheDir, cache.FreeBytes)
}

func openWithFreeSpace(stateDir, cacheDir string, freeBytes func(string) (int64, error)) (*Store, error) {
	s := &Store{path: filepath.Join(stateDir, FileName), stateDir: stateDir, cacheDir: cacheDir}
	// Temporary files of a write that a crash interrupted; config.json itself is intact.
	if stale, _ := filepath.Glob(filepath.Join(stateDir, "."+FileName+".tmp-*")); len(stale) > 0 {
		for _, p := range stale {
			_ = os.Remove(p)
		}
	}
	raw, err := os.ReadFile(s.path)
	switch {
	case errors.Is(err, os.ErrNotExist):
		s.cur = Default()
		// Size the reserve once, on STATE (not CACHE). Never shrink a saved
		// reserve as imports consume space, even if it equals the old default.
		if free, err := freeBytes(stateDir); err == nil {
			s.cur.Settings.Cache.InboxMinFreeBytes = inboxReserve(free)
		}
		if err := writeFile(s.path, s.cur); err != nil {
			return nil, fmt.Errorf("cannot write %s: %w", s.path, err)
		}
		return s, nil
	case err != nil:
		return nil, fmt.Errorf("cannot read %s: %w", s.path, err)
	}
	f, err := decodeStrict(raw)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", s.path, err)
	}
	if err := f.Validate(stateDir, cacheDir); err != nil {
		var fe *FieldError
		if errors.As(err, &fe) && fe.Param != "" {
			return nil, fmt.Errorf("%s: %s: %s", s.path, fe.Param, fe.Message)
		}
		return nil, fmt.Errorf("%s: %w", s.path, err)
	}
	s.cur = f
	return s, nil
}

func decodeStrict(raw []byte) (File, error) {
	var f File
	dec := json.NewDecoder(bytes.NewReader(raw))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&f); err != nil {
		return File{}, fmt.Errorf("not a valid config file: %w", err)
	}
	if dec.More() {
		return File{}, errors.New("not a valid config file: trailing data")
	}
	return f, nil
}

// Path returns the path of config.json.
func (s *Store) Path() string { return s.path }

// StateDir and CacheDir return the directories the store validates against.
func (s *Store) StateDir() string { return s.stateDir }
func (s *Store) CacheDir() string { return s.cacheDir }

// Get returns a copy of the current file.
func (s *Store) Get() File {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.cur.clone()
}

// Update applies fn to a copy of the current file, validates the result, writes it atomically
// and makes it current. When fn or validation fails nothing changes and the error is returned
// (a *FieldError for a validation failure). Updates are serialised.
func (s *Store) Update(fn func(f *File) error) (File, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	next := s.cur.clone()
	if err := fn(&next); err != nil {
		return s.cur.clone(), err
	}
	next.Version = Version
	if err := next.Validate(s.stateDir, s.cacheDir); err != nil {
		return s.cur.clone(), err
	}
	if err := writeFile(s.path, next); err != nil {
		return s.cur.clone(), fmt.Errorf("cannot write %s: %w", s.path, err)
	}
	s.cur = next
	return next.clone(), nil
}

func writeFile(path string, f File) error {
	data, err := json.MarshalIndent(f, "", "  ")
	if err != nil {
		return err
	}
	return AtomicWrite(path, append(data, '\n'), 0o600)
}

// AtomicWrite replaces path with data so that a reader, or the file after a crash, sees either
// the old or the new content: a temporary file in the same directory, write, fsync, rename,
// then fsync of the directory.
func AtomicWrite(path string, data []byte, perm os.FileMode) error {
	dir := filepath.Dir(path)
	f, err := os.CreateTemp(dir, "."+filepath.Base(path)+".tmp-*")
	if err != nil {
		return err
	}
	tmp := f.Name()
	fail := func(err error) error {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Chmod(perm); err != nil {
		return fail(err)
	}
	if _, err := f.Write(data); err != nil {
		return fail(err)
	}
	if err := f.Sync(); err != nil {
		return fail(err)
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}
