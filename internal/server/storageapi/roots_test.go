package storageapi_test

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"

	"okphotos/internal/fsx"
)

func (e *env) rootsBody(over map[string]any) map[string]any {
	b := map[string]any{"working": e.roots["working"], "picked": e.roots["picked"], "backup": e.roots["backup"]}
	for k, v := range over {
		if v == nil {
			delete(b, k)
		} else {
			b[k] = v
		}
	}
	return b
}

// PUT /api/storage/roots: every rule of docs/API.md 8.1 and its error.
func TestPutRootsErrors(t *testing.T) {
	e := newEnv(t, envOpt{})
	file := filepath.Join(e.dir, "a-file")
	os.WriteFile(file, []byte("x"), 0o600)
	cases := []struct {
		name   string
		over   map[string]any
		status int
		code   string
		param  string
		reason string
	}{
		{"missing role", map[string]any{"picked": nil}, 400, "bad_request", "picked", ""},
		{"wrong type", map[string]any{"backup": 7}, 400, "bad_request", "backup", ""},
		{"relative", map[string]any{"working": "photos"}, 400, "root_invalid", "working", "not_absolute"},
		{"not clean", map[string]any{"working": e.roots["working"] + "/"}, 400, "root_invalid", "working", "not_absolute"},
		{"missing", map[string]any{"picked": filepath.Join(e.dir, "nope")}, 400, "root_invalid", "picked", "not_found"},
		{"file", map[string]any{"backup": file}, 400, "root_invalid", "backup", "not_dir"},
		{"same", map[string]any{"picked": e.roots["working"]}, 400, "root_invalid", "picked", "overlap"},
		{"nested", map[string]any{"picked": e.roots["working"]}, 400, "root_invalid", "picked", "overlap"},
		{"contains STATE", map[string]any{"backup": e.dir}, 400, "root_invalid", "", "overlap"},
		{"unknown field", map[string]any{"extra": true}, 400, "bad_request", "extra", ""},
	}
	sub := filepath.Join(e.roots["working"], "sub")
	os.MkdirAll(sub, 0o700)
	cases[7].over = map[string]any{"picked": sub}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			m := e.fails(c.status, c.code, "PUT", "/api/storage/roots", e.rootsBody(c.over))
			if c.param != "" {
				wantParam(t, m, c.param)
			}
			if c.reason != "" && m["reason"] != c.reason {
				t.Fatalf("reason %v, want %s: %v", m["reason"], c.reason, m)
			}
		})
	}
	// A root containing STATE (and CACHE) is refused as inside_state or overlap; the scratch
	// layout puts the roots beside STATE, so check the rule with a root that holds STATE.
	m := e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"backup": e.state}))
	if m["reason"] != "inside_state" {
		t.Fatalf("STATE as a root: %v", m)
	}
	// No markers and no create_markers: 409 marker_missing with every role.
	m = e.fails(409, "marker_missing", "PUT", "/api/storage/roots", e.rootsBody(nil))
	if roles, _ := json.Marshal(m["roles"]); string(roles) != `["working","picked","backup"]` {
		t.Fatalf("roles: %s", roles)
	}
	// Another library's marker: 409 root_foreign.
	other := filepath.Join(e.dir, "other")
	os.MkdirAll(other, 0o700)
	var p fsx.RootPath
	p.UnmarshalText([]byte(other))
	if _, err := fsx.InitRoot(fsx.Config{Path: p, LibraryID: fsx.NewLibraryID(), Role: fsx.RoleWorking}); err != nil {
		t.Fatal(err)
	}
	m = e.fails(409, "root_foreign", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"working": other, "create_markers": true}))
	if roles, _ := json.Marshal(m["roles"]); string(roles) != `["working"]` {
		t.Fatalf("roles: %s", roles)
	}
	// Nothing was written anywhere, and there is still no library.
	for _, role := range []string{"working", "picked", "backup"} {
		if _, err := os.Stat(filepath.Join(e.roots[role], ".okphotos")); err == nil {
			t.Fatalf("marker written into %s after a refused PUT", role)
		}
	}
	if e.ok(200, "GET", "/api/storage/roots", nil)["library_id"] != nil {
		t.Fatal("library created by a refused PUT")
	}

	// Success creates the library and probes each configured root; optional previews stays unset.
	roots := e.setRoots()
	for _, r := range roots["roots"].([]any) {
		rm := r.(map[string]any)
		if rm["role"] == "previews" {
			if rm["state"] != "unset" || rm["path"] != nil || rm["probe"] != nil {
				t.Fatalf("expected unset previews root: %v", rm)
			}
			continue
		}
		pr := rm["probe"].(map[string]any)
		if pr["ok"] != true || pr["role"] != rm["role"] || pr["path"] != rm["path"] || len(pr["steps"].([]any)) < 8 {
			t.Fatalf("probe: %v", pr)
		}
	}
	if st := e.ok(200, "GET", "/api/status", nil)["library"]; st == nil {
		t.Fatal("no library in status")
	}
	again := e.ok(200, "PUT", "/api/storage/roots", e.rootsBody(nil))
	if len(again["probe_jobs"].([]any)) != 0 {
		t.Fatalf("probe_jobs of an unchanged PUT: %v", again)
	}
	// The probe left nothing behind on the roots.
	for _, role := range []string{"working", "picked", "backup"} {
		ents, _ := os.ReadDir(filepath.Join(e.roots[role], ".okphotos"))
		for _, en := range ents {
			if en.Name() != "root.json" {
				t.Fatalf("%s: left in .okphotos: %s", role, en.Name())
			}
		}
	}

	// With assets on the working root, a new path without its marker is root_in_use; the same
	// root under another mount point (marker included) is accepted.
	writeJPEGs(t, filepath.Join(e.dir, "src", "a"), 1, 5)
	e.importDir(filepath.Join(e.dir, "src"), "In")
	empty := filepath.Join(e.dir, "empty")
	os.MkdirAll(empty, 0o700)
	m = e.fails(409, "root_in_use", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"working": empty, "create_markers": true}))
	if roles, _ := json.Marshal(m["roles"]); string(roles) != `["working"]` {
		t.Fatalf("roles: %s", roles)
	}
	moved := filepath.Join(e.dir, "moved")
	if err := os.Rename(e.roots["working"], moved); err != nil {
		t.Fatal(err)
	}
	body := e.ok(200, "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"working": moved}))
	if len(body["probe_jobs"].([]any)) != 1 {
		t.Fatalf("probe after a move: %v", body)
	}
	e.waitDone(body["probe_jobs"].([]any)[0].(map[string]any)["job_id"].(string))
	e.roots["working"] = moved
	if st := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)[0].(map[string]any); st["state"] != "online" ||
		st["assets"].(float64) != 1 || st["path"] != moved {
		t.Fatalf("moved working root: %v", st)
	}
	// The backup root may move to an empty folder (no assets are stored there).
	nb := filepath.Join(e.dir, "newbackup")
	os.MkdirAll(nb, 0o700)
	body = e.ok(200, "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"backup": nb, "create_markers": true}))
	// The probe writes under .okphotos. Finish it before removing the scratch root.
	for _, pj := range body["probe_jobs"].([]any) {
		e.waitDone(pj.(map[string]any)["job_id"].(string))
	}
	if _, err := os.Stat(filepath.Join(nb, ".okphotos", "root.json")); err != nil {
		t.Fatal(err)
	}
	// The catalog carries the paths (STORAGE.md 7.1).
	cfg, _ := os.ReadFile(filepath.Join(e.state, "config.json"))
	var f struct{ Roots map[string]string }
	json.Unmarshal(cfg, &f)
	if f.Roots["backup"] != nb || f.Roots["working"] != moved {
		t.Fatalf("config.json roots: %v", f.Roots)
	}
}

