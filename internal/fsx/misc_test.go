package fsx

import (
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"syscall"
	"testing"
	"time"
)

// The classification table of STORAGE.md 5.1.
func TestClassify(t *testing.T) {
	pe := func(e error) error { return &os.PathError{Op: "x", Path: "/p", Err: e} }
	for _, c := range []struct {
		err  error
		want Class
	}{
		{nil, ClassNone},
		{ErrOffline, ClassOffline},
		{ErrStalled, ClassOffline},
		{&Error{Op: "put", Kind: ErrOffline, Err: errors.New("marker missing")}, ClassOffline},
		{pe(syscall.EIO), ClassRetryable},
		{pe(syscall.ENOTCONN), ClassRetryable},
		{pe(syscall.ESTALE), ClassRetryable},
		{pe(syscall.ETIMEDOUT), ClassRetryable},
		{pe(syscall.ENOSPC), ClassRetryable},
		{ErrShortWrite, ClassRetryable},
		{io.ErrShortWrite, ClassRetryable},
		{ErrShortRead, ClassRetryable},
		{fmt.Errorf("wrapped: %w", ErrShortRead), ClassRetryable},
		{ErrExists, ClassPermanent},
		{ErrNotExist, ClassPermanent},
		{ErrBadPath, ClassPermanent},
		{pe(syscall.EXDEV), ClassPermanent},
		{&Error{Op: "rename", Kind: ErrRenameFailed, Err: pe(syscall.EIO)}, ClassPermanent}, // any failed rename
		{pe(syscall.EACCES), ClassPermanent},
		{pe(syscall.EPERM), ClassPermanent},
		{pe(syscall.EROFS), ClassPermanent},
		{pe(syscall.ENAMETOOLONG), ClassPermanent},
		{errors.New("something else"), ClassPermanent},
		{pe(syscall.EBUSY), ClassPermanent},
	} {
		if got := Classify(c.err); got != c.want {
			t.Errorf("Classify(%v) = %s, want %s", c.err, got, c.want)
		}
	}
}

func TestBackoff(t *testing.T) {
	want := []time.Duration{5 * time.Second, 10 * time.Second, 20 * time.Second, 40 * time.Second, 80 * time.Second,
		160 * time.Second, 320 * time.Second, 10 * time.Minute, 10 * time.Minute}
	for i, w := range want {
		if got := BackoffBase(i + 1); got != w {
			t.Errorf("attempt %d: %s, want %s", i+1, got, w)
		}
	}
	if BackoffBase(1000) != 10*time.Minute || BackoffBase(0) != 5*time.Second {
		t.Fatal("bounds")
	}
	if Backoff(1, 0) != 4*time.Second || Backoff(1, 0.5) != 5*time.Second || Backoff(3, 1) != 24*time.Second {
		t.Fatal(Backoff(1, 0), Backoff(1, 0.5), Backoff(3, 1))
	}
	for i := 0; i < 1000; i++ {
		d := Jitter(2)
		if d < 8*time.Second || d > 12*time.Second {
			t.Fatal(d)
		}
	}
}

func TestValidRel(t *testing.T) {
	for _, ok := range []string{"a", "2026/2026-12 Kyoto/L1000123.DNG", "a/.hidden", ".okphotos/trash/2026-12-10/a/b",
		".okphotos/probe-0a1b2c3d/x", "a\\b", "名前/写真.jpg"} {
		if err := ValidRel(ok); err != nil {
			t.Errorf("%q: %v", ok, err)
		}
	}
	for _, bad := range []string{"", "/a", "a/", "a//b", ".", "..", "a/./b", "a/../b", ".okphotos", ".okphotos/root.json",
		".okphotos/x", "a\x00b", "\xff"} {
		if err := ValidRel(bad); !errors.Is(err, ErrBadPath) {
			t.Errorf("%q accepted", bad)
		}
	}
}

func TestPartAndTrashNames(t *testing.T) {
	if got := PartName("2026/a b/L1.DNG", 1234); got != "2026/a b/.L1.DNG.part-1234" {
		t.Fatal(got)
	}
	for _, c := range []struct {
		rel   string
		final string
		op    int64
		byOp  bool
		ok    bool
	}{
		{"2026/.L1.DNG.part-1234", "2026/L1.DNG", 1234, true, true},
		{".x.part-xdeadbeef", "x", 0, false, true},
		{".x.part-xDEADBEEF", "", 0, false, false},
		{".x.part-", "", 0, false, false},
		{"x.part-1", "", 0, false, false},
		{"..part-1", "", 0, false, false},
		{".a.part-b.part-3", "a.part-b", 3, true, true},
		{".x.part-01", "", 0, false, false},
	} {
		final, op, byOp, ok := ParsePartName(c.rel)
		if final != c.final || op != c.op || byOp != c.byOp || ok != c.ok {
			t.Errorf("%q: %q %d %v %v", c.rel, final, op, byOp, ok)
		}
	}
	tok := randomToken()
	if _, _, byOp, ok := ParsePartName(partNameToken("a/b", tok)); !ok || byOp {
		t.Fatal(tok)
	}
	day := time.Date(2026, 12, 10, 8, 0, 0, 0, time.UTC)
	if TrashPath("2026/k/x.jpg", day) != ".okphotos/trash/2026-12-10/2026/k/x.jpg" ||
		TrashClashPath("2026/k/x.jpg", day, 9) != ".okphotos/trash/2026-12-10/2026/k/x.jpg.9" ||
		!IsTrashPath(TrashPath("x", day)) || ValidRel(TrashPath("2026/k/x.jpg", day)) != nil {
		t.Fatal("trash path")
	}
}

