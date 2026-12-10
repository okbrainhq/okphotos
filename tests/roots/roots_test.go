// Package roots is the real-mount suite of `make test-roots` (PLAN 6.4, 10 and 13; WP-E1).
// It checks the rules of PLAN 2.2 and 6.4 on three directories the owner names on the real
// mounts (working, picked, backup), then runs the storage and backup scenario there: store,
// promote, demote, move, sidecar, trash, empty trash, backup, restore, and a few SIGKILLs with
// a restart.
//
// The directories come from OKPHOTOS_TEST_ROOTS=working,picked,backup. The harness
// (tests/harness, `make test-roots`) gives each test run a fresh okphotos-test-<id>/ subfolder
// of each directory and removes it afterwards; these tests work only below it, each in a
// subfolder of its own. Without the variable every test skips. STATE and CACHE stay local
// (under TMPDIR, which the harness points at its scratch directory under ~/data).
//
// Each rule is reported as one line that the harness collects into its table:
//
//	ROOTS-RULE|<role>|<rule>|PASS|FAIL|INFO|<detail>
//
// PASS and FAIL are rules OKPhotos depends on (a FAIL also fails the test); INFO lines record
// how the mount behaves where the design does not depend on it (PLAN 2.2: mtime, case folding,
// free space, rename across roots).
package roots_test

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	mrand "math/rand/v2"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
	"okphotos/tests/gatelib"
)

// EnvTestRoots is the variable of PLAN 10.
const EnvTestRoots = "OKPHOTOS_TEST_ROOTS"

// stall is the production watchdog time (fsx.DefaultStallTimeout): on a real mount the 2 s of
// the scratch-directory tests could mark a slow but healthy root stalled.
const stall = fsx.DefaultStallTimeout

func TestMain(m *testing.M) {
	storagetest.Main() // the crash cases re-run this binary as the storage worker
	dir, err := os.MkdirTemp("", "okphotos-roots-home-")
	if err != nil {
		panic(err)
	}
	os.Setenv("HOME", dir)
	os.Setenv("XDG_DATA_HOME", filepath.Join(dir, "data"))
	os.Setenv("XDG_CACHE_HOME", filepath.Join(dir, "cache"))
	code := m.Run()
	os.RemoveAll(dir)
	os.Exit(code)
}

var roles = []fsx.Role{fsx.RoleWorking, fsx.RolePicked, fsx.RoleBackup}

// bases returns the three directories (working, picked, backup), or skips.
func bases(t *testing.T) map[fsx.Role]string {
	t.Helper()
	v := os.Getenv(EnvTestRoots)
	if v == "" {
		t.Skip(EnvTestRoots + " not set (opt-in: make test-roots)")
	}
	parts := strings.Split(v, ",")
	if len(parts) != 3 {
		t.Fatalf("%s needs three comma-separated directories (working,picked,backup), got %d", EnvTestRoots, len(parts))
	}
	out := map[fsx.Role]string{}
	for i, p := range parts {
		p = strings.TrimSpace(p)
		if fi, err := os.Stat(p); err != nil || !fi.IsDir() {
			t.Fatalf("%s: not a directory (%v)", p, err)
		}
		out[roles[i]] = p
	}
	return out
}

// subdirs makes a fresh subfolder named name-<random> in each of the three directories,
// removed when the test ends, and returns them by role.
func subdirs(t *testing.T, name string) map[fsx.Role]string {
	t.Helper()
	var tok [4]byte
	rand.Read(tok[:])
	out := map[fsx.Role]string{}
	for role, base := range bases(t) {
		d := filepath.Join(base, name+"-"+hex.EncodeToString(tok[:]))
		if err := os.Mkdir(d, 0o755); err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() {
			if err := os.RemoveAll(d); err != nil {
				t.Errorf("cleanup of %s: %v", d, err)
			}
		})
		out[role] = d
	}
	return out
}

func report(t *testing.T, role, rule, status, format string, args ...any) {
	t.Helper()
	detail := strings.ReplaceAll(fmt.Sprintf(format, args...), "\n", " ")
	t.Logf("ROOTS-RULE|%s|%s|%s|%s", role, rule, status, detail)
	if status == "FAIL" {
		t.Errorf("%s: %s: %s", role, rule, detail)
	}
}