func TestPutRootsMarkerWriteFailure(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root can write a read-only directory")
	}
	e := newEnv(t, envOpt{})
	// The root itself passes the writable check, but creating the temp file fails.
	dir := filepath.Join(e.roots["working"], fsx.MarkerDir)
	if err := os.Mkdir(dir, 0o500); err != nil {
		t.Fatal(err)
	}
	m := e.fails(500, "internal_error", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"create_markers": true}))
	wantParam(t, m, "working")
	msg := m["message"].(string)
	logs := e.logs.String()
	if !strings.Contains(msg, "put.create") || !strings.Contains(msg, syscall.EACCES.Error()) || strings.Contains(msg, e.dir) {
		t.Fatalf("marker write message: %s", msg)
	}
	if !strings.Contains(logs, dir) || !strings.Contains(logs, "init working:.okphotos/root.json [put.create]") ||
		!strings.Contains(logs, syscall.EACCES.Error()) || strings.Contains(logs, "root offline: marker missing") {
		t.Fatalf("marker write log: %s", logs)
	}
	before := e.ok(200, "GET", "/api/storage/roots", nil)
	for _, r := range before["roots"].([]any) {
		if r.(map[string]any)["state"] != "unset" {
			t.Fatalf("paths saved after failed init: %v", r)
		}
	}
	if err := os.Chmod(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	if got := e.setRoots()["library_id"]; got != before["library_id"] {
		t.Fatalf("retry changed the library ID: %v -> %v", before["library_id"], got)
	}
}

