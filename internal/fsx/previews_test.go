package fsx

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"mime/multipart"
	"net/http"
	"net/http/httptest"
	"net/textproto"
	"net/url"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

func previewRel(kind, seed string) string {
	h := sha256.Sum256([]byte(seed))
	hexStr := hex.EncodeToString(h[:])
	return kind + "/" + hexStr[:2] + "/" + hexStr + ".jpg"
}

func newPreviewsRoot(t *testing.T, mut ...func(*Config)) *Dir {
	t.Helper()
	return newRoot(t, append([]func(*Config){func(c *Config) { c.Role = RolePreviews }}, mut...)...)
}

func newPreviewsFaulty(t *testing.T, plan FaultPlan, mut ...func(*Config)) *Faulty {
	t.Helper()
	return newFaulty(t, plan, append([]func(*Config){func(c *Config) { c.Role = RolePreviews }}, mut...)...)
}

func TestRolePreviewsAndMarkers(t *testing.T) {
	if RolePreviews != "previews" || !RolePreviews.Valid() {
		t.Fatalf("RolePreviews invalid: %q", RolePreviews)
	}
	for _, r := range []Role{RoleWorking, RolePicked, RoleBackup, RolePreviews} {
		if !r.Valid() {
			t.Errorf("role %q should be valid", r)
		}
	}
	if Role("other").Valid() || Role("").Valid() {
		t.Fatal("invalid role accepted")
	}
	wantRoles := []Role{RoleWorking, RolePicked, RoleBackup, RolePreviews}
	if !slices.Equal(Roles, wantRoles) {
		t.Fatalf("Roles = %v, want %v", Roles, wantRoles)
	}

	d := newPreviewsRoot(t)
	if err := d.Online(); err != nil {
		t.Fatal(err)
	}
	if st := d.State(); st.Status != StatusOnline || st.Role != RolePreviews || st.Marker == nil || st.Marker.Role != RolePreviews {
		t.Fatalf("state = %+v", st)
	}

	ins, err := InspectRoot(d.Path(), RolePreviews)
	if err != nil || ins.Status != StatusOnline || ins.Marker == nil || ins.Marker.Role != RolePreviews || ins.Marker.LibraryID != testLib {
		t.Fatalf("inspect previews = %+v err=%v", ins, err)
	}
	insWrong, err := InspectRoot(d.Path(), RoleWorking)
	if err != nil || insWrong.Status != StatusForeign || insWrong.Marker == nil || insWrong.Marker.Role != RolePreviews {
		t.Fatalf("inspect as working = %+v err=%v", insWrong, err)
	}

	// Opening previews dir as working must treat it as foreign/offline.
	wrongCfg := d.Config()
	wrongCfg.Role = RoleWorking
	wrongDir, err := Open(wrongCfg)
	if err != nil {
		t.Fatal(err)
	}
	mustIs(t, wrongDir.Online(), ErrOffline)
	if wrongDir.State().Status != StatusForeign {
		t.Fatalf("expected StatusForeign, got %+v", wrongDir.State())
	}

	// CheckRoots includes RolePreviews overlap and state checks.
	base := t.TempDir()
	mk := func(rel string) RootPath {
		os.MkdirAll(filepath.Join(base, rel), 0o755)
		p, err := ParseRootPath(filepath.Join(base, rel))
		if err != nil {
			t.Fatal(err)
		}
		return p
	}
	w, pk, bk, pv := mk("working"), mk("picked"), mk("backup"), mk("previews")
	if err := CheckRoots(map[Role]RootPath{RoleWorking: w, RolePicked: pk, RoleBackup: bk, RolePreviews: pv},
		filepath.Join(base, "state"), filepath.Join(base, "cache")); err != nil {
		t.Fatal(err)
	}
	var rpe *RootPathError
	if err := CheckRoots(map[Role]RootPath{RoleWorking: w, RolePreviews: mk("working/previews")}); !errors.As(err, &rpe) || rpe.Reason != ReasonOverlap {
		t.Fatalf("expected overlap with previews, got %v", err)
	}
	if err := CheckRoots(map[Role]RootPath{RolePreviews: pv}, filepath.Join(base, "previews/cache")); !errors.As(err, &rpe) || rpe.Reason != ReasonInsideState {
		t.Fatalf("expected inside_state with previews, got %v", err)
	}
}

func TestReplacePreviewIsolation(t *testing.T) {
	validThumb := previewRel("thumbnails", "img1")
	validPrev := previewRel("previews", "img1")

	// Reject non-previews roles before any I/O.
	for _, role := range []Role{RoleWorking, RolePicked, RoleBackup} {
		d := newRoot(t, func(c *Config) { c.Role = role })
		before := tree(t, d.root)
		for _, rel := range []string{validThumb, validPrev} {
			err := ReplacePreview(context.Background(), d, rel, []byte("jpeg"))
			mustIs(t, err, ErrBadPath)
			if Classify(err) != ClassPermanent {
				t.Fatalf("role %s: class=%s", role, Classify(err))
			}
		}
		sameTree(t, before, tree(t, d.root))
	}

	// Reject nil volume.
	mustIs(t, ReplacePreview(context.Background(), nil, validThumb, []byte("x")), ErrBadPath)
	var nilDir *Dir
	mustIs(t, ReplacePreview(context.Background(), nilDir, validThumb, []byte("x")), ErrBadPath)

	// Reject invalid preview paths on RolePreviews.
	d := newPreviewsRoot(t)
	h := hex.EncodeToString(sha256.New().Sum(nil))
	badPaths := []string{
		"",
		"other/" + h[:2] + "/" + h + ".jpg",
		"thumbnails/ff/" + h + ".jpg", // prefix mismatch (h starts with e3)
		"previews/00/" + h + ".jpg",   // prefix mismatch
		"thumbnails/" + strings.ToUpper(h[:2]) + "/" + strings.ToUpper(h) + ".jpg",
		"thumbnails/" + h[:2] + "/" + strings.ToUpper(h) + ".jpg",
		"thumbnails/" + h[:2] + "/" + h + ".JPG",
		"thumbnails/" + h[:2] + "/" + h + ".png",
		"thumbnails/" + h[:2] + "/" + h[:63] + ".jpg",
		"thumbnails/" + h[:2] + "/" + h + "0.jpg",
		"thumbnails/" + h[:2] + "/sub/" + h + ".jpg",
		"thumbnails/../thumbnails/" + h[:2] + "/" + h + ".jpg",
		"thumbnails/" + h[:2] + "/." + h + ".jpg.part-1",
		".okphotos/root.json",
		"2026/photo.jpg",
	}
	before := tree(t, d.root)
	for _, bad := range badPaths {
		err := ReplacePreview(context.Background(), d, bad, []byte("jpeg"))
		if !errors.Is(err, ErrBadPath) {
			t.Errorf("path %q: got %v, want ErrBadPath", bad, err)
		}
	}
	sameTree(t, before, tree(t, d.root))

	// Normal Put protections remain unchanged even on RolePreviews.
	if err := ReplacePreview(context.Background(), d, validThumb, []byte("first")); err != nil {
		t.Fatal(err)
	}
	mustIs(t, d.Put(validThumb, strings.NewReader("overwrite-via-put"), 17, time.Time{}), ErrExists)
	var buf bytes.Buffer
	if _, _, err := d.Fetch(validThumb, &buf); err != nil || buf.String() != "first" {
		t.Fatalf("normal put corrupted file: %q err=%v", buf.String(), err)
	}
}

