package config

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"

	"okphotos/internal/fsx"
	"syscall"
)

// DefaultStateDir is STATE when --state is not given (docs/STORAGE.md 4).
func DefaultStateDir() string {
	home, _ := os.UserHomeDir()
	if runtime.GOOS == "darwin" {
		return filepath.Join(home, "Library", "Application Support", "OKPhotos")
	}
	if x := os.Getenv("XDG_DATA_HOME"); filepath.IsAbs(x) {
		return filepath.Join(x, "okphotos")
	}
	return filepath.Join(home, ".local", "share", "okphotos")
}

// DefaultCacheDir is CACHE when --cache is not given (docs/STORAGE.md 4).
func DefaultCacheDir() string {
	home, _ := os.UserHomeDir()
	if runtime.GOOS == "darwin" {
		return filepath.Join(home, "Library", "Caches", "OKPhotos")
	}
	if x := os.Getenv("XDG_CACHE_HOME"); filepath.IsAbs(x) {
		return filepath.Join(x, "okphotos")
	}
	return filepath.Join(home, ".cache", "okphotos")
}

// PrepareDir creates a private directory (mode 0700) when needed and returns its absolute,
// symlink-free path.
func PrepareDir(p string) (string, error) {
	if p == "" {
		return "", errors.New("empty path")
	}
	abs, err := filepath.Abs(p)
	if err != nil {
		return "", err
	}
	if err := os.MkdirAll(abs, 0o700); err != nil {
		return "", err
	}
	real, err := filepath.EvalSymlinks(abs)
	if err != nil {
		return "", err
	}
	st, err := os.Stat(real)
	if err != nil {
		return "", err
	}
	if !st.IsDir() {
		return "", fmt.Errorf("%s is not a directory", real)
	}
	return real, nil
}

// ValidateDirs checks STATE and CACHE (both absolute, existing): different, neither inside the
// other, and both on a local disk (PLAN.md 6.2).
func ValidateDirs(stateDir, cacheDir string) error {
	if Nested(stateDir, cacheDir) {
		return fmt.Errorf("the state directory %s and the cache directory %s must be different and neither may contain the other", stateDir, cacheDir)
	}
	for _, d := range []struct{ name, path string }{{"state", stateDir}, {"cache", cacheDir}} {
		if err := CheckLocal(d.path); err != nil {
			return fmt.Errorf("the %s directory must be on a local disk: %w", d.name, err)
		}
	}
	return nil
}

// ValidateRoots checks the configured root paths (docs/API.md 8.1): each absolute and clean or an OKDisk URI,
// the three different and none inside another, none inside STATE or CACHE and neither of those
// inside a root. Existence, markers and writability are checked by the storage packages, which
// can see the mounts. The error is a *FieldError whose Param is the role and Reason one of
// not_absolute, overlap, inside_state.
func ValidateRoots(r Roots, stateDir, cacheDir string) error {
	for _, role := range Roles {
		p := r.Get(role)
		if p == "" {
			if role == "working" && r.Working != nil || role == "picked" && r.Picked != nil || role == "backup" && r.Backup != nil || role == "previews" && r.Previews != nil {
				return &FieldError{Param: role, Reason: "not_absolute", Message: "the " + role + " root path is empty"}
			}
			continue
		}
		if !fsx.ValidRootLocation(p) {
			return &FieldError{Param: role, Reason: "not_absolute", Message: "the " + role + " root must be a clean absolute path or an okdisk://host/Share URI: " + p}
		}
	}
	for i, a := range Roles {
		for _, b := range Roles[i+1:] {
			pa, pb := r.Get(a), r.Get(b)
			if pa != "" && pb != "" && Nested(pa, pb) {
				return &FieldError{Param: b, Reason: "overlap",
					Message: fmt.Sprintf("the %s root %s and the %s root %s must be different and neither may contain the other", a, pa, b, pb)}
			}
		}
	}
	for _, role := range Roles {
		p := r.Get(role)
		if p == "" {
			continue
		}
		for _, d := range []struct{ name, path string }{{"state", stateDir}, {"cache", cacheDir}} {
			if d.path != "" && Nested(p, d.path) {
				return &FieldError{Param: role, Reason: "inside_state",
					Message: fmt.Sprintf("the %s root %s and the %s directory %s must not contain each other", role, p, d.name, d.path)}
			}
		}
	}
	return nil
}

// Nested reports whether a and b are the same directory or one contains the other. Symlinks
// are resolved where the path exists (a root may be offline, then its path is compared as
// written). On macOS the comparison ignores case, as the default APFS volume does.
func Nested(a, b string) bool {
	if strings.HasPrefix(a, "okdisk://") || strings.HasPrefix(b, "okdisk://") {
		var x, y fsx.RootPath
		return x.UnmarshalText([]byte(a)) == nil && y.UnmarshalText([]byte(b)) == nil && (x.Contains(b) || y.Contains(a))
	}
	ca, cb := canonical(a), canonical(b)
	return within(ca, cb) || within(cb, ca)
}

func canonical(p string) string {
	if !filepath.IsAbs(p) {
		if abs, err := filepath.Abs(p); err == nil {
			p = abs
		}
	}
	p = filepath.Clean(p)
	if real, err := filepath.EvalSymlinks(p); err == nil {
		p = real
	} else {
		// Resolve the longest existing prefix so /link/missing compares like /target/missing.
		dir, rest := p, ""
		for dir != filepath.Dir(dir) {
			rest = filepath.Join(filepath.Base(dir), rest)
			dir = filepath.Dir(dir)
			if real, err := filepath.EvalSymlinks(dir); err == nil {
				p = filepath.Join(real, rest)
				break
			}
		}
	}
	if runtime.GOOS == "darwin" {
		p = strings.ToLower(p)
	}
	return p
}

// within reports whether p is base or below it.
func within(p, base string) bool {
	if p == base {
		return true
	}
	rel, err := filepath.Rel(base, p)
	return err == nil && rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator)) && !filepath.IsAbs(rel)
}

// ErrLocked is returned by Lock when another daemon holds the state directory.
var ErrLocked = errors.New("another okphotosd is already running on this state directory")

// StateLock is the flock on STATE/lock, held for the life of the daemon (docs/STORAGE.md 4).
type StateLock struct{ f *os.File }

// Lock takes the exclusive, non-blocking flock on STATE/lock. The lock is released by Release
// or when the process exits, however it exits.
func Lock(stateDir string) (*StateLock, error) {
	f, err := os.OpenFile(filepath.Join(stateDir, "lock"), os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		f.Close()
		if errors.Is(err, syscall.EWOULDBLOCK) || errors.Is(err, syscall.EAGAIN) {
			return nil, fmt.Errorf("%w (%s)", ErrLocked, stateDir)
		}
		return nil, fmt.Errorf("cannot lock %s: %w", stateDir, err)
	}
	// The pid is informational only (for the owner); the flock is the lock.
	_ = f.Truncate(0)
	_, _ = f.WriteAt([]byte(fmt.Sprintf("%d\n", os.Getpid())), 0)
	return &StateLock{f: f}, nil
}

// Release drops the lock.
func (l *StateLock) Release() error {
	if l == nil || l.f == nil {
		return nil
	}
	err := l.f.Close()
	l.f = nil
	return err
}
