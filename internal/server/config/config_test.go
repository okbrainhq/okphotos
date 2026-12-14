package config

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"sync"
	"testing"
)

func dirs(t *testing.T) (state, cache string) {
	t.Helper()
	base, err := filepath.EvalSymlinks(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	state, cache = filepath.Join(base, "state"), filepath.Join(base, "cache")
	for _, d := range []string{state, cache} {
		if err := os.Mkdir(d, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	return state, cache
}

func ptr(s string) *string { return &s }

func TestOpenCreatesDefaults(t *testing.T) {
	state, cache := dirs(t)
	s, err := openWithFreeSpace(state, cache, func(string) (int64, error) { return 100 * GB, nil })
	if err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(state, FileName))
	if err != nil {
		t.Fatal(err)
	}
	st, _ := os.Stat(filepath.Join(state, FileName))
	if st.Mode().Perm() != 0o600 {
		t.Errorf("config.json mode %v", st.Mode().Perm())
	}
	var generic map[string]any
	if err := json.Unmarshal(raw, &generic); err != nil {
		t.Fatal(err)
	}
	roots := generic["roots"].(map[string]any)
	if len(roots) != 3 || roots["working"] != nil || roots["picked"] != nil || roots["backup"] != nil {
		t.Fatalf("roots: %v", roots)
	}
	// The settings object has exactly the shape of docs/API.md section 10.
	want := `{"apply":{"policy":"manual","at":"02:00","idle_minutes":15},"auto_demote":false,"verify":"hash",` +
		`"transfers_per_root":2,"watchdog_seconds":30,"cache":{"originals_cap_bytes":0,` +
		`"previews_cap_bytes":1000000000,"embedded_cap_bytes":0,"proxies_cap_bytes":1000000000,` +
		`"inbox_min_free_bytes":20000000000},"backup":{"schedule":{"mode":"daily","at":"03:00",` +
		`"interval_minutes":null,"after_apply":false},"retention":{"daily":7,"weekly":4,"monthly":12}},` +
		`"deep_verify":{"mode":"off","at":"01:00","slice_minutes":60}}`
	got, _ := json.Marshal(s.Get().Settings)
	if string(got) != want {
		t.Fatalf("default settings\n got %s\nwant %s", got, want)
	}
	if !reflect.DeepEqual(s.Get(), Default()) {
		t.Fatal("Get differs from Default")
	}
	// Reopening reads the same file.
	s2, err := Open(state, cache)
	if err != nil || !reflect.DeepEqual(s2.Get(), s.Get()) {
		t.Fatalf("reopen: %v", err)
	}
}

func TestInitialInboxReserve(t *testing.T) {
	for _, tc := range []struct{ free, want int64 }{
		{0, GiB}, {8 * GB, 2 * GB}, {100 * GB, 20 * GB},
	} {
		state, cache := dirs(t)
		s, err := openWithFreeSpace(state, cache, func(path string) (int64, error) {
			if path != state {
				t.Fatalf("measured %s instead of STATE", path)
			}
			return tc.free, nil
		})
		if err != nil {
			t.Fatal(err)
		}
		if got := s.Get().Settings.Cache.InboxMinFreeBytes; got != tc.want {
			t.Fatalf("free %d: reserve %d, want %d", tc.free, got, tc.want)
		}
		if _, err := s.Update(func(f *File) error {
			f.Settings.Cache.InboxMinFreeBytes = 3 * GB
			return nil
		}); err != nil {
			t.Fatal(err)
		}
		reopened, err := Open(state, cache)
		if err != nil {
			t.Fatal(err)
		}
		if reopened.Get().Settings.Cache.InboxMinFreeBytes != 3*GB {
			t.Fatal("saved reserve changed")
		}
	}
}

func TestUpdateIsAtomicAndValidated(t *testing.T) {
	state, cache := dirs(t)
	s, _ := Open(state, cache)
	roots := t.TempDir()
	w, p, b := filepath.Join(roots, "w"), filepath.Join(roots, "p"), filepath.Join(roots, "b")
	f, err := s.Update(func(f *File) error {
		f.Roots.Set("working", w)
		f.Roots.Set("picked", p)
		f.Roots.Set("backup", b)
		f.Settings.Apply.Policy = "idle"
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if f.Roots.Get("picked") != p || f.Settings.Apply.Policy != "idle" {
		t.Fatalf("updated: %+v", f)
	}
	before, _ := os.ReadFile(s.Path())

	// An invalid change leaves memory and disk alone.
	_, err = s.Update(func(f *File) error { f.Settings.TransfersPerRoot = 9; return nil })
	var fe *FieldError
	if !errors.As(err, &fe) || fe.Param != "transfers_per_root" {
		t.Fatalf("invalid update: %v", err)
	}
	_, err = s.Update(func(f *File) error { f.Roots.Set("backup", w); return nil })
	if !errors.As(err, &fe) || fe.Reason != "overlap" || fe.Param != "backup" {
		t.Fatalf("overlapping roots: %v", err)
	}
	_, err = s.Update(func(f *File) error { return errors.New("caller says no") })
	if err == nil || err.Error() != "caller says no" {
		t.Fatalf("fn error: %v", err)
	}
	after, _ := os.ReadFile(s.Path())
	if string(before) != string(after) || s.Get().Settings.TransfersPerRoot != 2 || s.Get().Roots.Get("backup") != b {
		t.Fatal("a failed update changed the config")
	}
	// The returned and stored values are copies.
	g := s.Get()
	*g.Roots.Working = "/elsewhere"
	if s.Get().Roots.Get("working") != w {
		t.Fatal("Get returned shared memory")
	}
	// No temporary files are left behind, and a stale one from a crash is removed at Open.
	if m, _ := filepath.Glob(filepath.Join(state, ".config.json.tmp-*")); len(m) != 0 {
		t.Fatalf("temporary files: %v", m)
	}
	_ = os.WriteFile(filepath.Join(state, ".config.json.tmp-42"), []byte("{"), 0o600)
	s2, err := Open(state, cache)
	if err != nil || s2.Get().Roots.Get("working") != w {
		t.Fatalf("reopen: %v", err)
	}
	if _, err := os.Stat(filepath.Join(state, ".config.json.tmp-42")); !os.IsNotExist(err) {
		t.Fatal("stale temporary file kept")
	}
}

// Concurrent updates never lose a change and every reader sees a complete file.
func TestConcurrentUpdates(t *testing.T) {
	state, cache := dirs(t)
	s, _ := Open(state, cache)
	var wg sync.WaitGroup
	for i := 0; i < 20; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			_, err := s.Update(func(f *File) error { f.Settings.Apply.IdleMinutes++; return nil })
			if err != nil {
				t.Error(err)
			}
		}()
		wg.Add(1)
		go func() {
			defer wg.Done()
			raw, err := os.ReadFile(s.Path())
			if err != nil {
				t.Error(err)
				return
			}
			if _, err := decodeStrict(raw); err != nil {
				t.Errorf("reader saw a partial file: %v", err)
			}
		}()
	}
	wg.Wait()
	if got := s.Get().Settings.Apply.IdleMinutes; got != 35 {
		t.Fatalf("idle_minutes = %d, want 35", got)
	}
	s2, _ := Open(state, cache)
	if s2.Get().Settings.Apply.IdleMinutes != 35 {
		t.Fatal("disk differs from memory")
	}
}

func TestOpenRefusesBadFiles(t *testing.T) {
	for name, body := range map[string]string{
		"unknown key":   `{"version":1,"roots":{"working":null,"picked":null,"backup":null},"settings":` + defaultSettingsJSON(t) + `,"extra":1}`,
		"wrong version": `{"version":2,"roots":{"working":null,"picked":null,"backup":null},"settings":` + defaultSettingsJSON(t) + `}`,
		"bad value":     `{"version":1,"roots":{"working":null,"picked":null,"backup":null},"settings":` + strings.Replace(defaultSettingsJSON(t), `"manual"`, `"sometimes"`, 1) + `}`,
		"relative root": `{"version":1,"roots":{"working":"photos","picked":null,"backup":null},"settings":` + defaultSettingsJSON(t) + `}`,
		"not json":      `{"version":1,`,
		"trailing data": `{"version":1,"roots":{"working":null,"picked":null,"backup":null},"settings":` + defaultSettingsJSON(t) + `} {}`,
	} {
		t.Run(name, func(t *testing.T) {
			state, cache := dirs(t)
			path := filepath.Join(state, FileName)
			if err := os.WriteFile(path, []byte(body), 0o600); err != nil {
				t.Fatal(err)
			}
			_, err := Open(state, cache)
			if err == nil || !strings.Contains(err.Error(), path) {
				t.Fatalf("Open accepted it or did not name the file: %v", err)
			}
			if raw, _ := os.ReadFile(path); string(raw) != body {
				t.Fatal("a refused config.json was rewritten")
			}
		})
	}
}

func defaultSettingsJSON(t *testing.T) string {
	b, err := json.Marshal(DefaultSettings())
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func TestSettingsMerge(t *testing.T) {
	base := DefaultSettings()
	got, err := base.Merge([]byte(`{"apply":{"policy":"scheduled"},"backup":{"schedule":{"mode":"interval","interval_minutes":60}},"auto_demote":true}`))
	if err != nil {
		t.Fatal(err)
	}
	if got.Apply.Policy != "scheduled" || got.Apply.At != "02:00" || got.Apply.IdleMinutes != 15 || !got.AutoDemote ||
		got.Backup.Schedule.Mode != "interval" || *got.Backup.Schedule.IntervalMinutes != 60 || got.Backup.Schedule.At != "03:00" {
		t.Fatalf("merged: %+v", got)
	}
	if base.Apply.Policy != "manual" {
		t.Fatal("Merge changed its receiver")
	}
	back, err := got.Merge([]byte(`{"backup":{"schedule":{"mode":"daily","interval_minutes":null}}}`))
	if err != nil || back.Backup.Schedule.IntervalMinutes != nil {
		t.Fatalf("null back: %+v %v", back.Backup.Schedule, err)
	}
	big, err := base.Merge([]byte(`{"cache":{"originals_cap_bytes":9007199254740993}}`))
	if err != nil || big.Cache.OriginalsCapBytes != 9007199254740993 {
		t.Fatalf("large integer lost precision: %d %v", big.Cache.OriginalsCapBytes, err)
	}
	zero, err := base.Merge([]byte(`{"cache":{"originals_cap_bytes":0,"previews_cap_bytes":0,"embedded_cap_bytes":0,"proxies_cap_bytes":0}}`))
	if err != nil || zero.Cache.OriginalsCapBytes != 0 || zero.Cache.PreviewsCapBytes != 0 ||
		zero.Cache.EmbeddedCapBytes != 0 || zero.Cache.ProxiesCapBytes != 0 {
		t.Fatalf("zero caps rejected: %+v %v", zero.Cache, err)
	}
	for body, param := range map[string]string{
		`{"apply":{"policy":"never"}}`:                          "apply.policy",
		`{"apply":{"at":"24:00"}}`:                              "apply.at",
		`{"apply":{"at":"2:00"}}`:                               "apply.at",
		`{"apply":{"idle_minutes":0}}`:                          "apply.idle_minutes",
		`{"apply":{"idle_minutes":1.5}}`:                        "apply.idle_minutes",
		`{"apply":{"idle_minutes":"5"}}`:                        "apply.idle_minutes",
		`{"apply":{"speed":1}}`:                                 "apply.speed",
		`{"apply":"manual"}`:                                    "apply",
		`{"verify":{"x":1}}`:                                    "verify",
		`{"colour":"red"}`:                                      "colour",
		`{"transfers_per_root":0}`:                              "transfers_per_root",
		`{"watchdog_seconds":601}`:                              "watchdog_seconds",
		`{"cache":{"previews_cap_bytes":-1}}`:                   "cache.previews_cap_bytes",
		`{"cache":{"originals_cap_bytes":-1}}`:                  "cache.originals_cap_bytes",
		`{"cache":{"inbox_min_free_bytes":1000}}`:               "cache.inbox_min_free_bytes",
		`{"cache":{"inbox_min_free_bytes":-1}}`:                 "cache.inbox_min_free_bytes",
		`{"backup":{"schedule":{"mode":"interval"}}}`:           "backup.schedule.interval_minutes",
		`{"backup":{"schedule":{"interval_minutes":14}}}`:       "backup.schedule.interval_minutes",
		`{"backup":{"retention":{"daily":0}}}`:                  "backup.retention.daily",
		`{"backup":{"retention":{"monthly":1201}}}`:             "backup.retention.monthly",
		`{"deep_verify":{"mode":"weekly"}}`:                     "deep_verify.mode",
		`{"deep_verify":{"slice_minutes":4}}`:                   "deep_verify.slice_minutes",
		`{"auto_demote":"yes"}`:                                 "auto_demote",
		`{"backup":{"schedule":{"after_apply":null,"at":"x"}}}`: "backup.schedule.at",
	} {
		_, err := base.Merge([]byte(body))
		var fe *FieldError
		if !errors.As(err, &fe) || fe.Param != param || fe.Message == "" {
			t.Errorf("%s: %v (param %q), want param %s", body, err, paramOf(err), param)
		}
	}
	if _, err := base.Merge([]byte(`[1]`)); err == nil {
		t.Error("array accepted")
	}
}

func paramOf(err error) string {
	var fe *FieldError
	if errors.As(err, &fe) {
		return fe.Param
	}
	return ""
}

func TestOriginalsCapFor(t *testing.T) {
	for _, free := range []int64{1000 * GB, 200 * GB, 0} {
		if got := OriginalsCapFor(free); got != 0 {
			t.Errorf("OriginalsCapFor(%d) = %d, want 0", free, got)
		}
	}
}

func TestValidateRoots(t *testing.T) {
	state, cache := dirs(t)
	base := t.TempDir()
	r := func(w, p, b string) Roots {
		var out Roots
		out.Set("working", w)
		out.Set("picked", p)
		out.Set("backup", b)
		return out
	}
	ok := []Roots{
		{},
		r(base+"/w", "", ""),
		r(base+"/w", base+"/p", base+"/b"),
		r(base+"/w", base+"/w2", base+"/b"), // prefix of a name is not containment
		r("/mnt/offline/photos", "/mnt/offline/picked", "/mnt/offline/backup"),
	}
	for _, roots := range ok {
		if err := ValidateRoots(roots, state, cache); err != nil {
			t.Errorf("%+v: %v", roots, err)
		}
	}
	bad := []struct {
		roots         Roots
		param, reason string
	}{
		{r("photos", "", ""), "working", "not_absolute"},
		{r(base+"/w/", "", ""), "working", "not_absolute"},
		{r(base+"/w/../p", "", ""), "working", "not_absolute"},
		{Roots{Picked: ptr("")}, "picked", "not_absolute"},
		{r(base+"/w", base+"/w", base+"/b"), "picked", "overlap"},
		{r(base+"/w", base+"/w/picked", base+"/b"), "picked", "overlap"},
		{r(base+"/w/backup", base+"/p", base+"/w"), "backup", "overlap"},
		{r(state+"/photos", "", ""), "working", "inside_state"},
		{r("", cache, ""), "picked", "inside_state"},
		{r("", "", filepath.Dir(state)), "backup", "inside_state"}, // STATE inside the root
	}
	for _, c := range bad {
		err := ValidateRoots(c.roots, state, cache)
		var fe *FieldError
		if !errors.As(err, &fe) || fe.Param != c.param || fe.Reason != c.reason {
			t.Errorf("%+v: got %v, want %s/%s", c.roots, err, c.param, c.reason)
		}
	}
}

func TestNestedResolvesSymlinks(t *testing.T) {
	base, _ := filepath.EvalSymlinks(t.TempDir())
	real := filepath.Join(base, "real")
	_ = os.MkdirAll(filepath.Join(real, "sub"), 0o700)
	link := filepath.Join(base, "link")
	if err := os.Symlink(real, link); err != nil {
		t.Skip(err)
	}
	if !Nested(link+"/sub", real) || !Nested(real, link) || !Nested(link+"/missing/deeper", real) {
		t.Error("symlinked paths not seen as nested")
	}
	if Nested(filepath.Join(base, "realx"), real) {
		t.Error("sibling with a common prefix seen as nested")
	}
}

func TestValidateDirs(t *testing.T) {
	base := t.TempDir()
	_ = os.Mkdir(filepath.Join(base, "s"), 0o700)
	_ = os.Mkdir(filepath.Join(base, "c"), 0o700)
	if err := ValidateDirs(filepath.Join(base, "s"), filepath.Join(base, "c")); err != nil {
		t.Fatalf("siblings: %v", err)
	}
	for _, c := range [][2]string{{base, base}, {base, base + "/cache"}, {base + "/state", base}} {
		if err := ValidateDirs(c[0], c[1]); err == nil {
			t.Errorf("%v accepted", c)
		}
	}
	if err := CheckLocal(base); err != nil {
		t.Errorf("temp dir not local: %v", err)
	}
}

func TestPrepareDirAndDefaults(t *testing.T) {
	got, err := PrepareDir(filepath.Join(t.TempDir(), "a", "b"))
	if err != nil {
		t.Fatal(err)
	}
	st, err := os.Stat(got)
	if err != nil || !st.IsDir() || st.Mode().Perm()&0o077 != 0 || !filepath.IsAbs(got) {
		t.Fatalf("PrepareDir: %v %v", st, err)
	}
	f := filepath.Join(t.TempDir(), "file")
	_ = os.WriteFile(f, nil, 0o600)
	if _, err := PrepareDir(f); err == nil {
		t.Error("a file accepted as a directory")
	}
	for _, d := range []string{DefaultStateDir(), DefaultCacheDir()} {
		if !filepath.IsAbs(d) || !strings.Contains(strings.ToLower(d), "okphotos") {
			t.Errorf("unexpected default directory %q", d)
		}
	}
	if Nested(DefaultStateDir(), DefaultCacheDir()) {
		t.Error("the default directories are nested")
	}
}

// One daemon per state directory: the second lock is refused while the first is held, and the
// directory is free again after Release.
func TestLock(t *testing.T) {
	dir := t.TempDir()
	first, err := Lock(dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Lock(dir); !errors.Is(err, ErrLocked) {
		t.Fatalf("second lock: %v", err)
	}
	other, err := Lock(t.TempDir())
	if err != nil {
		t.Fatalf("another state directory: %v", err)
	}
	_ = other.Release()
	if err := first.Release(); err != nil {
		t.Fatal(err)
	}
	_ = first.Release() // idempotent
	again, err := Lock(dir)
	if err != nil {
		t.Fatalf("after release: %v", err)
	}
	if err := again.Release(); err != nil {
		t.Fatal(err)
	}
}

func TestPreviewsRootConfig(t *testing.T) {
	state, cache := dirs(t)
	base := t.TempDir()

	// Legacy 3-root config.json (no "previews" field) loads cleanly with Previews == nil.
	legacy := `{"version":1,"roots":{"working":"` + filepath.Join(base, "w") + `","picked":"` + filepath.Join(base, "p") + `","backup":"` + filepath.Join(base, "b") + `"},"settings":` + defaultSettingsJSON(t) + `}`
	if err := os.WriteFile(filepath.Join(state, FileName), []byte(legacy), 0o600); err != nil {
		t.Fatal(err)
	}
	s, err := Open(state, cache)
	if err != nil {
		t.Fatalf("legacy 3-root config: %v", err)
	}
	if s.Get().Roots.Previews != nil || s.Get().Roots.Get("previews") != "" {
		t.Fatalf("expected unset previews, got %+v", s.Get().Roots)
	}

	// Setting an okdisk:// previews root persists and reloads.
	uri := "okdisk://nas:8773/Photos/previews"
	f, err := s.Update(func(f *File) error {
		f.Roots.Set("previews", uri)
		return nil
	})
	if err != nil || f.Roots.Get("previews") != uri {
		t.Fatalf("set previews okdisk: %+v %v", f.Roots, err)
	}
	s2, err := Open(state, cache)
	if err != nil || s2.Get().Roots.Get("previews") != uri {
		t.Fatalf("reopen previews okdisk: %v", err)
	}

	// Validation: empty string, invalid URI, overlap with other roots (local & okdisk), inside STATE/CACHE, temp_dir overlap.
	for _, tc := range []struct {
		name          string
		roots         Roots
		param, reason string
	}{
		{"empty previews", Roots{Previews: ptr("")}, "previews", "not_absolute"},
		{"relative previews", Roots{Previews: ptr("previews")}, "previews", "not_absolute"},
		{"bad okdisk previews", Roots{Previews: ptr("okdisk://nas/P/..")}, "previews", "not_absolute"},
		{"overlap with working", Roots{Working: ptr(base + "/w"), Previews: ptr(base + "/w/previews")}, "previews", "overlap"},
		{"overlap with backup okdisk", Roots{Backup: ptr("okdisk://nas/Photos"), Previews: ptr("okdisk://NAS:8773/Photos/previews")}, "previews", "overlap"},
		{"inside STATE", Roots{Previews: ptr(filepath.Join(state, "previews"))}, "previews", "inside_state"},
		{"contains CACHE", Roots{Previews: ptr(filepath.Dir(cache))}, "previews", "inside_state"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			err := ValidateRoots(tc.roots, state, cache)
			var fe *FieldError
			if !errors.As(err, &fe) || fe.Param != tc.param || fe.Reason != tc.reason {
				t.Fatalf("got %v, want %s/%s", err, tc.param, tc.reason)
			}
		})
	}
	if err := ValidateTempDirPath(ptr(filepath.Join(base, "prev", "tmp")), state, cache, Roots{Previews: ptr(filepath.Join(base, "prev"))}); err == nil {
		t.Fatal("temp_dir overlapping previews accepted")
	}

	// Unsetting previews omits it from config.json again.
	if _, err := s2.Update(func(f *File) error { f.Roots.Set("previews", ""); return nil }); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(state, FileName))
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if err := json.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	if _, exists := doc["roots"].(map[string]any)["previews"]; exists {
		t.Fatalf("unset previews should be omitted from config.json: %s", raw)
	}
}