type unwrapOnlyVolume struct{ Volume }

func (u unwrapOnlyVolume) Unwrap() Volume { return u.Volume }

type mockOnlyVolume struct {
	role    Role
	lib     string
	path    RootPath
	files   map[string][]byte
	onFetch func(rel string)
}

func (m *mockOnlyVolume) Online() error                                             { return nil }
func (m *mockOnlyVolume) Put(string, io.Reader, int64, time.Time) error             { return errors.ErrUnsupported }
func (m *mockOnlyVolume) PutPart(int64, string, io.Reader, int64, time.Time) error  { return errors.ErrUnsupported }
func (m *mockOnlyVolume) RemovePart(int64, string) error                            { return errors.ErrUnsupported }
func (m *mockOnlyVolume) Stat(string) (int64, time.Time, error)                     { return 0, time.Time{}, errors.ErrUnsupported }
func (m *mockOnlyVolume) Rename(string, string) error                               { return errors.ErrUnsupported }
func (m *mockOnlyVolume) Remove(string) error                                       { return errors.ErrUnsupported }
func (m *mockOnlyVolume) MkdirAll(string) error                                     { return errors.ErrUnsupported }
func (m *mockOnlyVolume) Walk(string, func(string, int64, time.Time) error) error   { return errors.ErrUnsupported }
func (m *mockOnlyVolume) FreeSpace() (int64, error)                                 { return 0, errors.ErrUnsupported }
func (m *mockOnlyVolume) Probe(ProbeOptions) ProbeResult                            { return ProbeResult{} }
func (m *mockOnlyVolume) State() State                                              { return State{Role: m.role, Status: StatusOnline} }
func (m *mockOnlyVolume) Watch() (<-chan State, func())                             { return make(chan State), func() {} }
func (m *mockOnlyVolume) Role() Role                                                { return m.role }
func (m *mockOnlyVolume) LibraryID() string                                         { return m.lib }
func (m *mockOnlyVolume) Path() RootPath                                            { return m.path }
func (m *mockOnlyVolume) Fetch(rel string, dst io.Writer) ([32]byte, int64, error) {
	if m.onFetch != nil {
		m.onFetch(rel)
	}
	b, ok := m.files[rel]
	if !ok {
		return [32]byte{}, 0, &Error{Op: "fetch", Role: m.role, Rel: rel, Kind: ErrNotExist}
	}
	n, err := dst.Write(b)
	if err != nil {
		return [32]byte{}, 0, err
	}
	return sha256.Sum256(b), int64(n), nil
}

func TestReplacePreviewLocalAndFaulty(t *testing.T) {
	d := newPreviewsRoot(t)
	thumb := previewRel("thumbnails", "a")
	prev := previewRel("previews", "b")

	// Create creates parent dirs automatically.
	v1 := bytes.Repeat([]byte("A"), 128<<10)
	v2 := bytes.Repeat([]byte("B"), 64<<10)
	if err := ReplacePreview(context.Background(), d, thumb, v1); err != nil {
		t.Fatal(err)
	}
	if err := ReplacePreview(context.Background(), unwrapOnlyVolume{d}, prev, v2); err != nil {
		t.Fatal(err)
	}
	if err := ReplacePreview(context.Background(), d, prev, nil); err != nil {
		t.Fatal(err)
	}
	if sz, _, err := d.Stat(prev); err != nil || sz != 0 {
		t.Fatalf("empty replace: sz=%d err=%v", sz, err)
	}

	// Concurrent atomic replacement: reader never sees ENOENT or partial content.
	stop := make(chan struct{})
	var badRead atomic.Pointer[string]
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		abs := d.abs(thumb)
		for {
			select {
			case <-stop:
				return
			default:
			}
			got, err := os.ReadFile(abs)
			if err != nil {
				s := fmt.Sprintf("read err: %v", err)
				badRead.CompareAndSwap(nil, &s)
				return
			}
			if !bytes.Equal(got, v1) && !bytes.Equal(got, v2) {
				s := fmt.Sprintf("corrupt len=%d", len(got))
				badRead.CompareAndSwap(nil, &s)
				return
			}
		}
	}()
	for i := 0; i < 25; i++ {
		want := v2
		if i%2 == 1 {
			want = v1
		}
		if err := ReplacePreview(context.Background(), d, thumb, want); err != nil {
			close(stop)
			wg.Wait()
			t.Fatal(err)
		}
	}
	close(stop)
	wg.Wait()
	if s := badRead.Load(); s != nil {
		t.Fatalf("concurrent reader saw broken state: %s", *s)
	}
	if p := partsIn(t, d.root); len(p) != 0 {
		t.Fatalf("leftover part files: %v", p)
	}

	// Symlink safety: reject symlink parent dir and symlink target.
	outside := t.TempDir()
	symParent := previewRel("thumbnails", "symparent")
	symBucket := strings.Split(symParent, "/")[1]
	if err := os.Symlink(outside, d.abs("thumbnails/"+symBucket)); err != nil {
		t.Fatal(err)
	}
	mustIs(t, ReplacePreview(context.Background(), d, symParent, []byte("evil")), ErrBadPath)
	if entries, _ := os.ReadDir(outside); len(entries) != 0 {
		t.Fatalf("wrote outside root via symlink parent: %v", entries)
	}

	symTarget := previewRel("previews", "symtarget")
	os.MkdirAll(filepath.Dir(d.abs(symTarget)), 0o755)
	os.WriteFile(filepath.Join(outside, "victim.jpg"), []byte("keep"), 0o644)
	if err := os.Symlink(filepath.Join(outside, "victim.jpg"), d.abs(symTarget)); err != nil {
		t.Fatal(err)
	}
	mustIs(t, ReplacePreview(context.Background(), d, symTarget, []byte("evil")), ErrBadPath)
	if got, _ := os.ReadFile(filepath.Join(outside, "victim.jpg")); string(got) != "keep" {
		t.Fatalf("symlink target overwritten: %q", got)
	}

	// Context cancelled upfront does no write.
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	cancelledRel := previewRel("thumbnails", "cancelled")
	if err := ReplacePreview(ctx, d, cancelledRel, []byte("nope")); !errors.Is(err, context.Canceled) {
		t.Fatalf("got %v, want context.Canceled", err)
	}
	if exists(d.abs(cancelledRel)) {
		t.Fatal("cancelled replace created file")
	}

	// Faulty wrapper: refused rename and vanished marker preserve existing file and clean temp.
	f := newPreviewsFaulty(t, FaultPlan{})
	rel := previewRel("thumbnails", "faulty")
	if err := ReplacePreview(context.Background(), f, rel, []byte("original")); err != nil {
		t.Fatal(err)
	}
	if err := f.SetPlan(FaultPlan{Faults: []Fault{{Kind: FaultRefuseRename}}}); err != nil {
		t.Fatal(err)
	}
	mustIs(t, ReplacePreview(context.Background(), f, rel, []byte("replacement")), ErrRenameFailed)
	if got, _ := os.ReadFile(f.abs(rel)); string(got) != "original" {
		t.Fatalf("refused rename damaged original: %q", got)
	}
	if p := partsIn(t, f.root); len(p) != 0 {
		t.Fatalf("temp left after refused rename: %v", p)
	}

	if err := f.SetPlan(FaultPlan{Faults: []Fault{{Kind: FaultVanishMarker, Step: "replace.rename"}}}); err != nil {
		t.Fatal(err)
	}
	// Trigger vanish right before final marker check (after replace.close).
	if err := f.SetPlan(FaultPlan{Faults: []Fault{{Kind: FaultVanishMarker, Step: "replace.recheck"}}}); err != nil {
		t.Fatal(err)
	}
	mustIs(t, ReplacePreview(context.Background(), f, rel, []byte("after-vanish")), ErrOffline)
	if got, _ := os.ReadFile(f.abs(rel)); string(got) != "original" {
		t.Fatalf("vanished marker still replaced file: %q", got)
	}
	if err := f.RestoreMarker(); err != nil {
		t.Fatal(err)
	}

	// Watchdog stall on local ReplacePreview.
	fs := newPreviewsFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultHang, Step: "replace.write"}}},
		func(c *Config) { c.StallTimeout = 80 * time.Millisecond })
	mustIs(t, ReplacePreview(context.Background(), fs, previewRel("thumbnails", "stall"), []byte("data")), ErrStalled)
	fs.Release()

	// Unsupported custom Volume still validates role/path first, then returns ErrUnsupported.
	mock := &mockOnlyVolume{role: RolePreviews, lib: testLib}
	mustIs(t, ReplacePreview(context.Background(), mock, "bad/path.jpg", []byte("x")), ErrBadPath)
	if err := ReplacePreview(context.Background(), mock, thumb, []byte("x")); !errors.Is(err, errors.ErrUnsupported) {
		t.Fatalf("mock replace: got %v, want ErrUnsupported", err)
	}
}

