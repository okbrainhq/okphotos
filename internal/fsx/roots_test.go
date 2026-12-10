package fsx

import (
	"bytes"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// EnvTestRoots names three scratch directories on the real mounts (PLAN 10, `make test-roots`).
const EnvTestRoots = "OKPHOTOS_TEST_ROOTS"

// testRoots creates an okphotos-test-<id>/ subfolder in each directory of EnvTestRoots, removed
// when the test ends, and initialises them as the working, picked and backup roots of a fresh
// library. It skips when the variable is not set.
func testRoots(t *testing.T) []*Dir {
	t.Helper()
	v := os.Getenv(EnvTestRoots)
	if v == "" {
		t.Skip(EnvTestRoots + " not set (opt-in: make test-roots)")
	}
	dirs := strings.Split(v, ",")
	if len(dirs) != 3 {
		t.Fatalf("%s needs three comma-separated directories, got %d", EnvTestRoots, len(dirs))
	}
	var id [4]byte
	rand.Read(id[:])
	lib := NewLibraryID()
	var out []*Dir
	paths := map[Role]RootPath{}
	for i, base := range dirs {
		base = strings.TrimSpace(base)
		if fi, err := os.Stat(base); err != nil || !fi.IsDir() {
			t.Fatalf("%s: not a directory (%v)", base, err)
		}
		sub := filepath.Join(base, "okphotos-test-"+hex.EncodeToString(id[:]))
		if err := os.Mkdir(sub, 0o755); err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() {
			if err := os.RemoveAll(sub); err != nil {
				t.Errorf("cleanup of %s: %v", sub, err)
			}
		})
		p, err := ParseRootPath(sub)
		if err != nil {
			t.Fatal(err)
		}
		paths[Roles[i]] = p
		cfg := Config{Path: p, LibraryID: lib, Role: Roles[i]}
		if _, err := InitRoot(cfg); err != nil {
			t.Fatal(err)
		}
		d, err := Open(cfg)
		if err != nil {
			t.Fatal(err)
		}
		out = append(out, d)
	}
	if err := CheckRoots(paths); err != nil {
		t.Fatalf("the three directories overlap: %v", err)
	}
	return out
}

func TestRootsProbe(t *testing.T) {
	for _, d := range testRoots(t) {
		res := d.Probe(ProbeOptions{})
		b, _ := json.MarshalIndent(res, "", "  ")
		t.Logf("%s probe:\n%s", d.Role(), b)
		if !res.OK {
			t.Errorf("%s: probe failed", d.Role())
		}
	}
}

func TestRootsFlows(t *testing.T) {
	roots := testRoots(t)
	working, picked := roots[0], roots[1]
	for _, d := range roots {
		if err := d.Online(); err != nil {
			t.Fatalf("%s: %v", d.Role(), err)
		}
	}
	const folder = "2026/2026-12 Test"
	b := data(5*BlockSize + 123)
	sha := sum(b)
	mtime := time.Date(2026, 12, 2, 9, 41, 7, 0, time.UTC)

	// store: mkdir, put (owned by op 1), verify by hash.
	if err := working.MkdirAll(folder); err != nil {
		t.Fatal(err)
	}
	rel := folder + "/L1000123.DNG"
	if err := working.PutPart(1, rel, bytes.NewReader(b), int64(len(b)), mtime); err != nil {
		t.Fatal(err)
	}
	if err := Verify(working, rel, VerifyHash, sha, int64(len(b))); err != nil {
		t.Fatal(err)
	}
	if _, got, err := working.Stat(rel); err != nil {
		t.Fatal(err)
	} else {
		t.Logf("mtime kept: %v", got.Equal(mtime))
	}
	// never overwrite, case folding included
	mustIs(t, working.Put(rel, bytes.NewReader(b), int64(len(b)), time.Time{}), ErrExists)
	mustIs(t, working.Put(folder+"/l1000123.dng", strings.NewReader("x"), 1, time.Time{}), ErrExists)

	// promote: fetch into a local copy, put on picked, verify, then release on working.
	var local bytes.Buffer
	if s, n, err := working.Fetch(rel, &local); err != nil || s != sha || n != int64(len(b)) {
		t.Fatal(err)
	}
	if err := picked.MkdirAll(folder); err != nil {
		t.Fatal(err)
	}
	if err := picked.PutPart(2, rel, bytes.NewReader(local.Bytes()), int64(local.Len()), mtime); err != nil {
		t.Fatal(err)
	}
	if err := Verify(picked, rel, VerifyHash, sha, int64(len(b))); err != nil {
		t.Fatal(err)
	}
	side := []byte(`{"format":"okphotos-sidecar","version":1}`)
	if err := picked.PutPart(2, rel+".okp", bytes.NewReader(side), int64(len(side)), time.Time{}); err != nil {
		t.Fatal(err)
	}
	if err := Verify(picked, rel, VerifySize, [32]byte{}, int64(len(b))); err != nil { // recheck
		t.Fatal(err)
	}
	if err := working.Remove(rel); err != nil {
		t.Fatal(err)
	}
	if _, _, err := working.Stat(rel); !errors.Is(err, ErrNotExist) {
		t.Fatal(err)
	}

	// move inside picked, then trash.
	if err := picked.Rename(rel, folder+"/renamed.DNG"); err != nil {
		t.Fatal(err)
	}
	tp := TrashPath(folder+"/renamed.DNG", time.Now())
	dir, _ := splitRel(tp)
	if err := picked.MkdirAll(dir); err != nil {
		t.Fatal(err)
	}
	if err := picked.Rename(folder+"/renamed.DNG", tp); err != nil {
		t.Fatal(err)
	}

	// Walk sees the sidecar (and not the trash).
	var walked []string
	if err := picked.Walk("", func(r string, _ int64, _ time.Time) error { walked = append(walked, r); return nil }); err != nil {
		t.Fatal(err)
	}
	if strings.Join(walked, ",") != rel+".okp" {
		t.Fatalf("walk: %v", walked)
	}

	// A leftover temp file is found by Walk and removed by its owner.
	if err := working.PutPart(3, folder+"/x.jpg", io.MultiReader(strings.NewReader("abc"), errReader{}), 10, time.Time{}); err == nil {
		t.Fatal("failing source accepted")
	}
	if err := working.RemovePart(3, folder+"/x.jpg"); err != nil {
		t.Fatal(err)
	}

	// Another library's view of the same directory is offline, and writes nothing.
	cfg := Config{Path: working.Path(), LibraryID: NewLibraryID(), Role: RoleWorking}
	foreign, _ := Open(cfg)
	mustIs(t, foreign.Put(folder+"/f.jpg", strings.NewReader("f"), 1, time.Time{}), ErrOffline)
	if foreign.State().Status != StatusForeign {
		t.Fatal(foreign.State())
	}
	if free, err := working.FreeSpace(); err == nil {
		t.Logf("free space hint: %d bytes", free)
	}
}
