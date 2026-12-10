package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// One daemon per state directory: the second lock on the same directory is refused, and the
// directory becomes available again when the first holder goes away.
func TestLockState(t *testing.T) {
	dir := t.TempDir()
	first, err := lockState(dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := lockState(dir); err == nil || !strings.Contains(err.Error(), "already running") {
		t.Fatalf("second lock: %v", err)
	}
	other, err := lockState(t.TempDir())
	if err != nil {
		t.Fatalf("a different state directory must lock independently: %v", err)
	}
	other.Close()
	first.Close()
	again, err := lockState(dir)
	if err != nil {
		t.Fatalf("lock after release: %v", err)
	}
	again.Close()
}

func TestPrepareDir(t *testing.T) {
	base := t.TempDir()
	got, err := prepareDir(filepath.Join(base, "a", "b"))
	if err != nil {
		t.Fatal(err)
	}
	if !filepath.IsAbs(got) {
		t.Fatalf("not absolute: %s", got)
	}
	st, err := os.Stat(got)
	if err != nil || !st.IsDir() {
		t.Fatalf("not a directory: %v", err)
	}
	if st.Mode().Perm()&0o077 != 0 {
		t.Fatalf("directory is not private: %v", st.Mode().Perm())
	}
}

func TestDefaultDirs(t *testing.T) {
	for _, d := range []string{defaultStateDir(), defaultCacheDir()} {
		if !filepath.IsAbs(d) || !strings.Contains(strings.ToLower(d), "okphotos") {
			t.Errorf("unexpected default directory %q", d)
		}
	}
	if defaultStateDir() == defaultCacheDir() {
		t.Error("state and cache defaults must differ")
	}
}