func TestPutRootsUnreadableMarker(t *testing.T) {
	e := newEnv(t, envOpt{})
	bad := filepath.Join(e.roots["picked"], fsx.MarkerRel)
	if err := os.MkdirAll(bad, 0o700); err != nil {
		t.Fatal(err)
	}
	m := e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"create_markers": true}))
	wantParam(t, m, "picked")
	if m["reason"] != "marker_unreadable" || !strings.Contains(e.logs.String(), bad) {
		t.Fatalf("marker read failure: %v, log: %s", m, e.logs.String())
	}
	if e.ok(200, "GET", "/api/storage/roots", nil)["library_id"] != nil {
		t.Fatal("created a library despite an unreadable marker")
	}
}

// The probe: only a configured, online root; the result is the job result and the root's probe.
func TestProbe(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.setRoots()
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/roots/probe", map[string]any{"role": "nope"}), "role")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/roots/probe", map[string]any{}), "role")
	j := e.ok(202, "POST", "/api/storage/roots/probe", map[string]any{"role": "picked"})
	res := e.waitDone(j["job_id"].(string))
	if res["ok"] != true || res["role"] != "picked" {
		t.Fatalf("probe result: %v", res)
	}
	back := hideMarker(t, e.roots["picked"])
	time.Sleep(30 * time.Millisecond) // the marker cache of the test roots
	m := e.fails(503, "root_offline", "POST", "/api/storage/roots/probe", map[string]any{"role": "picked"})
	if m["root"] != "picked" {
		t.Fatalf("root_offline: %v", m)
	}
	e.eventually("a root event saying offline", func() bool {
		for _, ev := range e.events.named("root") {
			if ev.data["role"] == "picked" && ev.data["state"] == "offline" && ev.data["error"] == "marker missing" {
				return true
			}
		}
		return false
	})
	back()
	e.eventually("picked online again", func() bool {
		r := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)[1].(map[string]any)
		return r["state"] == "online"
	})
	// The probe result survives a restart (taken from the job history).
	e.restart()
	r := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)[1].(map[string]any)
	if r["probe"] == nil {
		t.Fatalf("probe after restart: %v", r)
	}
}

// With one tier root configured there is no engine: the plan, its items and apply answer
// 503 root_offline naming the role that is missing (API.md 8.2). PUT /api/storage/roots always
// sets both, so the picked root is removed from config.json while the daemon is stopped.
func TestPlanWithoutBothTierRoots(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.setRoots()
	e.stop()
	path := filepath.Join(e.state, "config.json")
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if err := json.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	delete(doc["roots"].(map[string]any), "picked")
	if raw, err = json.Marshal(doc); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, raw, 0o600); err != nil {
		t.Fatal(err)
	}
	e.closed = false
	e.events = &eventLog{}
	e.faults = map[fsx.Role]*fsx.Faulty{}
	e.start()
	for _, c := range []struct{ method, path string }{
		{"GET", "/api/storage/plan"}, {"GET", "/api/storage/plan/items?plan_id=p&kind=promote"}, {"POST", "/api/storage/apply"},
	} {
		var b any
		if c.method == "POST" {
			b = map[string]any{"plan_id": "p"}
		}
		if m := e.fails(503, "root_offline", c.method, c.path, b); m["root"] != "picked" {
			t.Fatalf("%s %s: %v", c.method, c.path, m)
		}
	}
}

