package ingest

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

const childEnv = "OKPHOTOS_INGEST_CHILD"

type childConfig struct {
	Root     string `json:"root"`
	ImportID string `json:"import_id"`
	Kill     string `json:"kill"` // "point:n": SIGKILL self at the n-th time the hook point is hit
	Ctl      string `json:"ctl"`
}

// logStorer appends each hand-off to a file (fsynced), so the parent can check them across
// killed runs.
type logStorer struct {
	mu   sync.Mutex
	path string
}

func (l *logStorer) Store(ctx context.Context, id int64, p string) error {
	if _, err := os.Stat(p); err != nil {
		return err
	}
	l.mu.Lock()
	defer l.mu.Unlock()
	f, err := os.OpenFile(l.path, os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o600)
	if err != nil {
		return err
	}
	defer f.Close()
	if _, err := fmt.Fprintf(f, "%d %s\n", id, p); err != nil {
		return err
	}
	return f.Sync()
}

// TestHelperImportChild is the child process of TestResumeAfterSIGKILL: it runs (or resumes) one
// import and may kill itself at a hook point.
func TestHelperImportChild(t *testing.T) {
	raw := os.Getenv(childEnv)
	if raw == "" {
		t.Skip("child process only")
	}
	var cc childConfig
	if err := json.Unmarshal([]byte(raw), &cc); err != nil {
		t.Fatal(err)
	}
	cat, err := catalog.Open(filepath.Join(cc.Root, "state", "catalog", "okphotos.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer cat.Close()
	c, err := cache.Open(cache.Config{Dir: filepath.Join(cc.Root, "cache")})
	if err != nil {
		t.Fatal(err)
	}
	in, err := New(Config{Catalog: cat, Cache: c, StateDir: filepath.Join(cc.Root, "state"), Ctl: cc.Ctl,
		Storer: &logStorer{path: filepath.Join(cc.Root, "handoffs.log")}, InboxMinFree: 1,
		FreeBytes: func(string) (int64, error) { return 1 << 50, nil }})
	if err != nil {
		t.Fatal(err)
	}
	if cc.Kill != "" {
		point, ns, _ := strings.Cut(cc.Kill, ":")
		n, _ := strconv.Atoi(ns)
		var mu sync.Mutex
		count := 0
		testHook = func(p string, idx int) {
			if p != point {
				return
			}
			mu.Lock()
			count++
			hit := count == n
			mu.Unlock()
			if hit {
				syscall.Kill(os.Getpid(), syscall.SIGKILL)
				time.Sleep(time.Minute)
			}
		}
	}
	if _, err := in.Run(context.Background(), cc.ImportID, nil); err != nil {
		t.Fatal(err)
	}
}

// runChild runs one import attempt in a child process. killed reports death by SIGKILL.
func runChild(t *testing.T, cc childConfig) (killed bool) {
	t.Helper()
	b, _ := json.Marshal(cc)
	cmd := exec.Command(os.Args[0], "-test.run=^TestHelperImportChild$", "-test.count=1")
	cmd.Env = append(os.Environ(), childEnv+"="+string(b))
	out, err := cmd.CombinedOutput()
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		if ws, ok := ee.Sys().(syscall.WaitStatus); ok && ws.Signaled() && ws.Signal() == syscall.SIGKILL {
			return true
		}
	}
	if err != nil {
		t.Fatalf("child (%s): %v\n%s", cc.Kill, err, out)
	}
	return false
}

// buildThousand writes a 1,000-file source: RAW+JPEG pairs, lone DNGs and JPEGs, truncated and
// empty DNGs, exact copies of other files, and other files. It returns the number of files to
// be imported, of duplicates, of truncated files and of RAW+JPEG pairs.
func buildThousand(t *testing.T, e *env) (imported, dups, truncated, pairs int) {
	n := 0
	put := func(rel string, b []byte) { e.write(rel, b); n++ }
	for i := 0; i < 120; i++ {
		d, _ := makeDNG(t, dngOpts{seed: 1000 + i, orientation: uint16(1 + i%8)})
		dir := fmt.Sprintf("DCIM/%03dTEST", 100+i%6)
		put(fmt.Sprintf("%s/R%04d.DNG", dir, i), d)
		if i < 80 {
			put(fmt.Sprintf("%s/R%04d.JPG", dir, i), testJPEG(t, 48, 32, 1000+i))
			pairs++
		}
	}
	for i := 0; i < 150; i++ {
		put(fmt.Sprintf("JPG/%02d/J%04d.JPG", i%5, i), testJPEG(t, 40, 30, 3000+i))
	}
	for i := 0; i < 5; i++ {
		d, rs := makeDNG(t, dngOpts{seed: 5000 + i})
		put(fmt.Sprintf("DCIM/DAMAGED/T%04d.DNG", i), d[:rs+7+i])
	}
	for i := 0; i < 10; i++ {
		put(fmt.Sprintf("DCIM/DAMAGED/E%04d.DNG", i), nil)
	}
	other := func(i int) []byte {
		b := make([]byte, 1024+(i*137)%7000)
		for j := range b {
			b[j] = byte(i*7 + j*13 + j>>8)
		}
		return b
	}
	for i := 0; i < 615; i++ {
		put(fmt.Sprintf("misc/%02d/f%04d.bin", i%12, i), other(i))
	}
	for i := 0; i < 20; i++ {
		put(fmt.Sprintf("copies/c%04d.bin", i), other(i*29))
	}
	if n != 1000 {
		t.Fatalf("built %d files", n)
	}
	return 1000 - 20 - 10, 20, 5, pairs
}

// An import killed with SIGKILL at many points (mid-copy, between recording a copy and naming
// the inbox file, between catalog insert and hand-off, …) resumes to exactly the result of an
// uninterrupted one: nothing copied twice into the catalog, no duplicates, no orphaned inbox
// files, every asset handed off; and a second import of the same directory adds nothing.
func TestResumeAfterSIGKILL(t *testing.T) {
	ctl := ctlPath(t)
	e := newEnv(t)
	wantImported, wantDups, wantTrunc, wantPairs := buildThousand(t, e)
	before := snapshotTree(t, e.src)
	s := e.scan("Card", HashNever)
	id, err := e.in.Prepare(context.Background(), s, nil)
	if err != nil {
		t.Fatal(err)
	}
	e.close()

	cc := childConfig{Root: e.root, ImportID: id, Ctl: ctl}
	kills := []string{"copy_mid:40", "copied:60", "renamed:70", "inserted:60", "handed:50", "stored:70",
		"copy_mid:90", "inserted:45", "renamed:55", "copied:30"}
	for _, k := range kills {
		cc.Kill = k
		if !runChild(t, cc) {
			t.Fatalf("child was not killed at %s (finished early?)", k)
		}
		checkNoOrphans(t, e, id)
	}
	cc.Kill = ""
	if runChild(t, cc) {
		t.Fatal("final run was killed")
	}

	e.open()
	ctx := context.Background()
	res, err := e.in.Result(ctx, id)
	if err != nil {
		t.Fatal(err)
	}
	if res.Imported != wantImported || res.Duplicates != wantDups || len(res.Failed) != 0 || len(res.Damaged) != 10+wantTrunc {
		t.Fatalf("result: imported %d dups %d failed %v damaged %d", res.Imported, res.Duplicates, res.Failed, len(res.Damaged))
	}
	if p, _ := e.in.Pending(ctx); len(p) != 0 {
		t.Fatalf("still pending: %v", p)
	}
	assets := e.assets()
	if len(assets) != wantImported {
		t.Fatalf("%d assets, want %d", len(assets), wantImported)
	}
	// one asset per imported source file, each with its inbox copy intact
	bySource := map[string]int{}
	inbox := map[string]bool{}
	stacked, damaged := 0, 0
	for _, a := range assets {
		d := e.assetDetail(a.ID)
		bySource[d.SourcePath]++
		p := e.in.InboxPath(id, a.SHA256, a.Name)
		b, err := os.ReadFile(p)
		if err != nil || sha256Of(b) != a.SHA256 {
			t.Errorf("%s: inbox copy: %v", a.Name, err)
		}
		inbox[filepath.Base(p)] = true
		if a.StackID != 0 && a.StackTop {
			stacked++
		}
		if a.Damaged {
			damaged++
		}
		if (a.Kind == "jpeg" || a.Kind == "raw") != e.cache.Contains(cache.Thumbs, cache.Key{SHA: a.SHA()}) {
			t.Errorf("%s: thumbnail presence wrong", a.Name)
		}
	}
	for src, n := range bySource {
		if n != 1 {
			t.Errorf("%s imported %d times", src, n)
		}
	}
	if stacked != wantPairs || damaged != wantTrunc {
		t.Errorf("stacks %d (want %d), damaged %d (want %d)", stacked, wantPairs, damaged, wantTrunc)
	}
	files := e.inboxFiles(id)
	if len(files) != len(inbox) {
		t.Errorf("%d inbox files for %d assets", len(files), len(inbox))
	}
	for _, f := range files {
		if !inbox[f] {
			t.Errorf("orphaned inbox file %s", f)
		}
	}
	if fileExists(filepath.Join(e.state, "inbox", id, "tmp")) {
		t.Error("tmp left behind")
	}
	// every asset was handed off at least once (a kill after Store and before recording it
	// repeats the call, which Storer must tolerate)
	handed := map[int64]int{}
	lf, err := os.Open(filepath.Join(e.root, "handoffs.log"))
	if err != nil {
		t.Fatal(err)
	}
	sc := bufio.NewScanner(lf)
	for sc.Scan() {
		f := strings.Fields(sc.Text())
		n, _ := strconv.ParseInt(f[0], 10, 64)
		handed[n]++
	}
	lf.Close()
	repeats := 0
	for _, a := range assets {
		if handed[a.ID] == 0 {
			t.Errorf("asset %d never handed off", a.ID)
		}
		repeats += handed[a.ID] - 1
	}
	t.Logf("%d kills, %d repeated hand-offs", len(kills), repeats)

	if d := before.diff(snapshotTree(t, e.src)); len(d) > 0 {
		t.Fatalf("source changed:\n%s", strings.Join(d[:min(10, len(d))], "\n"))
	}
	// a second import of the same directory adds nothing
	s2 := e.scan("Card", HashNever)
	if c := s2.Snapshot().Summary().Counts; c.New != 0 || c.Collision != 0 {
		t.Fatalf("rescan: %+v", c)
	}
	if res2 := e.importAll(s2); res2.Imported != 0 {
		t.Fatalf("second import %+v", res2)
	}
	if n := len(e.assets()); n != wantImported {
		t.Fatalf("%d assets after the second import", n)
	}
}

// checkNoOrphans: after a kill, every named inbox file is accounted for by a row recorded before
// the file got its name.
func checkNoOrphans(t *testing.T, e *env, id string) {
	t.Helper()
	cat, err := catalog.Open(filepath.Join(e.state, "catalog", "okphotos.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer cat.Close()
	known := map[string]bool{}
	err = cat.View(context.Background(), func(conn *sqlite.Conn) error {
		q := conn.Query("SELECT hex(sha), rel FROM import_files WHERE import_id = ? AND sha IS NOT NULL AND state IN ('copied', 'inserted', 'stored')", id)
		for q.Next() {
			known[strings.ToLower(q.Text(0))+"."+inboxExt(q.Text(1))] = true
		}
		return q.Err()
	})
	if err != nil {
		t.Fatal(err)
	}
	for _, f := range e.inboxFiles(id) {
		if !known[f] {
			t.Errorf("inbox file %s is not accounted for by any row", f)
		}
	}
}