func TestReplacePreviewOKDiskWire(t *testing.T) {
	lib := NewLibraryID()
	files := map[string][]byte{}
	dirs := map[string]bool{}
	calls := map[string]int{}
	var mu sync.Mutex
	var oldServer atomic.Bool
	var stallReplace atomic.Bool

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set(diskHeader, "1")
		op := strings.TrimPrefix(r.URL.Path, "/_okdisk/v1/")
		q := r.URL.Query()
		p := q.Get("path")
		if r.Header.Get(diskHeader) != "1" || q.Get("root") != "Previews" {
			t.Errorf("bad request headers/root: %v %v", r.Header, r.URL)
		}
		if op == "replace" && stallReplace.Load() {
			_, _ = io.Copy(io.Discard, r.Body)
			<-r.Context().Done()
			return
		}
		mu.Lock()
		defer mu.Unlock()
		calls[op]++
		fail := func(status int, code string) {
			w.WriteHeader(status)
			fmt.Fprintf(w, `{"error":%q}`, code)
		}
		if q.Get("library") != lib || q.Get("role") != string(RolePreviews) {
			fail(409, "offline")
			return
		}
		switch op {
		case "mkdir":
			if r.Method != http.MethodPost {
				t.Errorf("mkdir method %s", r.Method)
			}
			dirs[p] = true
			w.WriteHeader(204)
		case "replace":
			if r.Method != http.MethodPost {
				t.Errorf("replace method %s", r.Method)
			}
			if oldServer.Load() {
				fail(400, "invalid")
				return
			}
			body, err := io.ReadAll(r.Body)
			if err != nil {
				return
			}
			if r.ContentLength != int64(len(body)) {
				t.Errorf("explicit Content-Length mismatch: header=%d body=%d", r.ContentLength, len(body))
			}
			dir, _ := splitRel(p)
			if !dirs[dir] {
				fail(404, "missing")
				return
			}
			files[p] = body
			w.WriteHeader(204)
		case "file":
			b, ok := files[p]
			if !ok {
				fail(404, "missing")
				return
			}
			w.Header().Set("Content-Length", strconv.Itoa(len(b)))
			w.Header().Set("X-Content-SHA256", fmt.Sprintf("%x", sha256.Sum256(b)))
			w.Write(b)
		default:
			t.Errorf("unexpected op %q", op)
			fail(400, "invalid")
		}
	}))
	defer srv.Close()

	rp, err := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
	if err != nil {
		t.Fatal(err)
	}
	d, err := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews, StallTimeout: 100 * time.Millisecond})
	if err != nil {
		t.Fatal(err)
	}

	rel := previewRel("thumbnails", "okdisk1")
	// First replace triggers missing -> mkdir -> replace retry.
	if err := ReplacePreview(context.Background(), d, rel, []byte("first-jpg")); err != nil {
		t.Fatal(err)
	}
	// Second replace replaces atomically in a single request (no remove!).
	if err := ReplacePreview(context.Background(), d, rel, []byte("second-jpg-longer")); err != nil {
		t.Fatal(err)
	}
	// Empty replace works.
	if err := ReplacePreview(context.Background(), d, rel, nil); err != nil {
		t.Fatal(err)
	}
	if err := ReplacePreview(context.Background(), d, rel, []byte("final-jpg")); err != nil {
		t.Fatal(err)
	}

	var got bytes.Buffer
	if _, _, err := d.Fetch(rel, &got); err != nil || got.String() != "final-jpg" {
		t.Fatalf("got %q err=%v", got.String(), err)
	}
	mu.Lock()
	if calls["remove"] != 0 || calls["put"] != 0 || calls["mkdir"] != 1 || calls["replace"] != 5 {
		t.Fatalf("unexpected calls: %v", calls)
	}
	mu.Unlock()

	// Old server returning invalid fails without deleting or putting.
	oldServer.Store(true)
	mustIs(t, ReplacePreview(context.Background(), d, rel, []byte("old-server")), ErrBadPath)
	oldServer.Store(false)
	mu.Lock()
	if calls["remove"] != 0 || calls["put"] != 0 || string(files[rel]) != "final-jpg" {
		t.Fatalf("old server fallback violated isolation: calls=%v content=%q", calls, string(files[rel]))
	}
	mu.Unlock()

	// Non-previews OKDisk role never hits server.
	wDir, _ := Open(Config{Path: rp, LibraryID: lib, Role: RoleWorking})
	mu.Lock()
	beforeCalls := calls["replace"]
	mu.Unlock()
	mustIs(t, ReplacePreview(context.Background(), wDir, rel, []byte("nope")), ErrBadPath)
	mu.Lock()
	if calls["replace"] != beforeCalls {
		t.Fatal("non-previews role made network request")
	}
	mu.Unlock()

	// Context cancellation aborts in-flight replace.
	stallReplace.Store(true)
	ctx, cancel := context.WithTimeout(context.Background(), 40*time.Millisecond)
	defer cancel()
	if err := ReplacePreview(ctx, d, rel, []byte("cancel-me")); !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("cancel replace: got %v, want DeadlineExceeded", err)
	}

	// Watchdog stall triggers ErrStalled.
	mustIs(t, ReplacePreview(context.Background(), d, rel, []byte("stall-me")), ErrStalled)
	stallReplace.Store(false)
}