func TestMixedOKDiskRootsRequireConsent(t *testing.T) {
	e := newEnv(t, envOpt{})
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("X-OKDisk-API", "1")
		if r.Method != "GET" || r.URL.Query().Get("root") != "Photos/picked" {
			t.Errorf("unexpected %s %v", r.Method, r.URL)
		}
		switch r.URL.Path {
		case "/_okdisk/v1/stat":
			w.Write([]byte(`{"dir":true,"size":0,"mtime":0}`))
		case "/_okdisk/v1/file":
			w.WriteHeader(404)
			w.Write([]byte(`{"error":"missing"}`))
		default:
			t.Error(r.URL)
		}
	}))
	defer srv.Close()
	uri := "okdisk://" + srv.Listener.Addr().String() + "/Photos/picked"
	e.fails(409, "marker_missing", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"picked": uri}))
	e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"picked": uri + "/.."}))
}

func TestPreviewsRootLifecycle(t *testing.T) {
	e := newEnv(t, envOpt{})
	if e.svc.PreviewVolume() != nil {
		t.Fatal("PreviewVolume non-nil before library")
	}

	// Existing 3-root setup works unchanged with previews unset.
	e.setRoots()
	if e.svc.PreviewVolume() != nil {
		t.Fatal("PreviewVolume non-nil when previews unset")
	}
	if m := e.fails(503, "root_offline", "POST", "/api/storage/roots/probe", map[string]any{"role": "previews"}); m["root"] != "previews" {
		t.Fatalf("probe unset previews: %v", m)
	}

	// Validation errors for previews: empty, relative, wrong type, overlap, inside STATE.
	wantParam(t, e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": ""})), "previews")
	wantParam(t, e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": "rel"})), "previews")
	wantParam(t, e.fails(400, "bad_request", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": 7})), "previews")
	if m := e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": e.roots["working"]})); m["reason"] != "overlap" {
		t.Fatalf("overlap with working: %v", m)
	}
	if m := e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": e.state})); m["reason"] != "inside_state" {
		t.Fatalf("inside STATE: %v", m)
	}

	// Unmarked previews folder requires explicit create_markers confirmation (never auto-inits).
	prevDir := filepath.Join(e.dir, "roots", "previews")
	if err := os.MkdirAll(prevDir, 0o700); err != nil {
		t.Fatal(err)
	}
	m := e.fails(409, "marker_missing", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": prevDir}))
	if roles, _ := json.Marshal(m["roles"]); string(roles) != `["previews"]` {
		t.Fatalf("roles: %s", roles)
	}
	if _, err := os.Stat(filepath.Join(prevDir, ".okphotos")); !os.IsNotExist(err) {
		t.Fatal("marker auto-written into previews without create_markers")
	}
	if e.svc.PreviewVolume() != nil {
		t.Fatal("PreviewVolume set after refused PUT")
	}

	// Foreign marker on previews (another library or another role) is refused.
	foreignPrev := filepath.Join(e.dir, "foreign-previews")
	if err := os.MkdirAll(foreignPrev, 0o700); err != nil {
		t.Fatal(err)
	}
	var fp fsx.RootPath
	_ = fp.UnmarshalText([]byte(foreignPrev))
	if _, err := fsx.InitRoot(fsx.Config{Path: fp, LibraryID: fsx.NewLibraryID(), Role: fsx.RolePreviews}); err != nil {
		t.Fatal(err)
	}
	m = e.fails(409, "root_foreign", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": foreignPrev, "create_markers": true}))
	if roles, _ := json.Marshal(m["roles"]); string(roles) != `["previews"]` {
		t.Fatalf("foreign roles: %s", roles)
	}

	// Confirmed create_markers initializes previews, opens PreviewVolume, and probes only previews.
	put := e.ok(200, "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": prevDir, "create_markers": true}))
	pjs := put["probe_jobs"].([]any)
	if len(pjs) != 1 || pjs[0].(map[string]any)["role"] != "previews" {
		t.Fatalf("probe_jobs: %v", pjs)
	}
	pres := e.waitDone(pjs[0].(map[string]any)["job_id"].(string))
	if pres["ok"] != true || pres["role"] != "previews" {
		t.Fatalf("previews probe result: %v", pres)
	}
	vol := e.svc.PreviewVolume()
	if vol == nil || vol.Online() != nil || vol.State().Marker == nil || vol.State().Marker.Role != fsx.RolePreviews {
		t.Fatalf("PreviewVolume = %v", vol)
	}

	// Previews is NOT stored in catalog settings (not part of backups/recovery).
	var catPrev string
	e.catalogSetting("root.previews", &catPrev)
	if catPrev != "" {
		t.Fatalf("unexpected catalog root.previews setting: %q", catPrev)
	}

	// Import from previews root is refused; GET /api/fs/list reports in_root.role == "previews".
	e.fails(409, "source_in_state", "POST", "/api/import/scan", map[string]any{"source": prevDir, "dest_folder": "X"})
	fl := e.ok(200, "GET", "/api/fs/list?path="+prevDir, nil)
	if ir, _ := fl["in_root"].(map[string]any); ir == nil || ir["role"] != "previews" {
		t.Fatalf("fs/list in_root: %v", fl["in_root"])
	}

	// Previews root going offline emits root event but does NOT emit plan events / trigger tier reconciliation.
	plansBefore := len(e.events.named("plan"))
	back := hideMarker(t, prevDir)
	time.Sleep(30 * time.Millisecond)
	e.eventually("previews offline event", func() bool {
		for _, ev := range e.events.named("root") {
			if ev.data["role"] == "previews" && ev.data["state"] == "offline" {
				return true
			}
		}
		return false
	})
	time.Sleep(100 * time.Millisecond)
	if plansAfter := len(e.events.named("plan")); plansAfter != plansBefore {
		t.Fatalf("previews offline triggered %d plan events", plansAfter-plansBefore)
	}
	back()
	e.eventually("previews online again", func() bool {
		rs := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)
		return rs[3].(map[string]any)["state"] == "online"
	})

	// Omitting previews in a 3-root PUT preserves the configured previews root.
	again := e.ok(200, "PUT", "/api/storage/roots", e.rootsBody(nil))
	if len(again["probe_jobs"].([]any)) != 0 || e.svc.PreviewVolume() == nil {
		t.Fatalf("omitting previews dropped it: %v", again)
	}

	// Moving previews to another empty folder is allowed even when assets exist (not root_in_use).
	writeJPEGs(t, filepath.Join(e.dir, "src", "a"), 1, 9)
	e.importDir(filepath.Join(e.dir, "src"), "In")
	prevDir2 := filepath.Join(e.dir, "roots", "previews-2")
	if err := os.MkdirAll(prevDir2, 0o700); err != nil {
		t.Fatal(err)
	}
	e.fails(409, "marker_missing", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": prevDir2}))
	moved := e.ok(200, "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": prevDir2, "create_markers": true}))
	for _, pj := range moved["probe_jobs"].([]any) {
		e.waitDone(pj.(map[string]any)["job_id"].(string))
	}
	if e.svc.PreviewVolume() == nil {
		t.Fatal("PreviewVolume nil after move")
	}

	// Restart preserves previews root and its probe result.
	e.restart()
	if e.svc.PreviewVolume() == nil {
		t.Fatal("PreviewVolume nil after restart")
	}
	rs := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)
	if len(rs) != 4 || rs[3].(map[string]any)["role"] != "previews" || rs[3].(map[string]any)["path"] != prevDir2 || rs[3].(map[string]any)["probe"] == nil {
		t.Fatalf("previews after restart: %v", rs)
	}

	// Explicit null unsets previews and makes PreviewVolume() nil.
	cleared := e.ok(200, "PUT", "/api/storage/roots", map[string]any{
		"working": e.roots["working"], "picked": e.roots["picked"], "backup": e.roots["backup"], "previews": nil,
	})
	if len(cleared["probe_jobs"].([]any)) != 0 || e.svc.PreviewVolume() != nil {
		t.Fatalf("expected unset previews after null: %v", cleared)
	}
	if p := cleared["roots"].([]any)[3].(map[string]any); p["state"] != "unset" || p["path"] != nil {
		t.Fatalf("previews root after clear: %v", p)
	}

	// OKDisk previews URI requires consent when marker missing and rejects invalid URI.
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("X-OKDisk-API", "1")
		switch r.URL.Path {
		case "/_okdisk/v1/stat":
			w.Write([]byte(`{"dir":true,"size":0,"mtime":0}`))
		case "/_okdisk/v1/file":
			w.WriteHeader(404)
			w.Write([]byte(`{"error":"missing"}`))
		default:
			w.WriteHeader(404)
		}
	}))
	defer srv.Close()
	uri := "okdisk://" + srv.Listener.Addr().String() + "/Photos/previews"
	m = e.fails(409, "marker_missing", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": uri}))
	if roles, _ := json.Marshal(m["roles"]); string(roles) != `["previews"]` {
		t.Fatalf("okdisk previews marker_missing roles: %s", roles)
	}
	e.fails(400, "root_invalid", "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"previews": uri + "/.."}))
}
