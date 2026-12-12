package storageapi_test

import (
	"fmt"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestFSList(t *testing.T) {
	e := newEnv(t, envOpt{})
	dir := filepath.Join(e.dir, "browse")
	for _, d := range []string{"b-dir", "A-dir", ".hidden-dir", "c-dir"} {
		os.MkdirAll(filepath.Join(dir, d), 0o755)
	}
	for _, f := range []string{"z.jpg", "B.JPG", ".DS_Store"} {
		os.WriteFile(filepath.Join(dir, f), []byte("123"), 0o644)
	}
	os.Symlink(filepath.Join(dir, "c-dir"), filepath.Join(dir, "link-to-dir"))
	os.Symlink(filepath.Join(dir, "missing"), filepath.Join(dir, "dangling"))
	locked := filepath.Join(dir, "d-locked")
	os.MkdirAll(locked, 0o000)
	t.Cleanup(func() { os.Chmod(locked, 0o755) })

	l := e.ok(200, "GET", "/api/fs/list?path="+url.QueryEscape(dir), nil)
	var names []string
	for _, en := range l["entries"].([]any) {
		m := en.(map[string]any)
		names = append(names, m["name"].(string))
		if m["name"] == "d-locked" && m["readable"] != false {
			t.Fatalf("locked dir readable: %v", m)
		}
		if m["dir"] != true {
			t.Fatalf("files listed without files=1: %v", m)
		}
	}
	if got := strings.Join(names, ","); got != "A-dir,b-dir,c-dir,d-locked,link-to-dir" {
		t.Fatalf("entries %s", got)
	}
	if l["parent"] != e.dir || l["path"] != dir || l["in_root"] != nil || l["truncated"] != false {
		t.Fatalf("listing: %v", l)
	}
	l = e.ok(200, "GET", "/api/fs/list?files=1&path="+url.QueryEscape(dir), nil)
	names = nil
	for _, en := range l["entries"].([]any) {
		m := en.(map[string]any)
		names = append(names, m["name"].(string))
		if m["name"] == "z.jpg" && (m["size"].(float64) != 3 || m["mtime"] == nil || m["dir"] != false) {
			t.Fatalf("file entry: %v", m)
		}
	}
	if got := strings.Join(names, ","); got != "A-dir,b-dir,c-dir,d-locked,link-to-dir,B.JPG,z.jpg" {
		t.Fatalf("entries with files %s", got)
	}
	home := e.ok(200, "GET", "/api/fs/list", nil)
	if h, _ := os.UserHomeDir(); home["path"] != h {
		t.Fatalf("default path %v, want home %s", home["path"], h)
	}
	if root := e.ok(200, "GET", "/api/fs/list?path=/", nil); root["parent"] != nil {
		t.Fatalf("parent of /: %v", root["parent"])
	}
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/fs/list?path=relative", nil), "path")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/fs/list?path="+url.QueryEscape(dir+"/../x"), nil), "path")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/fs/list?files=2", nil), "files")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/fs/list?nope=1", nil), "nope")
	e.fails(404, "fs_not_found", "GET", "/api/fs/list?path="+url.QueryEscape(dir+"/missing"), nil)
	e.fails(400, "fs_not_dir", "GET", "/api/fs/list?path="+url.QueryEscape(dir+"/z.jpg"), nil)
	if os.Geteuid() != 0 {
		e.fails(403, "fs_denied", "GET", "/api/fs/list?path="+url.QueryEscape(locked), nil)
	}
	// in_root: a root or a folder inside it.
	e.setRoots()
	os.MkdirAll(filepath.Join(e.roots["working"], "2026", "Trip"), 0o755)
	in := e.ok(200, "GET", "/api/fs/list?path="+url.QueryEscape(e.roots["working"]+"/2026/Trip"), nil)["in_root"].(map[string]any)
	if in["role"] != "working" || in["folder"] != "2026/Trip" {
		t.Fatalf("in_root: %v", in)
	}
	in = e.ok(200, "GET", "/api/fs/list?path="+url.QueryEscape(e.roots["backup"]), nil)["in_root"].(map[string]any)
	if in["role"] != "backup" || in["folder"] != "" {
		t.Fatalf("in_root of the backup root: %v", in)
	}
	// More than 5000 entries are cut.
	many := filepath.Join(e.dir, "many")
	os.MkdirAll(many, 0o755)
	for i := 0; i < 5003; i++ {
		os.WriteFile(filepath.Join(many, fmt.Sprintf("f%05d", i)), nil, 0o644)
	}
	l = e.ok(200, "GET", "/api/fs/list?files=1&path="+url.QueryEscape(many), nil)
	if len(l["entries"].([]any)) != 5000 || l["truncated"] != true {
		t.Fatalf("truncated listing: %d %v", len(l["entries"].([]any)), l["truncated"])
	}
}