func writeBatchPart(mw *multipart.Writer, idx int, rel string, data []byte, itemErr string) error {
	h := textproto.MIMEHeader{}
	h.Set("X-OKDisk-Index", strconv.Itoa(idx))
	h.Set("X-OKDisk-Path", url.PathEscape(rel))
	if itemErr != "" {
		h.Set("Content-Length", "0")
		h.Set("X-OKDisk-Error", itemErr)
		_, err := mw.CreatePart(h)
		return err
	}
	h.Set("Content-Length", strconv.Itoa(len(data)))
	h.Set("X-Content-SHA256", fmt.Sprintf("%x", sha256.Sum256(data)))
	p, err := mw.CreatePart(h)
	if err != nil {
		return err
	}
	_, err = p.Write(data)
	return err
}

func TestFetchBatchOKDiskProgressiveAndWire(t *testing.T) {
	lib := NewLibraryID()
	p0 := previewRel("thumbnails", "prog0")
	p1 := previewRel("thumbnails", "prog1")
	p2 := "2026/a + b/photo 1.jpg"
	p3 := previewRel("previews", "missing")
	p4 := previewRel("previews", "corrupt")
	p5 := previewRel("previews", "ioerr")
	p6 := previewRel("previews", "toolarge")
	p7 := previewRel("previews", "empty")
	p8 := previewRel("previews", "offline-item")
	p9 := previewRel("previews", "invalid-item")

	firstDelivered := make(chan struct{})
	releaseSecond := make(chan struct{})

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/_okdisk/v1/batch" || r.Method != http.MethodPost {
			t.Errorf("unexpected %s %s", r.Method, r.URL)
		}
		q := r.URL.Query()
		if q.Get("root") != "Previews" || q.Get("library") != lib || q.Get("role") != string(RolePreviews) || q.Has("path") {
			t.Errorf("bad batch query: %v", q)
		}
		if r.Header.Get(diskHeader) != "1" || r.Header.Get("Content-Type") != "application/json" || r.ContentLength <= 0 {
			t.Errorf("bad batch headers: %v cl=%d", r.Header, r.ContentLength)
		}
		raw, err := io.ReadAll(r.Body)
		if err != nil || int64(len(raw)) != r.ContentLength {
			t.Errorf("body len mismatch: %d vs %d err=%v", len(raw), r.ContentLength, err)
		}
		var req struct {
			Paths []string `json:"paths"`
		}
		if err := json.Unmarshal(raw, &req); err != nil {
			t.Errorf("bad json: %v", err)
			return
		}
		flusher, ok := w.(http.Flusher)
		if !ok {
			t.Fatal("ResponseWriter lacks Flusher")
		}
		mw := multipart.NewWriter(w)
		w.Header().Set(diskHeader, "1")
		w.Header().Set("Content-Type", "multipart/mixed; boundary="+mw.Boundary())
		w.WriteHeader(200)

		// Deliver index 2 first (out of order) and flush while next part is blocked!
		if err := writeBatchPart(mw, 2, req.Paths[2], []byte("space-plus-data"), ""); err != nil {
			return
		}
		flusher.Flush()

		// Block until client confirms it already received index 2 synchronously!
		select {
		case <-releaseSecond:
		case <-r.Context().Done():
			return
		}

		// Deliver remaining parts in mixed order, including error items and 0-byte file.
		_ = writeBatchPart(mw, 0, req.Paths[0], []byte("thumb-0"), "")
		_ = writeBatchPart(mw, 3, req.Paths[3], nil, "missing")
		_ = writeBatchPart(mw, 4, req.Paths[4], nil, "corrupt")
		_ = writeBatchPart(mw, 5, req.Paths[5], nil, "io")
		_ = writeBatchPart(mw, 6, req.Paths[6], nil, "too_large")
		_ = writeBatchPart(mw, 7, req.Paths[7], []byte{}, "")
		_ = writeBatchPart(mw, 8, req.Paths[8], nil, "offline")
		_ = writeBatchPart(mw, 9, req.Paths[9], nil, "invalid")
		_ = writeBatchPart(mw, 1, req.Paths[1], []byte("thumb-1"), "")
		_ = mw.Close()
		flusher.Flush()
	}))
	defer srv.Close()

	rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
	d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews})

	paths := []string{p0, p1, p2, p3, p4, p5, p6, p7, p8, p9}
	gotData := map[int][]byte{}
	gotErr := map[int]error{}
	var order []int

	done := make(chan error, 1)
	go func() {
		done <- FetchBatch(context.Background(), d, paths, func(index int, data []byte, err error) {
			order = append(order, index)
			if err != nil {
				gotErr[index] = err
			} else {
				cp := make([]byte, len(data))
				copy(cp, data)
				gotData[index] = cp
			}
			if index == 2 {
				close(firstDelivered)
			}
		})
	}()

	select {
	case <-firstDelivered:
		// First part arrived and callback completed while server is STILL blocked before part 2!
		close(releaseSecond)
	case <-time.After(2 * time.Second):
		close(releaseSecond)
		t.Fatal("first part did not arrive while next part was blocked")
	}

	if err := <-done; err != nil {
		t.Fatalf("FetchBatch error: %v", err)
	}
	if len(order) != len(paths) || order[0] != 2 {
		t.Fatalf("unexpected delivery order: %v", order)
	}
	if string(gotData[0]) != "thumb-0" || string(gotData[1]) != "thumb-1" || string(gotData[2]) != "space-plus-data" || gotData[7] == nil || len(gotData[7]) != 0 {
		t.Fatalf("unexpected data: %v", gotData)
	}
	mustIs(t, gotErr[3], ErrNotExist)
	mustIs(t, gotErr[4], ErrMismatch)
	mustIs(t, gotErr[5], syscall.EIO)
	mustIs(t, gotErr[6], syscall.EFBIG)
	mustIs(t, gotErr[8], ErrOffline)
	mustIs(t, gotErr[9], ErrBadPath)
}