func TestCaseFolding(t *testing.T) {
	for _, c := range [][2]string{{"IMG.JPG", "img.jpg"}, {"ÉTÉ", "été"}, {"ΣΑΣ", "σας"}, {"K", "K"}, {"straße", "STRASSE"}} {
		same := c[0] != "straße"
		if SameName(c[0], c[1]) != same || (FoldName(c[0]) == FoldName(c[1])) != same {
			t.Errorf("%q vs %q", c[0], c[1])
		}
	}
	if SameName("é", "é") {
		t.Fatal("normalisation is not folding")
	}
}

func TestRootPath(t *testing.T) {
	_, err := ParseRootPath("relative/path")
	var rpe *RootPathError
	if !errors.As(err, &rpe) || rpe.Reason != ReasonNotAbsolute {
		t.Fatal(err)
	}
	p, _ := ParseRootPath("/mnt/okdisk/photos/")
	if p.String() != `fsx.RootPath("/mnt/okdisk/photos")` {
		t.Fatal(p.String())
	}
	// JSON round trip through a config struct.
	var cfg struct {
		Working RootPath `json:"working"`
		Unset   RootPath `json:"unset"`
	}
	if err := json.Unmarshal([]byte(`{"working":"/mnt/okdisk/photos/../photos","unset":""}`), &cfg); err != nil {
		t.Fatal(err)
	}
	if !cfg.Working.Equal(p) || !cfg.Unset.IsZero() {
		t.Fatal(cfg)
	}
	b, _ := json.Marshal(cfg)
	if string(b) != `{"working":"/mnt/okdisk/photos","unset":""}` {
		t.Fatal(string(b))
	}
	if err := json.Unmarshal([]byte(`{"working":"photos"}`), &cfg); err == nil {
		t.Fatal("relative accepted")
	}
	// flag.TextVar works too.
	fs := flag.NewFlagSet("x", flag.ContinueOnError)
	var fp RootPath
	fs.TextVar(&fp, "working", RootPath{}, "")
	if err := fs.Parse([]string{"-working", "/mnt/x"}); err != nil || fp.p != "/mnt/x" {
		t.Fatal(err, fp)
	}

	if !p.Contains("/mnt/okdisk/photos/2026/x.jpg") || !p.Contains("/mnt/okdisk/photos") || p.Contains("/mnt/okdisk/photos-picked") {
		t.Fatal("Contains")
	}
	if rel, ok := p.Rel("/mnt/okdisk/photos/2026/x.jpg"); !ok || rel != "2026/x.jpg" {
		t.Fatal(rel, ok)
	}
	if _, ok := p.Rel("/mnt/okdisk/photos"); ok {
		t.Fatal("root itself has no rel")
	}
}

