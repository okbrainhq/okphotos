package ingest

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"syscall"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

// env is a scratch library: STATE, CACHE and a catalog under t.TempDir(), plus a source tree.
type env struct {
	t      testing.TB
	root   string
	state  string
	cdir   string
	src    string
	cat    *catalog.Catalog
	cache  *cache.Cache
	storer *fakeStorer
	in     *Ingester
}

type envOpt func(*Config)

func newEnv(t testing.TB, opts ...envOpt) *env {
	t.Helper()
	root := t.TempDir()
	e := &env{t: t, root: root, state: filepath.Join(root, "state"), cdir: filepath.Join(root, "cache"),
		src: filepath.Join(root, "src")}
	if err := os.MkdirAll(e.src, 0o755); err != nil {
		t.Fatal(err)
	}
	e.open(opts...)
	t.Cleanup(e.close)
	return e
}

func (e *env) open(opts ...envOpt) {
	t := e.t
	var err error
	e.cat, err = catalog.Open(filepath.Join(e.state, "catalog", "okphotos.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	e.cache, err = cache.Open(cache.Config{Dir: e.cdir})
	if err != nil {
		t.Fatal(err)
	}
	if e.storer == nil {
		e.storer = &fakeStorer{calls: map[int64]string{}}
	}
	cfg := Config{Catalog: e.cat, Cache: e.cache, StateDir: e.state, Storer: e.storer,
		DecodeTimeout: 20 * time.Second, InboxMinFree: 1, FreeBytes: func(string) (int64, error) { return 1 << 50, nil }}
	if p := os.Getenv("OKPHOTOS_CTL"); p != "" {
		cfg.Ctl = p
	} else if p := filepath.Join("..", "..", "build", "okphotoctl"); fileExists(p) {
		cfg.Ctl, _ = filepath.Abs(p)
	}
	for _, o := range opts {
		o(&cfg)
	}
	e.in, err = New(cfg)
	if err != nil {
		t.Fatal(err)
	}
}

func (e *env) close() {
	if e.cat != nil {
		e.cat.Close()
		e.cat = nil
	}
}

func fileExists(p string) bool { _, err := os.Stat(p); return err == nil }

// write creates a source file (and its directories).
func (e *env) write(rel string, data []byte) {
	e.t.Helper()
	p := filepath.Join(e.src, filepath.FromSlash(rel))
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		e.t.Fatal(err)
	}
	if err := os.WriteFile(p, data, 0o644); err != nil {
		e.t.Fatal(err)
	}
	// distinct, stable mtimes in the past
	sum := sha256.Sum256([]byte(rel))
	mt := time.Date(2025, 1, 1, 0, 0, 0, 0, time.UTC).Add(time.Duration(int(sum[0])<<8|int(sum[1])) * time.Second)
	if err := os.Chtimes(p, mt, mt); err != nil {
		e.t.Fatal(err)
	}
}

func (e *env) scan(dest string, mode HashMode) *Scan {
	e.t.Helper()
	s, err := e.in.Scan(context.Background(), ScanRequest{Source: e.src, DestFolder: dest, Hash: mode}, nil)
	if err != nil {
		e.t.Fatal(err)
	}
	return s
}

func (e *env) importAll(s *Scan, exclude ...string) *Result {
	e.t.Helper()
	id, err := e.in.Prepare(context.Background(), s, exclude)
	if err != nil {
		e.t.Fatal(err)
	}
	res, err := e.in.Run(context.Background(), id, nil)
	if err != nil {
		e.t.Fatal(err)
	}
	return res
}

func (e *env) assets() []catalog.Asset {
	e.t.Helper()
	var ids []int64
	err := e.cat.View(context.Background(), func(conn *sqlite.Conn) error {
		q := conn.Query("SELECT id FROM assets ORDER BY id")
		for q.Next() {
			ids = append(ids, q.Int64(0))
		}
		return q.Err()
	})
	if err != nil {
		e.t.Fatal(err)
	}
	as, err := e.cat.AssetsByIDs(context.Background(), ids)
	if err != nil {
		e.t.Fatal(err)
	}
	return as
}

func (e *env) assetDetail(id int64) catalog.AssetDetail {
	d, err := e.cat.AssetDetail(context.Background(), id)
	if err != nil {
		e.t.Fatal(err)
	}
	return d
}

// fakeStorer records hand-offs. With drain set, a background goroutine removes each handed-off
// inbox file after delay (a slow store operation adopting it into the cache).
type fakeStorer struct {
	mu    sync.Mutex
	calls map[int64]string
	n     int
	drain bool
	delay time.Duration
	queue chan string
	wg    sync.WaitGroup
	onAdd func()
}

func (f *fakeStorer) Store(ctx context.Context, id int64, p string) error {
	if _, err := os.Stat(p); err != nil {
		return fmt.Errorf("fake storer: inbox file missing: %w", err)
	}
	f.mu.Lock()
	f.calls[id] = p
	f.n++
	on := f.onAdd
	if f.drain && f.queue == nil {
		f.queue = make(chan string, 1<<16)
		f.wg.Add(1)
		go func() {
			defer f.wg.Done()
			for p := range f.queue {
				time.Sleep(f.delay)
				os.Remove(p)
			}
		}()
	}
	if f.drain {
		f.queue <- p
	}
	f.mu.Unlock()
	if on != nil {
		on()
	}
	return nil
}

func (f *fakeStorer) stop() {
	f.mu.Lock()
	if f.queue != nil {
		close(f.queue)
	}
	f.mu.Unlock()
	f.wg.Wait()
}

// treeState is a listing of a directory tree: per path, mode, size, mtime, inode, link count,
// SHA-256 of files, and the access time of directories and of files the import reads itself
// (RAW and TIFF headers are probed by okphotoctl, whose read-only mmap may update the access
// time on file systems mounted with atime). The listing reads with the same no-atime opens as
// the import, so taking it changes nothing.
type treeState map[string]string

func snapshotTree(t testing.TB, root string) treeState {
	t.Helper()
	out := treeState{}
	var visit func(p, rel string)
	visit = func(p, rel string) {
		info, err := os.Lstat(p)
		if err != nil {
			t.Fatal(err)
		}
		line := fmt.Sprintf("%v %d %d", info.Mode(), info.Size(), info.ModTime().UnixNano())
		if st, ok := info.Sys().(*syscall.Stat_t); ok {
			line += fmt.Sprintf(" ino=%d nlink=%d", st.Ino, st.Nlink)
			if info.IsDir() || !FormatOf(p).containerParsed() {
				line += " atime=" + atimeOf(st)
			}
		}
		if info.Mode().IsRegular() {
			f, err := openSource(p)
			if err != nil {
				t.Fatal(err)
			}
			h := sha256.New()
			if _, err := io.Copy(h, f); err != nil {
				t.Fatal(err)
			}
			f.Close()
			line += " " + hex.EncodeToString(h.Sum(nil))
		}
		out[rel] = line
		if info.IsDir() {
			ents, err := readDirRO(p)
			if err != nil {
				t.Fatal(err)
			}
			for _, e := range ents {
				visit(filepath.Join(p, e.Name()), filepath.Join(rel, e.Name()))
			}
		}
	}
	visit(root, ".")
	return out
}

func (a treeState) diff(b treeState) []string {
	var out []string
	for k, v := range a {
		if b[k] != v {
			out = append(out, fmt.Sprintf("%s: %q → %q", k, v, b[k]))
		}
	}
	for k := range b {
		if _, ok := a[k]; !ok {
			out = append(out, "new: "+k)
		}
	}
	sort.Strings(out)
	return out
}

// inboxFiles lists the files of inbox/<id>/ (not tmp/), by name.
func (e *env) inboxFiles(id string) []string {
	ents, err := os.ReadDir(filepath.Join(e.state, "inbox", id))
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		e.t.Fatal(err)
	}
	var out []string
	for _, en := range ents {
		if en.Name() != "tmp" {
			out = append(out, en.Name())
		}
	}
	return out
}

func sha256Of(b []byte) [32]byte { return sha256.Sum256(b) }