func TestImportSources(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.setRoots()
	src := filepath.Join(e.dir, "src")
	writeJPEGs(t, filepath.Join(src, "a"), 1, 9)
	e.importDir(src, "S")
	l := e.ok(200, "GET", "/api/import/sources", nil)["sources"].([]any)
	kinds := map[string]bool{}
	for _, s := range l {
		m := s.(map[string]any)
		kinds[m["kind"].(string)] = true
		if m["kind"] == "recent" && m["path"] != src {
			t.Fatalf("recent: %v", m)
		}
	}
	if !kinds["home"] || !kinds["recent"] {
		t.Fatalf("sources: %v", l)
	}
}

func TestScanAndImportErrors(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.setRoots()
	src := filepath.Join(e.dir, "card")
	writeJPEGs(t, filepath.Join(src, "100A"), 3, 2)
	writeJPEGs(t, filepath.Join(src, "101B"), 2, 3)
	os.WriteFile(filepath.Join(src, "100A", "._IMG_0000.JPG"), []byte("apple double"), 0o644)
	os.WriteFile(filepath.Join(src, "101B", "EMPTY.JPG"), nil, 0o644)

	// Scan errors.
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/import/scan", map[string]any{"dest_folder": "x"}), "source")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/import/scan", map[string]any{"source": "card", "dest_folder": "x"}), "source")
	e.fails(404, "fs_not_found", "POST", "/api/import/scan", map[string]any{"source": src + "/nope", "dest_folder": "x"})
	e.fails(400, "fs_not_dir", "POST", "/api/import/scan", map[string]any{"source": src + "/100A/IMG_0000.JPG", "dest_folder": "x"})
	e.fails(409, "source_in_state", "POST", "/api/import/scan", map[string]any{"source": e.state, "dest_folder": "x"})
	e.fails(409, "source_in_state", "POST", "/api/import/scan", map[string]any{"source": e.cdir, "dest_folder": "x"})
	e.fails(409, "source_in_state", "POST", "/api/import/scan", map[string]any{"source": e.roots["backup"], "dest_folder": "x"})
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/import/scan", map[string]any{"source": src, "dest_folder": "/abs"}), "dest_folder")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/import/scan", map[string]any{"source": src, "extra": 1}), "extra")
	e.fails(404, "scan_not_found", "GET", "/api/import/scan/sc_9999", nil)
	e.fails(404, "scan_not_found", "GET", "/api/import/scan/sc_9999/items", nil)
	e.fails(404, "scan_not_found", "GET", "/img/scan/sc_9999/0", nil)
	e.fails(404, "scan_not_found", "POST", "/api/import", map[string]any{"scan_id": "sc_9999"})
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/import", map[string]any{}), "scan_id")

	// A scan of a source inside a tier root reports in_root.
	os.MkdirAll(filepath.Join(e.roots["working"], "Old"), 0o755)
	_, sc := e.scan(filepath.Join(e.roots["working"], "Old"), "")
	if in := sc["in_root"].(map[string]any); in["role"] != "working" || in["folder"] != "Old" {
		t.Fatalf("in_root: %v", sc)
	}

	// The scan object and its items.
	id, sc := e.scan(src, "2026/Card")
	counts := sc["counts"].(map[string]any)
	if sc["state"] != "done" || counts["total"].(float64) != 6 || counts["new"].(float64) != 5 || counts["damaged"].(float64) != 1 ||
		sc["ignored"].(float64) != 1 || len(sc["folders"].([]any)) != 2 || sc["space"].(map[string]any)["fits"] != true {
		t.Fatalf("scan: %v", sc)
	}
	page := e.ok(200, "GET", "/api/import/scan/"+id+"/items?limit=4", nil)
	items := page["items"].([]any)
	if len(items) != 4 || page["next"] == nil {
		t.Fatalf("page 1: %v", page)
	}
	rest := e.ok(200, "GET", "/api/import/scan/"+id+"/items?limit=4&after="+page["next"].(string), nil)
	if len(rest["items"].([]any)) != 2 || rest["next"] != nil {
		t.Fatalf("page 2: %v", rest)
	}
	var rels []string
	for _, it := range append(items, rest["items"].([]any)...) {
		rels = append(rels, it.(map[string]any)["rel"].(string))
	}
	if strings.Join(rels, ",") != "100A/IMG_0000.JPG,100A/IMG_0001.JPG,100A/IMG_0002.JPG,101B/EMPTY.JPG,101B/IMG_0000.JPG,101B/IMG_0001.JPG" {
		t.Fatalf("items not in rel order: %v", rels)
	}
	dmg := e.ok(200, "GET", "/api/import/scan/"+id+"/items?status=damaged", nil)["items"].([]any)
	if len(dmg) != 1 || dmg[0].(map[string]any)["damaged"] != "empty" || dmg[0].(map[string]any)["import"] != false {
		t.Fatalf("damaged items: %v", dmg)
	}
	if f := e.ok(200, "GET", "/api/import/scan/"+id+"/items?folder=101B", nil)["items"].([]any); len(f) != 3 {
		t.Fatalf("folder filter: %v", f)
	}
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/import/scan/"+id+"/items?status=odd", nil), "status")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/import/scan/"+id+"/items?after=zz", nil), "after")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/import/scan/"+id+"/items?limit=0", nil), "limit")
	if r := e.do("GET", "/img/scan/"+id+"/0", nil); r.status != 200 || r.header.Get("Content-Type") != "image/jpeg" || len(r.body) < 100 {
		t.Fatalf("scan thumbnail: %d %s", r.status, r.header)
	}
	e.fails(404, "no_preview", "GET", "/img/scan/"+id+"/3", nil) // the empty file
	e.fails(404, "no_preview", "GET", "/img/scan/"+id+"/99", nil)

	// Import errors: an unknown exclude entry, files at the top of the source with dest "".
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/import", map[string]any{"scan_id": id, "exclude": []string{"nope/"}}), "exclude")
	top := filepath.Join(e.dir, "flat")
	writeJPEGs(t, top, 1, 4)
	topID, _ := e.scan(top, "")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/import", map[string]any{"scan_id": topID}), "dest_folder")

	// Import with an exclusion; the scan is gone afterwards; a second import finds duplicates.
	r := e.ok(202, "POST", "/api/import", map[string]any{"scan_id": id, "exclude": []string{"101B/"}})
	if !strings.HasPrefix(r["import_id"].(string), "i_") {
		t.Fatalf("import: %v", r)
	}
	if refs := e.job(r["job_id"].(string))["refs"].(map[string]any); refs["import_id"] != r["import_id"] {
		t.Fatalf("job refs: %v", refs)
	}
	res := e.waitDone(r["job_id"].(string))
	// The empty file is reported as damaged (never imported), not as excluded.
	if res["imported"].(float64) != 3 || res["excluded"].(float64) != 2 || len(res["damaged"].([]any)) != 1 {
		t.Fatalf("result: %v", res)
	}
	e.fails(404, "scan_not_found", "GET", "/api/import/scan/"+id, nil)
	e.waitStored()
	_, again := e.scan(src, "2026/Card")
	if c := again["counts"].(map[string]any); c["duplicate"].(float64) != 3 || c["new"].(float64) != 2 {
		t.Fatalf("second scan: %v", c)
	}
}