func TestCheckRoots(t *testing.T) {
	base := t.TempDir()
	mk := func(rel string) RootPath {
		os.MkdirAll(filepath.Join(base, rel), 0o755)
		p, _ := ParseRootPath(filepath.Join(base, rel))
		return p
	}
	w, pk, bk := mk("photos"), mk("photos-picked"), mk("backup")
	ok := map[Role]RootPath{RoleWorking: w, RolePicked: pk, RoleBackup: bk}
	if err := CheckRoots(ok, filepath.Join(base, "state"), filepath.Join(base, "cache")); err != nil {
		t.Fatal(err)
	}
	reason := func(err error) string {
		var rpe *RootPathError
		if errors.As(err, &rpe) {
			return rpe.Reason
		}
		return fmt.Sprint(err)
	}
	if r := reason(CheckRoots(map[Role]RootPath{RoleWorking: w, RolePicked: w})); r != ReasonOverlap {
		t.Fatal(r)
	}
	if r := reason(CheckRoots(map[Role]RootPath{RoleWorking: w, RolePicked: mk("photos/picked")})); r != ReasonOverlap {
		t.Fatal(r)
	}
	if r := reason(CheckRoots(map[Role]RootPath{RoleWorking: mk("photos/sub"), RoleBackup: w})); r != ReasonOverlap {
		t.Fatal(r)
	}
	// The same directory through a symbolic link.
	os.Symlink(filepath.Join(base, "photos"), filepath.Join(base, "alias"))
	alias, _ := ParseRootPath(filepath.Join(base, "alias"))
	if r := reason(CheckRoots(map[Role]RootPath{RoleWorking: w, RolePicked: alias})); r != ReasonOverlap {
		t.Fatal(r)
	}
	if r := reason(CheckRoots(ok, filepath.Join(base, "photos/state"))); r != ReasonInsideState {
		t.Fatal(r)
	}
	if r := reason(CheckRoots(ok, base)); r != ReasonInsideState {
		t.Fatal(r)
	}
	if err := CheckRoots(map[Role]RootPath{RoleWorking: w, RolePicked: {}}); err != nil {
		t.Fatal("unset role", err)
	}
	if err := CheckRootDir(w); err != nil {
		t.Fatal(err)
	}
	if r := reason(CheckRootDir(mk("photos/../nope-" + "x/.."))); r != "" && r != ReasonNotFound && r != "<nil>" {
		t.Fatal(r)
	}
	missing, _ := ParseRootPath(filepath.Join(base, "missing"))
	if r := reason(CheckRootDir(missing)); r != ReasonNotFound {
		t.Fatal(r)
	}
	os.WriteFile(filepath.Join(base, "file"), nil, 0o644)
	file, _ := ParseRootPath(filepath.Join(base, "file"))
	if r := reason(CheckRootDir(file)); r != ReasonNotDir {
		t.Fatal(r)
	}
	if os.Getuid() != 0 {
		ro := mk("ro")
		os.Chmod(filepath.Join(base, "ro"), 0o555)
		defer os.Chmod(filepath.Join(base, "ro"), 0o755)
		if r := reason(CheckRootDir(ro)); r != ReasonNotWritable {
			t.Fatal(r)
		}
	}
}

func TestProbe(t *testing.T) {
	d := newRoot(t)
	res := d.Probe(ProbeOptions{LargeSize: 3*BlockSize + 7})
	if !res.OK {
		b, _ := json.MarshalIndent(res, "", " ")
		t.Fatalf("%s", b)
	}
	var names []string
	for _, s := range res.Steps {
		names = append(names, s.Name)
	}
	want := "[mkdir put_small put_large fetch_small fetch_large mtime rename remove free_space]"
	if fmt.Sprint(names) != want {
		t.Fatal(names)
	}
	if !res.MtimeKept || res.WriteMBps == nil || res.ReadMBps == nil || res.FreeBytesHint == nil || res.Step("put_large").Bytes != 3*BlockSize+7 {
		t.Fatalf("%+v", res)
	}
	if entries, _ := os.ReadDir(scratch(d, ".okphotos")); len(entries) != 1 {
		t.Fatalf("probe left %v", entries)
	}
	b, _ := json.Marshal(res)
	var m map[string]any
	json.Unmarshal(b, &m)
	for _, k := range []string{"path", "role", "at", "ok", "steps", "write_mbps", "read_mbps", "free_bytes_hint"} {
		if _, ok := m[k]; !ok {
			t.Errorf("probe JSON lacks %s: %s", k, b)
		}
	}
}

func TestProbeFailures(t *testing.T) {
	// A refused rename fails the probe; later steps are omitted; the directory is cleaned up.
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultRefuseRename, Method: "rename"}}})
	res := f.Probe(ProbeOptions{LargeSize: 100})
	if res.OK || res.Steps[len(res.Steps)-1].Name != "rename" || res.Step("rename").Error == nil {
		t.Fatalf("%+v", res)
	}
	if entries, _ := os.ReadDir(f.abs(".okphotos")); len(entries) != 1 {
		t.Fatalf("probe left %v", entries)
	}
	// A lost write is caught by the read-back.
	f = newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultLoseWrite, Path: "**", Lose: "short", Nth: 2}}})
	res = f.Probe(ProbeOptions{LargeSize: 2 * BlockSize})
	if res.OK || res.Step("fetch_large") != nil && res.Step("fetch_large").OK {
		t.Fatalf("%+v", res)
	}
	// mtime not kept is informational.
	f = newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultError, Step: "put.mtime", Errno: "EPERM"}}})
	res = f.Probe(ProbeOptions{LargeSize: 100})
	if !res.OK || res.MtimeKept || res.Step("mtime").OK {
		t.Fatalf("%+v", res)
	}
	// An offline root fails at the first step.
	cfg := testConfig(t)
	d, _ := Open(cfg)
	res = d.Probe(ProbeOptions{LargeSize: 100})
	if res.OK || len(res.Steps) != 1 {
		t.Fatalf("%+v", res)
	}
	if entries, _ := os.ReadDir(cfg.Path.p); len(entries) != 0 {
		t.Fatal("probe wrote into an offline root")
	}
}