func rootPath(t *testing.T, dir string) fsx.RootPath {
	t.Helper()
	var p fsx.RootPath
	if err := p.UnmarshalText([]byte(dir)); err != nil {
		t.Fatal(err)
	}
	return p
}

func sha(b []byte) [32]byte { return sha256.Sum256(b) }

func data(seed uint64, n int) []byte {
	r := mrand.New(mrand.NewPCG(seed, 99))
	b := make([]byte, n)
	for i := range b {
		b[i] = byte(r.Uint32())
	}
	return b
}

// latencies records how long every root call took: what the watchdog sees.
type latencies struct {
	mu  sync.Mutex
	max map[string]time.Duration
}

func (l *latencies) time(method string, fn func() error) error {
	t0 := time.Now()
	err := fn()
	d := time.Since(t0)
	l.mu.Lock()
	if d > l.max[method] {
		l.max[method] = d
	}
	l.mu.Unlock()
	return err
}

// gapReader hands out its bytes and records the longest time between two reads. fsx.Put reads
// one block, writes it, reads the next: the gap is the time one block write takes, which is
// the "time without progress" the watchdog measures.
type gapReader struct {
	r       io.Reader
	last    time.Time
	maxGap  time.Duration
	reads   int
	blockAt int           // block on this read (1-based), until release is closed
	release chan struct{} // nil: never block
	blocked chan struct{}
}

func (g *gapReader) Read(p []byte) (int, error) {
	now := time.Now()
	if !g.last.IsZero() && now.Sub(g.last) > g.maxGap {
		g.maxGap = now.Sub(g.last)
	}
	g.reads++
	if g.release != nil && g.reads == g.blockAt {
		close(g.blocked)
		<-g.release
		now = time.Now()
	}
	g.last = now
	return g.r.Read(p)
}

// TestRootsRules checks, on each of the three directories, the rules of PLAN 2.2 and 6.4 that
// OKPhotos depends on, and records what the mount does where it does not depend on it.
func TestRootsRules(t *testing.T) {
	dirs := subdirs(t, "rules")
	lib := fsx.NewLibraryID()
	for _, role := range roles {
		role := role
		t.Run(string(role), func(t *testing.T) {
			rulesOn(t, role, dirs[role], lib)
		})
	}
	// Rename between two roots: OKPhotos never does it (copy → verify → delete instead); this
	// records what the mounts would do.
	for _, pair := range [][2]fsx.Role{{fsx.RoleWorking, fsx.RolePicked}, {fsx.RoleWorking, fsx.RoleBackup}} {
		a := filepath.Join(dirs[pair[0]], "cross.bin")
		b := filepath.Join(dirs[pair[1]], "cross.bin")
		if err := os.WriteFile(a, []byte("cross"), 0o644); err != nil {
			t.Fatal(err)
		}
		err := os.Rename(a, b)
		switch {
		case errors.Is(err, syscall.EXDEV):
			report(t, "all", "rename across roots ("+string(pair[0])+" → "+string(pair[1])+")", "INFO", "refused with EXDEV: separate file systems (fsx never renames across roots)")
		case err == nil:
			report(t, "all", "rename across roots ("+string(pair[0])+" → "+string(pair[1])+")", "INFO", "allowed: same file system (fsx never renames across roots anyway)")
			os.Remove(b)
		default:
			report(t, "all", "rename across roots ("+string(pair[0])+" → "+string(pair[1])+")", "INFO", "failed: %v (fsx never renames across roots)", err)
		}
		os.Remove(a)
	}
}