// A scan that is still running cannot be imported; cancelling the scan ends it as cancelled.
// Cancelling an import ends it for good: the files not copied yet are left out.
func TestCancelScanAndImport(t *testing.T) {
	e := newEnv(t, envOpt{ctl: fakeCtl(t, 30)})
	e.setRoots()
	src := filepath.Join(e.dir, "raw")
	os.MkdirAll(src, 0o755)
	for i := 0; i < 3; i++ {
		os.WriteFile(filepath.Join(src, fmt.Sprintf("R%d.DNG", i)), []byte(strings.Repeat("x", 1000+i)), 0o644)
	}
	r := e.ok(202, "POST", "/api/import/scan", map[string]any{"source": src, "dest_folder": "Raw"})
	id := r["scan_id"].(string)
	if refs := e.job(r["job_id"].(string))["refs"].(map[string]any); refs["scan_id"] != id {
		t.Fatalf("scan job refs: %v", refs)
	}
	if st := e.ok(200, "GET", "/api/import/scan/"+id, nil)["state"]; st != "running" {
		t.Fatalf("scan state %v", st)
	}
	e.fails(409, "scan_not_ready", "POST", "/api/import", map[string]any{"scan_id": id})
	e.ok(200, "POST", "/api/jobs/"+r["job_id"].(string)+"/cancel", nil)
	if j := e.waitJob(r["job_id"].(string)); j["state"] != "cancelled" {
		t.Fatalf("scan job: %v", j)
	}
	if st := e.ok(200, "GET", "/api/import/scan/"+id, nil)["state"]; st != "cancelled" {
		t.Fatalf("scan state after cancel %v", st)
	}
	e.fails(409, "scan_not_ready", "POST", "/api/import", map[string]any{"scan_id": id})

}