func TestFetchBatchOKDiskChunkingAndDuplicateRequests(t *testing.T) {
	lib := NewLibraryID()
	var batchSizes []int
	var mu sync.Mutex

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var req struct {
			Paths []string `json:"paths"`
		}
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			t.Errorf("decode: %v", err)
			return
		}
		mu.Lock()
		batchSizes = append(batchSizes, len(req.Paths))
		mu.Unlock()
		if len(req.Paths) > maxBatchItems {
			t.Errorf("batch exceeded 128 items: %d", len(req.Paths))
		}
		mw := multipart.NewWriter(w)
		w.Header().Set(diskHeader, "1")
		w.Header().Set("Content-Type", "multipart/mixed; boundary="+mw.Boundary())
		w.WriteHeader(200)
		for i, rel := range req.Paths {
			_ = writeBatchPart(mw, i, rel, []byte("payload-"+rel), "")
		}
		_ = mw.Close()
	}))
	defer srv.Close()

	rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
	d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews})

	// 135 items with duplicate paths included.
	paths := make([]string, 135)
	for i := range paths {
		paths[i] = previewRel("thumbnails", fmt.Sprintf("item-%d", i%100))
	}
	got := make([]string, len(paths))
	seen := make([]int, len(paths))
	if err := FetchBatch(context.Background(), d, paths, func(index int, data []byte, err error) {
		if err != nil {
			t.Errorf("index %d: %v", index, err)
			return
		}
		seen[index]++
		got[index] = string(data)
	}); err != nil {
		t.Fatal(err)
	}
	mu.Lock()
	defer mu.Unlock()
	if !slices.Equal(batchSizes, []int{128, 7}) {
		t.Fatalf("batchSizes = %v, want [128 7]", batchSizes)
	}
	for i, rel := range paths {
		if seen[i] != 1 || got[i] != "payload-"+rel {
			t.Fatalf("index %d: seen=%d got=%q", i, seen[i], got[i])
		}
	}
}

func TestFetchBatchOKDiskCancelAndWatchdog(t *testing.T) {
	lib := NewLibraryID()
	p0 := previewRel("thumbnails", "c0")
	p1 := previewRel("thumbnails", "c1")

	t.Run("cancel while blocked after first part", func(t *testing.T) {
		firstSeen := make(chan struct{})
		unblockServer := make(chan struct{})
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			_, _ = io.Copy(io.Discard, r.Body)
			flusher := w.(http.Flusher)
			mw := multipart.NewWriter(w)
			w.Header().Set(diskHeader, "1")
			w.Header().Set("Content-Type", "multipart/mixed; boundary="+mw.Boundary())
			w.WriteHeader(200)
			_ = writeBatchPart(mw, 0, p0, []byte("first-ok"), "")
			flusher.Flush()
			select {
			case <-unblockServer:
				_ = writeBatchPart(mw, 1, p1, []byte("late-second"), "")
				_ = mw.Close()
				flusher.Flush()
			case <-r.Context().Done():
			}
		}))
		defer srv.Close()

		rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
		d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews})
		ctx, cancel := context.WithCancel(context.Background())

		var afterCancel atomic.Bool
		var delivered []int
		var mu sync.Mutex
		done := make(chan error, 1)
		go func() {
			done <- FetchBatch(ctx, d, []string{p0, p1}, func(index int, data []byte, err error) {
				if ctx.Err() != nil {
					afterCancel.Store(true)
				}
				mu.Lock()
				delivered = append(delivered, index)
				mu.Unlock()
				if index == 0 {
					close(firstSeen)
				}
			})
		}()
		<-firstSeen
		cancel()
		close(unblockServer)
		err := <-done
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("got %v, want context.Canceled", err)
		}
		if afterCancel.Load() {
			t.Fatal("callback invoked after cancel")
		}
		mu.Lock()
		defer mu.Unlock()
		if !slices.Equal(delivered, []int{0}) {
			t.Fatalf("delivered = %v, want [0]", delivered)
		}
	})

	t.Run("cancel inside deliver callback", func(t *testing.T) {
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			_, _ = io.Copy(io.Discard, r.Body)
			mw := multipart.NewWriter(w)
			w.Header().Set(diskHeader, "1")
			w.Header().Set("Content-Type", "multipart/mixed; boundary="+mw.Boundary())
			w.WriteHeader(200)
			_ = writeBatchPart(mw, 0, p0, []byte("first-ok"), "")
			_ = writeBatchPart(mw, 1, p1, []byte("second-never"), "")
			_ = mw.Close()
		}))
		defer srv.Close()

		rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
		d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews})
		ctx, cancel := context.WithCancel(context.Background())
		var count int
		err := FetchBatch(ctx, d, []string{p0, p1}, func(index int, data []byte, err error) {
			count++
			cancel()
		})
		if !errors.Is(err, context.Canceled) || count != 1 {
			t.Fatalf("err=%v count=%d", err, count)
		}
	})

	t.Run("watchdog stall after first part", func(t *testing.T) {
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			_, _ = io.Copy(io.Discard, r.Body)
			flusher := w.(http.Flusher)
			mw := multipart.NewWriter(w)
			w.Header().Set(diskHeader, "1")
			w.Header().Set("Content-Type", "multipart/mixed; boundary="+mw.Boundary())
			w.WriteHeader(200)
			_ = writeBatchPart(mw, 0, p0, []byte("first-before-stall"), "")
			flusher.Flush()
			<-r.Context().Done()
		}))
		defer srv.Close()

		rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
		d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews, StallTimeout: 80 * time.Millisecond})
		var delivered []int
		err := FetchBatch(context.Background(), d, []string{p0, p1}, func(index int, data []byte, err error) {
			delivered = append(delivered, index)
		})
		mustIs(t, err, ErrStalled)
		if !slices.Equal(delivered, []int{0}) {
			t.Fatalf("delivered = %v, want [0]", delivered)
		}
	})
}

