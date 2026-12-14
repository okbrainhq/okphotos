package config

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

// Environment variables respected by okphotosd when the corresponding CLI flags are omitted.
const (
	EnvStateDir = "OKPHOTOS_STATE"
	EnvCacheDir = "OKPHOTOS_CACHE"
	EnvTempDir  = "OKPHOTOS_TEMP"
)

// DefaultTempDir is the default runtime temporary directory when neither --temp, OKPHOTOS_TEMP,
// nor config.json temp_dir is set.
func DefaultTempDir(cacheDir string) string {
	return filepath.Join(cacheDir, "tmp")
}

// protectedStateSubdirs and protectedCacheSubdirs are managed data subdirectories under STATE
// and CACHE that must not be chosen as the temporary runtime directory.
var (
	protectedStateSubdirs = []string{"catalog", "jobs", "inbox", "snapshots"}
	protectedCacheSubdirs = []string{"thumbs", "previews", "embedded", "originals", "proxies"}
)

// ValidateTempDirPath validates the lexical and containment rules of a configured temp var
// directory (nil means unset / use default). Existence, local-disk and writability checks are
// performed by CheckTempDir.
func ValidateTempDirPath(tempDir *string, stateDir, cacheDir string, roots Roots) error {
	if tempDir == nil {
		return nil
	}
	p := *tempDir
	if p == "" {
		return &FieldError{Param: "temp_dir", Reason: "not_absolute", Message: "temp_dir must be a clean absolute local path or null"}
	}
	if strings.HasPrefix(p, "okdisk://") || strings.ContainsRune(p, 0) || !filepath.IsAbs(p) || filepath.Clean(p) != p {
		return &FieldError{Param: "temp_dir", Reason: "not_absolute", Message: "temp_dir must be a clean absolute local path: " + p}
	}
	cp := canonical(p)
	for _, d := range []struct{ name, path string }{{"state", stateDir}, {"cache", cacheDir}} {
		if d.path == "" {
			continue
		}
		cd := canonical(d.path)
		if within(cd, cp) {
			return &FieldError{Param: "temp_dir", Reason: "inside_state",
				Message: fmt.Sprintf("temp_dir %s must not equal or contain the %s directory %s", p, d.name, d.path)}
		}
	}
	if stateDir != "" {
		for _, sub := range protectedStateSubdirs {
			if Nested(p, filepath.Join(stateDir, sub)) {
				return &FieldError{Param: "temp_dir", Reason: "inside_state",
					Message: fmt.Sprintf("temp_dir %s must not overlap STATE/%s", p, sub)}
			}
		}
	}
	if cacheDir != "" {
		for _, sub := range protectedCacheSubdirs {
			if Nested(p, filepath.Join(cacheDir, sub)) {
				return &FieldError{Param: "temp_dir", Reason: "inside_state",
					Message: fmt.Sprintf("temp_dir %s must not overlap CACHE/%s", p, sub)}
			}
		}
	}
	for _, role := range Roles {
		rp := roots.Get(role)
		if rp != "" && Nested(p, rp) {
			return &FieldError{Param: "temp_dir", Reason: "overlap",
				Message: fmt.Sprintf("temp_dir %s must not overlap the %s storage root %s", p, role, rp)}
		}
	}
	return nil
}

// CheckTempDir verifies that p is an existing, local-disk, writable directory. It writes and
// immediately removes a zero-byte probe file so ACLs and read-only mounts are caught accurately.
func CheckTempDir(p string) error {
	if p == "" {
		return errors.New("empty path")
	}
	st, err := os.Stat(p)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("%s does not exist", p)
		}
		return fmt.Errorf("cannot access %s: %w", p, err)
	}
	if !st.IsDir() {
		return fmt.Errorf("%s is not a directory", p)
	}
	if err := CheckLocal(p); err != nil {
		return fmt.Errorf("temp directory must be on a local disk: %w", err)
	}
	f, err := os.CreateTemp(p, ".tmp-check-*")
	if err != nil {
		return fmt.Errorf("%s is not writable: %w", p, err)
	}
	name := f.Name()
	_ = f.Close()
	_ = os.Remove(name)
	return nil
}