// An import paced by the inbox high-water mark while the working root is offline (its store
// operations wait, so the inbox does not drain): the import event and the cache event say
// paused; a second import is job_running; cancelling ends the import for good (the files not
// copied yet are left out, the copied ones are catalogued); when the root is back, the store
// operations drain the inbox.
func TestPausedImportCancel(t *testing.T) {
	var inbox string
	const room = 9000 // bytes the inbox may hold above the high-water mark
	free := func(string) (int64, error) {
		var used int64
		filepath.Walk(inbox, func(_ string, fi os.FileInfo, err error) error {
			if err == nil && fi.Mode().IsRegular() {
				used += fi.Size()
			}
			return nil
		})
		return 20_000_000_000 + room - used, nil
	}
	e := newEnv(t, envOpt{freeBytes: free})
	inbox = filepath.Join(e.state, "inbox")
	e.setRoots()
	e.ok(200, "PUT", "/api/settings", map[string]any{"cache": map[string]any{"inbox_min_free_bytes": 20_000_000_000}})
	src := filepath.Join(e.dir, "card")
	writeJPEGs(t, filepath.Join(src, "100A"), 12, 11)
	id, _ := e.scan(src, "Big")
	other := filepath.Join(e.dir, "card2")
	writeJPEGs(t, filepath.Join(other, "x"), 1, 12)
	id2, _ := e.scan(other, "Other")

	back := hideMarker(t, e.roots["working"])
	r := e.ok(202, "POST", "/api/import", map[string]any{"scan_id": id})
	job := r["job_id"].(string)
	e.eventually("an import event saying inbox_paused", func() bool {
		for _, ev := range e.events.named("import") {
			if ev.data["inbox_paused"] == true && ev.data["import_id"] == r["import_id"] && ev.data["job_id"] == job {
				return true
			}
		}
		return false
	})
	e.eventually("a cache event saying paused", func() bool {
		for _, ev := range e.events.named("cache") {
			if ev.data["inbox"].(map[string]any)["paused"] == true {
				return true
			}
		}
		return false
	})
	if c := e.ok(200, "GET", "/api/storage/cache", nil); c["inbox"].(map[string]any)["paused"] != true ||
		c["inbox"].(map[string]any)["count"].(float64) == 0 {
		t.Fatalf("cache while paused: %v", c["inbox"])
	}
	m := e.fails(409, "job_running", "POST", "/api/import", map[string]any{"scan_id": id2})
	if m["job_id"] != job {
		t.Fatalf("job_running: %v", m)
	}
	e.ok(200, "POST", "/api/jobs/"+job+"/cancel", nil)
	j := e.waitJob(job)
	res, _ := j["result"].(map[string]any)
	if j["state"] != "cancelled" || res == nil || res["imported"].(float64) == 0 || res["excluded"].(float64) == 0 ||
		res["imported"].(float64)+res["excluded"].(float64) != 12 {
		t.Fatalf("cancelled import: %v", j)
	}
	if c := e.ok(200, "GET", "/api/storage/cache", nil); c["inbox"].(map[string]any)["paused"] != false {
		t.Fatalf("still paused after the cancel: %v", c["inbox"])
	}
	// Nothing was written to the offline working root.
	if got := tree(t, e.roots["working"]); len(got) != 0 {
		t.Fatalf("written to an offline root: %v", got)
	}
	// It ended for good: a restart does not resume it.
	e.restart()
	time.Sleep(100 * time.Millisecond)
	for _, jj := range e.ok(200, "GET", "/api/jobs?kind=import", nil)["jobs"].([]any) {
		if jm := jj.(map[string]any); jm["id"] != job && jm["refs"].(map[string]any)["import_id"] == r["import_id"] {
			t.Fatalf("a cancelled import was resumed: %v", jm)
		}
	}
	back()
	e.waitStored()
	if got := len(tree(t, e.roots["working"])); got != int(res["imported"].(float64)) {
		t.Fatalf("%d files on the working root, want %v", got, res["imported"])
	}
}