func TestFetchBatchOKDiskProtocolAndCaps(t *testing.T) {
	lib := NewLibraryID()
	p0 := previewRel("thumbnails", "v0")
	p1 := previewRel("thumbnails", "v1")
	const bound = "test-boundary-xyz"
	sha := func(b []byte) string { return fmt.Sprintf("%x", sha256.Sum256(b)) }

	type tc struct {
		name        string
		paths       []string
		wantErr     error
		wantDeliver []int
		serve       func(w http.ResponseWriter, r *http.Request)
	}
	cases := []tc{
		{
			name:        "missing closing boundary keeps verified first",
			paths:       []string{p0},
			wantErr:     ErrShortRead,
			wantDeliver: []int{0},
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc",
					bound, url.PathEscape(p0), sha([]byte("abc")))
			},
		},
		{
			name:        "truncated after next boundary without closing --",
			paths:       []string{p0, p1},
			wantErr:     ErrShortRead,
			wantDeliver: []int{0},
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc\r\n--%s\r\n",
					bound, url.PathEscape(p0), sha([]byte("abc")), bound)
			},
		},
		{
			name:        "truncated mid-body does not deliver truncated item",
			paths:       []string{p0, p1},
			wantErr:     ErrShortRead,
			wantDeliver: []int{0},
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc\r\n--%s\r\nX-OKDisk-Index: 1\r\nX-OKDisk-Path: %s\r\nContent-Length: 10\r\nX-Content-SHA256: %s\r\n\r\nshort",
					bound, url.PathEscape(p0), sha([]byte("abc")), bound, url.PathEscape(p1), sha([]byte("0123456789")))
			},
		},
		{
			name:        "closing boundary with missing item",
			paths:       []string{p0, p1},
			wantErr:     ErrOffline,
			wantDeliver: []int{0},
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc\r\n--%s--\r\n",
					bound, url.PathEscape(p0), sha([]byte("abc")), bound)
			},
		},
		{
			name:        "duplicate index rejected before second delivery",
			paths:       []string{p0, p1},
			wantErr:     ErrOffline,
			wantDeliver: []int{0},
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc\r\n--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc\r\n--%s--\r\n",
					bound, url.PathEscape(p0), sha([]byte("abc")), bound, url.PathEscape(p0), sha([]byte("abc")), bound)
			},
		},
		{
			name:        "wrong path header rejected before delivery",
			paths:       []string{p0},
			wantErr:     ErrOffline,
			wantDeliver: nil,
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc\r\n--%s--\r\n",
					bound, url.PathEscape(p1), sha([]byte("abc")), bound)
			},
		},
		{
			name:        "digest mismatch rejected before delivery",
			paths:       []string{p0},
			wantErr:     ErrMismatch,
			wantDeliver: nil,
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabc\r\n--%s--\r\n",
					bound, url.PathEscape(p0), strings.Repeat("0", 64), bound)
			},
		},
		{
			name:        "extra bytes past Content-Length rejected",
			paths:       []string{p0},
			wantErr:     ErrOffline,
			wantDeliver: []int{0},
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-Content-SHA256: %s\r\n\r\nabcEXTRA\r\n--%s--\r\n",
					bound, url.PathEscape(p0), sha([]byte("abc")), bound)
			},
		},
		{
			name:        "single part over 16 MiB cap rejected before reading",
			paths:       []string{p0},
			wantErr:     ErrOffline,
			wantDeliver: nil,
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: %d\r\nX-Content-SHA256: %s\r\n\r\n",
					bound, url.PathEscape(p0), maxBatchPayload+1, strings.Repeat("a", 64))
			},
		},
		{
			name:        "cumulative payload over 16 MiB cap rejected before second part",
			paths:       []string{p0, p1},
			wantErr:     ErrOffline,
			wantDeliver: []int{0},
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				part0 := make([]byte, 9<<20)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: %d\r\nX-Content-SHA256: %s\r\n\r\n",
					bound, url.PathEscape(p0), len(part0), sha(part0))
				_, _ = w.Write(part0)
				fmt.Fprintf(w, "\r\n--%s\r\nX-OKDisk-Index: 1\r\nX-OKDisk-Path: %s\r\nContent-Length: %d\r\nX-Content-SHA256: %s\r\n\r\n",
					bound, url.PathEscape(p1), 8<<20, strings.Repeat("b", 64))
			},
		},
		{
			name:        "error part with non-zero Content-Length rejected",
			paths:       []string{p0},
			wantErr:     ErrOffline,
			wantDeliver: nil,
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "multipart/mixed; boundary="+bound)
				fmt.Fprintf(w, "--%s\r\nX-OKDisk-Index: 0\r\nX-OKDisk-Path: %s\r\nContent-Length: 3\r\nX-OKDisk-Error: missing\r\n\r\nabc\r\n--%s--\r\n",
					bound, url.PathEscape(p0), bound)
			},
		},
		{
			name:        "missing X-OKDisk-API fails closed without fallback",
			paths:       []string{p0},
			wantErr:     ErrOffline,
			wantDeliver: nil,
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.WriteHeader(404)
				fmt.Fprint(w, `{"error":"invalid"}`)
			},
		},
		{
			name:        "bad content-type fails closed",
			paths:       []string{p0},
			wantErr:     ErrOffline,
			wantDeliver: nil,
			serve: func(w http.ResponseWriter, _ *http.Request) {
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Type", "application/json")
				fmt.Fprint(w, `{}`)
			},
		},
	}

	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			srv := httptest.NewServer(http.HandlerFunc(c.serve))
			defer srv.Close()
			rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
			d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews})
			var delivered []int
			err := FetchBatch(context.Background(), d, c.paths, func(index int, data []byte, err error) {
				delivered = append(delivered, index)
			})
			mustIs(t, err, c.wantErr)
			if !slices.Equal(delivered, c.wantDeliver) {
				t.Fatalf("delivered = %v, want %v", delivered, c.wantDeliver)
			}
		})
	}
}

func TestFetchBatchOldServerFallback(t *testing.T) {
	lib := NewLibraryID()
	files := map[string][]byte{}
	paths := make([]string, 10)
	for i := range paths {
		paths[i] = previewRel("thumbnails", fmt.Sprintf("old-%d", i))
		if i != 4 {
			files[paths[i]] = []byte(fmt.Sprintf("file-%d", i))
		}
	}

	var batchCalls, fileCalls atomic.Int32
	var inFlight, maxInFlight atomic.Int32
	var offlineBatch atomic.Bool

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set(diskHeader, "1")
		op := strings.TrimPrefix(r.URL.Path, "/_okdisk/v1/")
		if op == "batch" {
			batchCalls.Add(1)
			w.WriteHeader(400)
			if offlineBatch.Load() {
				fmt.Fprint(w, `{"error":"offline"}`)
				return
			}
			fmt.Fprint(w, `{"error":"invalid"}`)
			return
		}
		if op != "file" {
			t.Errorf("unexpected op %s", op)
			w.WriteHeader(400)
			fmt.Fprint(w, `{"error":"invalid"}`)
			return
		}
		cur := inFlight.Add(1)
		for {
			prev := maxInFlight.Load()
			if cur <= prev || maxInFlight.CompareAndSwap(prev, cur) {
				break
			}
		}
		time.Sleep(10 * time.Millisecond)
		inFlight.Add(-1)
		fileCalls.Add(1)

		p := r.URL.Query().Get("path")
		b, ok := files[p]
		if !ok {
			w.WriteHeader(404)
			fmt.Fprint(w, `{"error":"missing"}`)
			return
		}
		w.Header().Set("Content-Length", strconv.Itoa(len(b)))
		w.Header().Set("X-Content-SHA256", fmt.Sprintf("%x", sha256.Sum256(b)))
		_, _ = w.Write(b)
	}))
	defer srv.Close()

	rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
	d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews, Transfers: 2})

	got := map[int][]byte{}
	errs := map[int]error{}
	if err := FetchBatch(context.Background(), d, paths, func(index int, data []byte, err error) {
		if err != nil {
			errs[index] = err
		} else {
			got[index] = append([]byte(nil), data...)
		}
	}); err != nil {
		t.Fatal(err)
	}
	if batchCalls.Load() != 1 || fileCalls.Load() != int32(len(paths)) {
		t.Fatalf("calls batch=%d file=%d", batchCalls.Load(), fileCalls.Load())
	}
	if maxInFlight.Load() > 2 {
		t.Fatalf("fallback exceeded transfer bound: maxInFlight=%d", maxInFlight.Load())
	}
	mustIs(t, errs[4], ErrNotExist)
	for i := range paths {
		if i == 4 {
			continue
		}
		if string(got[i]) != fmt.Sprintf("file-%d", i) {
			t.Fatalf("index %d: got %q", i, string(got[i]))
		}
	}

	// Offline error on batch must NOT fall back to individual reads.
	offlineBatch.Store(true)
	fileCallsBefore := fileCalls.Load()
	mustIs(t, FetchBatch(context.Background(), d, paths[:2], func(int, []byte, error) {
		t.Error("unexpected callback when offline")
	}), ErrOffline)
	if fileCalls.Load() != fileCallsBefore {
		t.Fatal("offline batch fell back to file reads")
	}
}

