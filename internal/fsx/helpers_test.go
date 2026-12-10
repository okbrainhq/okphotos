package fsx

import (
	"bytes"
	"crypto/sha256"
	"errors"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"testing"
	"time"
)

var testLib = "0123456789abcdef0123456789abcdef"

// testConfig is a config over a fresh scratch directory with short timeouts.
func testConfig(t *testing.T) Config {
	t.Helper()
	p, err := ParseRootPath(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	return Config{Path: p, LibraryID: testLib, Role: RoleWorking, StallTimeout: 2 * time.Second, MarkerTTL: 5 * time.Second}
}

// newRoot initialises a marker in a scratch directory and opens it.
func newRoot(t *testing.T, mut ...func(*Config)) *Dir {
	t.Helper()
	cfg := testConfig(t)
	for _, m := range mut {
		m(&cfg)
	}
	if _, err := InitRoot(cfg); err != nil {
		t.Fatal(err)
	}
	d, err := Open(cfg)
	if err != nil {
		t.Fatal(err)
	}
	return d
}

// newFaulty is newRoot with a fault plan.
func newFaulty(t *testing.T, plan FaultPlan, mut ...func(*Config)) *Faulty {
	t.Helper()
	cfg := testConfig(t)
	for _, m := range mut {
		m(&cfg)
	}
	if _, err := InitRoot(cfg); err != nil {
		t.Fatal(err)
	}
	f, err := NewFaulty(cfg, plan)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(f.Release)
	return f
}

// tree lists everything under dir: rel → size (-1 for directories).
func tree(t *testing.T, dir string) map[string]int64 {
	t.Helper()
	out := map[string]int64{}
	err := filepath.WalkDir(dir, func(p string, e fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if p == dir {
			return nil
		}
		rel, _ := filepath.Rel(dir, p)
		if e.IsDir() {
			out[rel] = -1
			return nil
		}
		fi, err := e.Info()
		if err != nil {
			return err
		}
		out[rel] = fi.Size()
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	return out
}

func treeString(m map[string]int64) string {
	keys := make([]string, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	return strings.Join(keys, "\n")
}

func sameTree(t *testing.T, before, after map[string]int64) {
	t.Helper()
	if len(before) != len(after) {
		t.Fatalf("tree changed:\nbefore:\n%s\nafter:\n%s", treeString(before), treeString(after))
	}
	for k, v := range before {
		if after[k] != v {
			t.Fatalf("tree changed at %s:\nbefore:\n%s\nafter:\n%s", k, treeString(before), treeString(after))
		}
	}
}

func data(n int) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = byte(i*7 + i/251)
	}
	return b
}

func put(t *testing.T, r Root, rel string, b []byte) {
	t.Helper()
	if err := r.Put(rel, bytes.NewReader(b), int64(len(b)), time.Time{}); err != nil {
		t.Fatalf("Put %s: %v", rel, err)
	}
}

func mustIs(t *testing.T, err, target error) {
	t.Helper()
	if !errors.Is(err, target) {
		t.Fatalf("got %v, want %v", err, target)
	}
}

func scratch(d *Dir, rel string) string { return d.abs(rel) }

func exists(p string) bool { _, err := os.Lstat(p); return err == nil }

func sum(b []byte) [32]byte { return sha256.Sum256(b) }

// partsIn lists the temp files under dir.
func partsIn(t *testing.T, dir string) []string {
	var out []string
	for rel := range tree(t, dir) {
		if IsPartName(filepath.ToSlash(rel)) {
			out = append(out, rel)
		}
	}
	return out
}

// waitFor polls cond for up to d.
func waitFor(t *testing.T, d time.Duration, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(d)
	for !cond() {
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s", what)
		}
		time.Sleep(5 * time.Millisecond)
	}
}