func rulesOn(t *testing.T, role fsx.Role, dir, lib string) {
	r := string(role)
	cfg := fsx.Config{Path: rootPath(t, dir), LibraryID: lib, Role: role, StallTimeout: stall}
	lat := &latencies{max: map[string]time.Duration{}}

	// marker: InitRoot writes it; Online sees it; without it nothing is written (I8).
	if err := lat.time("init", func() error { _, err := fsx.InitRoot(cfg); return err }); err != nil {
		report(t, r, "marker", "FAIL", "InitRoot: %v", err)
		return
	}
	d, err := fsx.Open(cfg)
	if err != nil {
		t.Fatal(err)
	}
	if err := lat.time("online", d.Online); err != nil {
		report(t, r, "marker", "FAIL", "Online after InitRoot: %v", err)
		return
	}
	marker := filepath.Join(dir, filepath.FromSlash(fsx.MarkerRel))
	mb, err := os.ReadFile(marker)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(marker); err != nil {
		t.Fatal(err)
	}
	before, _ := os.ReadDir(dir)
	perr := d.Put("x/offline.bin", strings.NewReader("x"), 1, time.Time{})
	merr := d.MkdirAll("y")
	after, _ := os.ReadDir(dir)
	if errors.Is(perr, fsx.ErrOffline) && errors.Is(merr, fsx.ErrOffline) && len(before) == len(after) {
		report(t, r, "marker missing blocks writes (I8)", "PASS", "Put and MkdirAll refused with root offline; nothing created")
	} else {
		report(t, r, "marker missing blocks writes (I8)", "FAIL", "Put: %v, MkdirAll: %v, entries %d → %d", perr, merr, len(before), len(after))
	}
	if err := os.WriteFile(marker, mb, 0o644); err != nil {
		t.Fatal(err)
	}
	d, _ = fsx.Open(cfg) // a fresh view: no cached offline state
	if err := d.Online(); err != nil {
		t.Fatalf("the marker came back but the root is not online: %v", err)
	}
	if err := d.MkdirAll("rules"); err != nil {
		t.Fatal(err)
	}
	raw := filepath.Join(dir, "raw")
	if err := os.Mkdir(raw, 0o755); err != nil {
		t.Fatal(err)
	}

	// put-atomic: while a Put is half way, the final name does not exist; afterwards the whole
	// file is there and reads back with its hash. 16 MiB in 1 MiB blocks.
	big := data(1, 16<<20+123)
	g := &gapReader{r: bytes.NewReader(big), blockAt: 3, release: make(chan struct{}), blocked: make(chan struct{})}
	done := make(chan error, 1)
	go func() { done <- d.Put("rules/big.bin", g, int64(len(big)), time.Time{}) }()
	select {
	case <-g.blocked:
	case err := <-done:
		t.Fatalf("Put ended before it was half way: %v", err)
	}
	_, _, serr := d.Stat("rules/big.bin")
	ents, _ := os.ReadDir(filepath.Join(dir, "rules"))
	var names []string
	parts := 0
	for _, e := range ents {
		names = append(names, e.Name())
		if fsx.IsPartName("rules/" + e.Name()) {
			parts++
		}
	}
	close(g.release)
	putErr := <-done
	switch {
	case putErr != nil:
		report(t, r, "write is invisible until complete", "FAIL", "Put: %v", putErr)
	case !errors.Is(serr, fsx.ErrNotExist) || parts != 1:
		report(t, r, "write is invisible until complete", "FAIL", "half way: Stat(final) = %v, directory holds %v", serr, names)
	default:
		sum, n, err := d.Fetch("rules/big.bin", io.Discard)
		if err != nil || n != int64(len(big)) || sum != sha(big) {
			report(t, r, "write is invisible until complete", "FAIL", "read back %d bytes (%v), hash equal %v", n, err, sum == sha(big))
		} else {
			report(t, r, "write is invisible until complete", "PASS", "half way only the temp file %q exists; after rename %d bytes read back with the same SHA-256", names[0], n)
		}
	}

	// throughput and the watchdog: a second 16 MiB Put and Fetch, timed, with the longest
	// time between two blocks.
	g2 := &gapReader{r: bytes.NewReader(big)}
	var wDur, rDur time.Duration
	err = lat.time("put", func() error {
		t := time.Now()
		err := d.Put("rules/big2.bin", g2, int64(len(big)), time.Time{})
		wDur = time.Since(t)
		return err
	})
	if err == nil {
		err = lat.time("fetch", func() error {
			t := time.Now()
			_, _, err := d.Fetch("rules/big2.bin", io.Discard)
			rDur = time.Since(t)
			return err
		})
	}
	if err != nil {
		report(t, r, "throughput", "FAIL", "%v", err)
	} else {
		mb := float64(len(big)) / 1e6
		report(t, r, "throughput", "INFO", "16 MiB put %.1f MB/s, fetch %.1f MB/s (fetch may be served by the mount's cache)", mb/wDur.Seconds(), mb/rDur.Seconds())
	}

	// write then rename: raw files written under a temp name, fsynced, closed and renamed are
	// complete under the final name on the very next open, 20 times.
	bad := 0
	var syncMax, dirSync time.Duration
	var dirSyncErr error
	for i := 0; i < 20; i++ {
		b := data(uint64(100+i), 200<<10+i)
		tmp, fin := filepath.Join(raw, fmt.Sprintf(".v%d.tmp", i)), filepath.Join(raw, fmt.Sprintf("v%d.bin", i))
		f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
		if err != nil {
			t.Fatal(err)
		}
		f.Write(b)
		s0 := time.Now()
		serr := f.Sync()
		if d := time.Since(s0); d > syncMax {
			syncMax = d
		}
		cerr := f.Close()
		if serr != nil || cerr != nil {
			report(t, r, "fsync and close report errors", "FAIL", "fsync %v, close %v", serr, cerr)
			bad++
			continue
		}
		if err := os.Rename(tmp, fin); err != nil {
			t.Fatal(err)
		}
		got, err := os.ReadFile(fin)
		if err != nil || !bytes.Equal(got, b) {
			bad++
		}
		if _, err := os.Stat(tmp); err == nil {
			bad++
		}
	}
	if df, err := os.Open(raw); err == nil {
		s0 := time.Now()
		dirSyncErr = df.Sync()
		dirSync = time.Since(s0)
		df.Close()
	}
	if bad == 0 {
		report(t, r, "write, fsync, close, rename, read back", "PASS", "20 of 20 files complete under the final name at once; slowest fsync %v", syncMax.Round(time.Microsecond))
	} else {
		report(t, r, "write, fsync, close, rename, read back", "FAIL", "%d of 20 files missing, incomplete or with the temp name left", bad)
	}
	if dirSyncErr != nil {
		report(t, r, "fsync of a directory", "INFO", "refused: %v (fsx does not need it)", dirSyncErr)
	} else {
		report(t, r, "fsync of a directory", "INFO", "accepted in %v", dirSync.Round(time.Microsecond))
	}

	// O_EXCL: the temp file of a Put is created exclusively.
	ex := filepath.Join(raw, "excl.bin")
	f, err := os.OpenFile(ex, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
	if err == nil {
		f.Close()
		_, err2 := os.OpenFile(ex, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
		if errors.Is(err2, os.ErrExist) {
			report(t, r, "exclusive create (O_EXCL)", "PASS", "a second exclusive create is refused with EEXIST")
		} else {
			report(t, r, "exclusive create (O_EXCL)", "FAIL", "a second exclusive create returned %v", err2)
		}
	} else {
		report(t, r, "exclusive create (O_EXCL)", "FAIL", "%v", err)
	}

	// rename inside the root: never over an existing name; the old name is gone after.
	small := []byte("small file for the rename rules")
	must := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	must(lat.time("put", func() error { return d.Put("rules/a.bin", bytes.NewReader(small), int64(len(small)), time.Time{}) }))
	must(lat.time("put", func() error { return d.Put("rules/b.bin", bytes.NewReader(small[:5]), 5, time.Time{}) }))
	rerr := lat.time("rename", func() error { return d.Rename("rules/a.bin", "rules/b.bin") })
	na, _, _ := d.Stat("rules/a.bin")
	nb, _, _ := d.Stat("rules/b.bin")
	if errors.Is(rerr, fsx.ErrExists) && na == int64(len(small)) && nb == 5 {
		report(t, r, "rename never replaces", "PASS", "rename onto an existing name refused with ErrExists; both files unchanged")
	} else {
		report(t, r, "rename never replaces", "FAIL", "rename onto an existing name: %v; sizes %d and %d", rerr, na, nb)
	}
	rerr = lat.time("rename", func() error { return d.Rename("rules/a.bin", "rules/c.bin") })
	_, _, oldErr := d.Stat("rules/a.bin")
	nc, _, newErr := d.Stat("rules/c.bin")
	if rerr == nil && errors.Is(oldErr, fsx.ErrNotExist) && newErr == nil && nc == int64(len(small)) {
		report(t, r, "rename inside the root", "PASS", "the new name has the file, the old name is gone")
	} else {
		report(t, r, "rename inside the root", "FAIL", "rename %v; old name %v; new name %v (%d bytes)", rerr, oldErr, newErr, nc)
	}

	// case: the mount may fold case; fsx treats names that differ only by case as one.
	os.WriteFile(filepath.Join(raw, "CaseProbe.bin"), []byte("c"), 0o644)
	if _, err := os.Stat(filepath.Join(raw, "caseprobe.bin")); err == nil {
		report(t, r, "case sensitivity", "INFO", "case-insensitive: CaseProbe.bin is found as caseprobe.bin")
	} else {
		report(t, r, "case sensitivity", "INFO", "case-sensitive")
	}
	cerr := d.Put("rules/C.BIN", strings.NewReader("x"), 1, time.Time{})
	if errors.Is(cerr, fsx.ErrExists) {
		report(t, r, "names differing only by case collide", "PASS", "Put of rules/C.BIN beside rules/c.bin refused with ErrExists")
	} else {
		report(t, r, "names differing only by case collide", "FAIL", "Put of rules/C.BIN beside rules/c.bin: %v", cerr)
	}

	// mtime: set best effort, nothing depends on it.
	mt := time.Date(2026, 12, 2, 9, 41, 7, 123456789, time.UTC)
	must(d.Put("rules/m.bin", strings.NewReader("m"), 1, mt))
	_, got, err := d.Stat("rules/m.bin")
	switch {
	case err != nil:
		report(t, r, "mtime", "INFO", "stat: %v", err)
	case got.Equal(mt):
		report(t, r, "mtime", "INFO", "kept to the nanosecond")
	case got.Truncate(time.Microsecond).Equal(mt.Truncate(time.Microsecond)):
		report(t, r, "mtime", "INFO", "kept to the microsecond")
	case got.Truncate(time.Second).Equal(mt.Truncate(time.Second)):
		report(t, r, "mtime", "INFO", "kept to the second")
	case got.Sub(mt).Abs() <= 2*time.Second:
		report(t, r, "mtime", "INFO", "kept to 2 s (%v)", got.Sub(mt))
	default:
		report(t, r, "mtime", "INFO", "not kept: set %v, read %v (capture time is best effort; nothing depends on it)", mt, got)
	}

	// a failed write leaves nothing under the final name, and its temp file is removed.
	ferr := d.PutPart(7, "rules/fail.bin", io.MultiReader(bytes.NewReader(big[:3<<20]), failReader{}), int64(len(big)), time.Time{})
	_, _, fe := d.Stat("rules/fail.bin")
	rp := d.RemovePart(7, "rules/fail.bin")
	left := 0
	ents, _ = os.ReadDir(filepath.Join(dir, "rules"))
	for _, e := range ents {
		if strings.Contains(e.Name(), "fail.bin") {
			left++
		}
	}
	if ferr != nil && errors.Is(fe, fsx.ErrNotExist) && rp == nil && left == 0 {
		report(t, r, "a failed write leaves nothing", "PASS", "source failed after 3 MiB: no final file, no temp file")
	} else {
		report(t, r, "a failed write leaves nothing", "FAIL", "Put %v; final %v; RemovePart %v; %d names left", ferr, fe, rp, left)
	}

	// remove.
	rmErr := lat.time("remove", func() error { return d.Remove("rules/c.bin") })
	_, _, gone := d.Stat("rules/c.bin")
	if rmErr == nil && errors.Is(gone, fsx.ErrNotExist) {
		report(t, r, "remove", "PASS", "the file is gone")
	} else {
		report(t, r, "remove", "FAIL", "Remove %v; Stat after %v", rmErr, gone)
	}

	// free space: a hint only.
	var free int64
	ferr = lat.time("statfs", func() error { var err error; free, err = d.FreeSpace(); return err })
	if ferr != nil {
		report(t, r, "free space", "INFO", "not reported: %v (shown as a hint only)", ferr)
	} else {
		report(t, r, "free space", "INFO", "%.1f GB reported free (a hint only; a full mount is handled as a retryable ENOSPC)", float64(free)/1e9)
	}

	// what the watchdog sees.
	var methods []string
	for m, v := range lat.max {
		methods = append(methods, fmt.Sprintf("%s %v", m, v.Round(100*time.Microsecond)))
	}
	sort.Strings(methods)
	st := d.State()
	if st.Status == fsx.StatusOnline && g2.maxGap < stall/2 {
		report(t, r, "watchdog", "PASS", "longest time between two 1 MiB blocks %v (the watchdog trips at %v without progress); slowest calls: %s; root %s",
			g2.maxGap.Round(time.Microsecond), stall, strings.Join(methods, ", "), st.Status)
	} else {
		report(t, r, "watchdog", "FAIL", "longest time between two 1 MiB blocks %v against a watchdog of %v; root %s (%s)",
			g2.maxGap.Round(time.Microsecond), stall, st.Status, st.Reason)
	}
}

type failReader struct{}

func (failReader) Read([]byte) (int, error) { return 0, errors.New("test: the source failed") }

// layoutOn makes a scratch library whose three roots are fresh subfolders on the real mounts
// and whose STATE and CACHE are local.
func layoutOn(t *testing.T, name string) storagetest.Layout {
	t.Helper()
	dirs := subdirs(t, name)
	roots := map[string]string{}
	for role, d := range dirs {
		roots[string(role)] = d
	}
	l, err := storagetest.CreateWithRoots(t.TempDir(), roots)
	if err != nil {
		t.Fatal(err)
	}
	return l
}

func noViolations(t *testing.T, what string, bad []string) {
	t.Helper()
	for i, v := range bad {
		if i == 12 {
			t.Errorf("%s: … and %d more", what, len(bad)-12)
			break
		}
		t.Errorf("%s: %s", what, v)
	}
	if len(bad) > 0 {
		t.FailNow()
	}
}

// TestRootsScenario runs the storage gate's scenario on the real mounts: imports handed to the
// store operation, then one batch with every operation kind (promote, demote, move,
// sidecar_put, trash), Empty trash, two backups and a restore on a new install. Every step
// is checked against the invariants and the planned state.
func TestRootsScenario(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Minute)
	defer cancel()
	l := layoutOn(t, "scenario")
	opts := storagetest.Options{StallTimeout: stall, Logf: t.Logf}
	timed := func(rule string, fn func() error) {
		t.Helper()
		t0 := time.Now()
		if err := fn(); err != nil {
			report(t, "all", "scenario: "+rule, "FAIL", "%v", err)
			t.FailNow()
		}
		report(t, "all", "scenario: "+rule, "PASS", "%v", time.Since(t0).Round(time.Millisecond))
	}
	timed("base library (store, promote, sidecar, trash)", func() error { return storagetest.BuildScenarioIn(ctx, l, opts) })
	before, err := l.Snapshots()
	if err != nil {
		t.Fatal(err)
	}
	lib, err := l.Open(opts)
	if err != nil {
		t.Fatal(err)
	}
	defer lib.Close()
	if err := lib.Eng.Start(ctx); err != nil {
		t.Fatal(err)
	}
	timed("store from the inbox", func() error {
		assets, err := lib.Assets(ctx)
		if err != nil {
			return err
		}
		for _, a := range assets {
			if a.Tier == "" {
				if _, err := lib.Eng.Store(ctx, a.ID); err != nil {
					return err
				}
			}
		}
		return lib.Eng.WaitIdle(ctx)
	})
	timed("apply (promote, demote, move, sidecar_put, trash)", func() error { _, err := lib.ApplyAll(ctx); return err })
	noViolations(t, "I1", lib.CheckI1(ctx))
	noViolations(t, "I2", lib.CheckI2(ctx))
	noViolations(t, "I3", lib.CheckConverged(ctx, before))
	noViolations(t, "planned state", lib.CheckExpected(ctx, storagetest.Expected(false)))
	report(t, "all", "scenario: invariants after apply", "PASS", "I1, I2, I3 (converged, no stray file), I4 (no original rewritten), planned state")
	timed("empty trash", func() error { _, err := lib.Eng.EmptyTrash(ctx, true, nil); return err })
	noViolations(t, "I3 after empty trash", lib.CheckConverged(ctx, nil))
	noViolations(t, "planned state after empty trash", lib.CheckExpected(ctx, storagetest.Expected(true)))

	// Backup to the backup root, twice, then a restore on a new install from the root alone.
	bcfg, err := l.RootConfig(fsx.RoleBackup)
	if err != nil {
		t.Fatal(err)
	}
	bcfg.StallTimeout = stall
	bvol, err := fsx.Open(bcfg)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now().UTC()
	svc, err := backup.New(backup.Options{StateDir: l.StateDir(), Catalog: func() *catalog.Catalog { return lib.Cat },
		Root: func() fsx.Volume { return bvol }, Now: func() time.Time { return now }, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	defer svc.Close()
	timed("backup", func() error { _, err := svc.Run(ctx, nil); return err })
	now = now.Add(time.Hour)
	timed("second backup", func() error { _, err := svc.Run(ctx, nil); return err })
	m, bad := gatelib.CheckI6(l.RootDir(string(fsx.RoleBackup)))
	noViolations(t, "I6", bad)
	if m == nil {
		t.Fatal("no manifest after two backups")
	}
	assets, err := lib.Assets(ctx)
	if err != nil {
		t.Fatal(err)
	}
	var ids []int64
	for _, a := range assets {
		ids = append(ids, a.ID)
	}
	t0 := time.Now()
	if bad := gatelib.RestoreAndCompare(ctx, l.RootDir(string(fsx.RoleBackup)), l.LibraryID, lib.Cat, ids, m, filepath.Join(t.TempDir(), "restored")); len(bad) > 0 {
		report(t, "all", "scenario: restore on a new install", "FAIL", "%s", strings.Join(bad, "; "))
	} else {
		report(t, "all", "scenario: restore on a new install", "PASS", "%s restored, %d assets equal (%v)", m.Snapshot, len(ids), time.Since(t0).Round(time.Millisecond))
	}
}

// TestRootsCrash kills the storage worker (a separate process) at a few executor steps on the
// real mounts, restarts it, and checks that it converges to the planned state.
func TestRootsCrash(t *testing.T) {
	points := []storagetest.KillPoint{
		{Kind: storage.KindStore, Step: storage.StepPut, When: "after", Nth: 1},
		{Kind: storage.KindPromote, Step: storage.StepVerify, When: "after", Nth: 1},
		{Kind: storage.KindPromote, Step: storage.StepRelease, When: "before", Nth: 1},
		{Kind: storage.KindDemote, Step: storage.StepCommit, When: "after", Nth: 1},
		{Kind: storage.KindSidecarPut, Step: storage.StepRemove, When: "after", Nth: 1},
		{Kind: storage.KindTrash, Step: storage.StepRename, When: "after", Nth: 1},
	}
	bases(t)
	for i, kp := range points {
		kp := kp
		t.Run(fmt.Sprintf("%d-%s.%s-%s", i, kp.Kind, kp.Step, kp.When), func(t *testing.T) {
			ctx, cancel := context.WithTimeout(context.Background(), 10*time.Minute)
			defer cancel()
			l := layoutOn(t, fmt.Sprintf("crash%d", i))
			if err := storagetest.BuildScenarioIn(ctx, l, storagetest.Options{StallTimeout: stall}); err != nil {
				t.Fatal(err)
			}
			before, err := l.Snapshots()
			if err != nil {
				t.Fatal(err)
			}
			logs := t.TempDir()
			w, err := storagetest.RunWorker(storagetest.WorkerConfig{Dir: l.Dir, Mode: storagetest.ModeRun, Workers: 1, Kill: &kp,
				StallMS: int(stall / time.Millisecond), TimeoutMS: 600_000}, nil, logs)
			if err != nil {
				t.Fatal(err)
			}
			if !w.Killed || w.KillLine == nil {
				t.Fatalf("the kill point was not reached (exit %d):\n%s", w.ExitCode, w.Output)
			}
			lib, err := l.Open(storagetest.Options{NoEngine: true, StallTimeout: stall})
			if err != nil {
				t.Fatal(err)
			}
			bad := lib.CheckAll(ctx, storagetest.FileRules{Before: before})
			lib.Close()
			noViolations(t, "after the kill", bad)
			w, err = storagetest.RunWorker(storagetest.WorkerConfig{Dir: l.Dir, Mode: storagetest.ModeResume, Workers: 4,
				StallMS: int(stall / time.Millisecond), TimeoutMS: 600_000}, nil, logs)
			if err != nil || w.Killed || w.ExitCode != 0 {
				t.Fatalf("the restart failed (%v, killed %v, exit %d):\n%s", err, w.Killed, w.ExitCode, w.Output)
			}
			lib, err = l.Open(storagetest.Options{StallTimeout: stall})
			if err != nil {
				t.Fatal(err)
			}
			defer lib.Close()
			noViolations(t, "I1", lib.CheckI1(ctx))
			noViolations(t, "I2", lib.CheckI2(ctx))
			noViolations(t, "I3", lib.CheckConverged(ctx, before))
			noViolations(t, "planned state", lib.CheckExpected(ctx, storagetest.Expected(false)))
			report(t, "all", "kill at "+kp.String()+", restart", "PASS", "converged to the planned state; I1, I2, I3, I4 hold")
		})
	}
}