func TestFetchBatchLocalFaultyCustomAndDedicatedConcurrency(t *testing.T) {
	// Native local previews root with *Dir and *Faulty.
	d := newPreviewsRoot(t, func(c *Config) { c.Transfers = 2 })
	p0 := previewRel("thumbnails", "loc0")
	p1 := previewRel("thumbnails", "loc1")
	p2 := previewRel("previews", "loc2-missing")
	if err := ReplacePreview(context.Background(), d, p0, []byte("local-0")); err != nil {
		t.Fatal(err)
	}
	if err := ReplacePreview(context.Background(), d, p1, []byte("local-1")); err != nil {
		t.Fatal(err)
	}
	got := map[int]string{}
	errs := map[int]error{}
	if err := FetchBatch(context.Background(), d, []string{p0, p1, p2}, func(index int, data []byte, err error) {
		if err != nil {
			errs[index] = err
		} else {
			got[index] = string(data)
		}
	}); err != nil {
		t.Fatal(err)
	}
	if got[0] != "local-0" || got[1] != "local-1" {
		t.Fatalf("got=%v", got)
	}
	mustIs(t, errs[2], ErrNotExist)

	// Vanished marker on local *Faulty returns overall ErrOffline.
	f := newPreviewsFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultVanishMarker, Step: "marker"}}},
		func(c *Config) { c.MarkerTTL = time.Nanosecond })
	if err := ReplacePreview(context.Background(), f, p0, []byte("local-0")); !errors.Is(err, ErrOffline) {
		t.Fatalf("expected offline after vanish, got %v", err)
	}
	mustIs(t, FetchBatch(context.Background(), f, []string{p0}, func(int, []byte, error) {
		t.Error("unexpected callback on offline root")
	}), ErrOffline)

	// Custom Volume fallback: bounded reads + cancellation safety.
	var cur, maxConc atomic.Int32
	mock := &mockOnlyVolume{
		role:  RolePreviews,
		lib:   testLib,
		files: map[string][]byte{p0: []byte("m0"), p1: []byte("m1")},
		onFetch: func(string) {
			c := cur.Add(1)
			for {
				prev := maxConc.Load()
				if c <= prev || maxConc.CompareAndSwap(prev, c) {
					break
				}
			}
			time.Sleep(10 * time.Millisecond)
			cur.Add(-1)
		},
	}
	mockGot := map[int]string{}
	mockErr := map[int]error{}
	if err := FetchBatch(context.Background(), mock, []string{p0, p1, p2}, func(index int, data []byte, err error) {
		if err != nil {
			mockErr[index] = err
		} else {
			mockGot[index] = string(data)
		}
	}); err != nil {
		t.Fatal(err)
	}
	if mockGot[0] != "m0" || mockGot[1] != "m1" || !errors.Is(mockErr[2], ErrNotExist) {
		t.Fatalf("mock got=%v errs=%v", mockGot, mockErr)
	}
	if maxConc.Load() > int32(DefaultTransfers) {
		t.Fatalf("mock concurrency exceeded DefaultTransfers: %d", maxConc.Load())
	}

	// Dedicated previews volume concurrency is completely isolated from a saturated originals volume.
	origBlocked := make(chan struct{})
	releaseOrig := make(chan struct{})
	lib := NewLibraryID()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set(diskHeader, "1")
		q := r.URL.Query()
		op := strings.TrimPrefix(r.URL.Path, "/_okdisk/v1/")
		if q.Get("role") == string(RoleWorking) {
			_, _ = io.Copy(io.Discard, r.Body)
			close(origBlocked)
			<-releaseOrig
			w.WriteHeader(204)
			return
		}
		if op == "replace" {
			_, _ = io.ReadAll(r.Body)
			w.WriteHeader(204)
			return
		}
		if op == "batch" {
			var req struct {
				Paths []string `json:"paths"`
			}
			_ = json.NewDecoder(r.Body).Decode(&req)
			mw := multipart.NewWriter(w)
			w.Header().Set("Content-Type", "multipart/mixed; boundary="+mw.Boundary())
			w.WriteHeader(200)
			for i, rel := range req.Paths {
				_ = writeBatchPart(mw, i, rel, []byte("fast-preview"), "")
			}
			_ = mw.Close()
		}
	}))
	defer srv.Close()

	workRP, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Working")
	prevRP, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
	workingVol, _ := Open(Config{Path: workRP, LibraryID: lib, Role: RoleWorking, Transfers: 1})
	previewsVol, _ := Open(Config{Path: prevRP, LibraryID: lib, Role: RolePreviews, Transfers: 2})

	origDone := make(chan error, 1)
	go func() {
		origDone <- workingVol.Put("2026/orig.dng", strings.NewReader("raw"), 3, time.Time{})
	}()
	<-origBlocked // Originals volume transfer slot is now 100% saturated.

	if err := ReplacePreview(context.Background(), previewsVol, p0, []byte("fast-preview")); err != nil {
		close(releaseOrig)
		t.Fatalf("previews replace blocked by originals: %v", err)
	}
	var gotFast string
	if err := FetchBatch(context.Background(), previewsVol, []string{p0}, func(_ int, data []byte, err error) {
		if err == nil {
			gotFast = string(data)
		}
	}); err != nil || gotFast != "fast-preview" {
		close(releaseOrig)
		t.Fatalf("previews batch blocked by originals: got=%q err=%v", gotFast, err)
	}
	close(releaseOrig)
	if err := <-origDone; err != nil {
		t.Fatal(err)
	}
}

func TestFetchBatchOKDiskDirectoryNamesRequest(t *testing.T) {
	lib := NewLibraryID()

	// Helper decoder mirroring OKDisk server: accepts either {"paths":[...]} or {"directory":"...","names":[...]}.
	decodeReq := func(t *testing.T, raw []byte) (paths []string, usedDir bool, dir string, names []string) {
		t.Helper()
		var obj map[string]json.RawMessage
		if err := json.Unmarshal(raw, &obj); err != nil {
			t.Fatalf("invalid json %s: %v", raw, err)
		}
		_, hasPaths := obj["paths"]
		_, hasDir := obj["directory"]
		_, hasNames := obj["names"]
		if hasPaths && (hasDir || hasNames) {
			t.Fatalf("ambiguous request body: %s", raw)
		}
		if hasDir || hasNames {
			if !hasDir || !hasNames {
				t.Fatalf("incomplete directory/names body: %s", raw)
			}
			var req struct {
				Directory string   `json:"directory"`
				Names     []string `json:"names"`
			}
			if err := json.Unmarshal(raw, &req); err != nil {
				t.Fatalf("decode dir/names: %v", err)
			}
			out := make([]string, len(req.Names))
			for i, name := range req.Names {
				out[i] = req.Directory + "/" + name
			}
			return out, true, req.Directory, req.Names
		}
		var req struct {
			Paths []string `json:"paths"`
		}
		if err := json.Unmarshal(raw, &req); err != nil {
			t.Fatalf("decode paths: %v", err)
		}
		return req.Paths, false, "", nil
	}

	var mu sync.Mutex
	var rawBodies [][]byte
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		raw, err := io.ReadAll(r.Body)
		if err != nil {
			t.Errorf("read body: %v", err)
			return
		}
		if r.ContentLength != int64(len(raw)) {
			t.Errorf("content-length %d != %d", r.ContentLength, len(raw))
		}
		mu.Lock()
		rawBodies = append(rawBodies, append([]byte(nil), raw...))
		mu.Unlock()
		paths, _, _, _ := decodeReq(t, raw)
		mw := multipart.NewWriter(w)
		w.Header().Set(diskHeader, "1")
		w.Header().Set("Content-Type", "multipart/mixed; boundary="+mw.Boundary())
		w.WriteHeader(200)
		for i, rel := range paths {
			_ = writeBatchPart(mw, i, rel, []byte("ok:"+rel), "")
		}
		_ = mw.Close()
	}))
	defer srv.Close()

	rp, _ := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Previews")
	d, _ := Open(Config{Path: rp, LibraryID: lib, Role: RolePreviews})

	runCase := func(name string, paths []string, wantDir bool) {
		t.Helper()
		t.Run(name, func(t *testing.T) {
			mu.Lock()
			rawBodies = nil
			mu.Unlock()
			got := make([]string, len(paths))
			if err := FetchBatch(context.Background(), d, paths, func(index int, data []byte, err error) {
				if err != nil {
					t.Errorf("item %d err: %v", index, err)
					return
				}
				got[index] = string(data)
			}); err != nil {
				t.Fatalf("FetchBatch: %v", err)
			}
			for i, rel := range paths {
				if got[i] != "ok:"+rel {
					t.Fatalf("item %d: got %q, want %q", i, got[i], "ok:"+rel)
				}
			}
			mu.Lock()
			bodies := append([][]byte(nil), rawBodies...)
			mu.Unlock()
			if len(bodies) != 1 {
				t.Fatalf("got %d requests, want 1", len(bodies))
			}
			decoded, usedDir, dir, names := decodeReq(t, bodies[0])
			if !slices.Equal(decoded, paths) {
				t.Fatalf("decoded %v != want %v", decoded, paths)
			}
			if usedDir != wantDir {
				t.Fatalf("usedDir=%v want %v; raw=%s", usedDir, wantDir, bodies[0])
			}
			pathsOnly, _ := json.Marshal(struct {
				Paths []string `json:"paths"`
			}{Paths: paths})
			if wantDir {
				if len(bodies[0]) >= len(pathsOnly) {
					t.Fatalf("dir/names did not save bytes: %d >= %d (%s vs %s)", len(bodies[0]), len(pathsOnly), bodies[0], pathsOnly)
				}
				wantParent, _ := splitRel(paths[0])
				if dir != wantParent || len(names) != len(paths) {
					t.Fatalf("dir=%q names=%v", dir, names)
				}
			} else if !bytes.Equal(bodies[0], pathsOnly) {
				t.Fatalf("raw=%s, want exact paths %s", bodies[0], pathsOnly)
			}
		})
	}

	// Shared nonempty parent that saves bytes (including duplicates and special chars).
	runCase("shared nonempty parent saves bytes", []string{
		"thumbnails/ab/0001.jpg",
		"thumbnails/ab/0002.jpg",
		"thumbnails/ab/0003.jpg",
	}, true)
	runCase("shared parent with spaces plus ampersand and duplicate", []string{
		"2026/a + b & c/img 1.jpg",
		"2026/a + b & c/img 2.jpg",
		"2026/a + b & c/img 1.jpg",
	}, true)

	// Single item never saves bytes -> keeps exact paths.
	runCase("single item keeps paths", []string{
		"thumbnails/ab/0001.jpg",
	}, false)

	// Short shared parent or tie does not save bytes -> keeps exact paths.
	runCase("short shared parent does not save bytes", []string{
		"a/1.jpg",
		"a/2.jpg",
	}, false)
	// Exact tie: len("thumbnails/ab") == 13, 2 items -> 13+1 == 14 == overhead -> keeps paths.
	runCase("tie byte length keeps paths", []string{
		"thumbnails/ab/1.jpg",
		"thumbnails/ab/2.jpg",
	}, false)

	// Different parents -> keeps exact paths.
	runCase("different parents keep paths", []string{
		"thumbnails/ab/1.jpg",
		"thumbnails/cd/2.jpg",
		"thumbnails/ab/3.jpg",
	}, false)

	// Root-level files (empty parent) -> keeps exact paths.
	runCase("empty parent keeps paths", []string{
		"a.jpg",
		"b.jpg",
		"c.jpg",
	}, false)

	// Multi-chunk batch chooses independently per chunk.
	t.Run("chunked batch chooses per chunk", func(t *testing.T) {
		mu.Lock()
		rawBodies = nil
		mu.Unlock()
		paths := make([]string, maxBatchItems+2)
		for i := 0; i < maxBatchItems; i++ {
			paths[i] = fmt.Sprintf("thumbnails/ab/item-%03d.jpg", i)
		}
		paths[maxBatchItems] = "thumbnails/cd/x.jpg"
		paths[maxBatchItems+1] = "thumbnails/ef/y.jpg"
		if err := FetchBatch(context.Background(), d, paths, func(int, []byte, error) {}); err != nil {
			t.Fatal(err)
		}
		mu.Lock()
		bodies := append([][]byte(nil), rawBodies...)
		mu.Unlock()
		if len(bodies) != 2 {
			t.Fatalf("got %d chunks, want 2", len(bodies))
		}
		_, usedDir0, _, _ := decodeReq(t, bodies[0])
		_, usedDir1, _, _ := decodeReq(t, bodies[1])
		if !usedDir0 || usedDir1 {
			t.Fatalf("chunk formats: chunk0=%v chunk1=%v", usedDir0, usedDir1)
		}
	})
}
