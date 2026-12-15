package libraryapi_test

import (
	"context"
	"errors"
	"fmt"
	"os"
	"regexp"
	"sort"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/sqlite"
)

// endpointTests maps every endpoint of docs/API.md section 12 owned by C2 to the tests that
// cover its success shape and its errors. TestEndpointIndex fails when the contract lists a C2
// endpoint that is missing here or not implemented.
var endpointTests = map[string][]string{
	"GET /api/folders":                    {"TestFolders", "TestNoLibrary"},
	"POST /api/folders":                   {"TestFolders"},
	"GET /api/assets":                     {"TestFilterParams", "TestPaging", "TestAssetList"},
	"GET /api/assets/{id}":                {"TestAssetDetail"},
	"GET /api/assets/ids":                 {"TestFilterParams", "TestPaging"},
	"POST /api/assets/batch":              {"TestAssetBatch"},
	"GET /api/assets/facets":              {"TestFacets", "TestFilterParams"},
	"POST /api/assets/marks":              {"TestMarksTable", "TestMarksForms", "TestMarksErrors", "TestMarksEvents"},
	"POST /api/assets/trash":              {"TestTrash", "TestVirtualCopyAPI"},
	"POST /api/assets/move":               {"TestMove", "TestVirtualCopyAPI"},
	"POST /api/assets/virtual-copy":       {"TestVirtualCopyAPI"},
	"POST /api/assets/duplicate":          {"TestDuplicateAPI"},
	"GET /api/filters":                    {"TestSavedFilters"},
	"POST /api/filters":                   {"TestSavedFilters"},
	"DELETE /api/filters/{id}":            {"TestSavedFilters"},
	"GET /api/keywords":                   {"TestKeywords"},
	"POST /api/assets/keywords":           {"TestKeywords"},
	"GET /api/collections":                {"TestCollections"},
	"POST /api/collections":               {"TestCollections"},
	"POST /api/collections/{id}/assets":   {"TestCollections"},
	"DELETE /api/collections/{id}":        {"TestCollections"},
	"GET /img/thumb/{sha}/{rev}":          {"TestRenditions", "TestRenditionGenerator"},
	"GET /img/preview/{sha}/{rev}":        {"TestRenditions", "TestRenditionGenerator"},
	"GET /img/embedded/{sha}":             {"TestEmbedded"},
	"GET /api/status (library member)":    {"TestStatusLibrary", "TestNoLibrary"},
	"library lifecycle (create, replace)": {"TestNoLibrary", "TestReplace"},
}

// c2Endpoints parses the endpoint index of docs/API.md section 12 and returns the endpoints
// whose owner is C2.
func c2Endpoints(t testing.TB) []string {
	t.Helper()
	doc, err := os.ReadFile("../../../docs/API.md")
	if err != nil {
		t.Fatal(err)
	}
	text := string(doc)
	start := strings.Index(text, "## 12. Endpoint index and owners")
	end := strings.Index(text, "## 13.")
	if start < 0 || end < start {
		t.Fatal("docs/API.md: section 12 not found")
	}
	var out []string
	ep := regexp.MustCompile("`(GET|POST|PUT|DELETE) (/[^`]*)`")
	for _, line := range strings.Split(text[start:end], "\n") {
		cells := strings.Split(line, "|")
		if len(cells) < 4 || strings.TrimSpace(cells[len(cells)-2]) != "C2" {
			continue
		}
		for _, m := range ep.FindAllStringSubmatch(cells[1], -1) {
			out = append(out, m[1]+" "+m[2])
		}
	}
	sort.Strings(out)
	return out
}

func TestEndpointIndex(t *testing.T) {
	eps := c2Endpoints(t)
	if len(eps) != 24 {
		t.Errorf("docs/API.md section 12 lists %d C2 endpoints, this test knows 24: %v", len(eps), eps)
	}
	e := newEnv(t, envOpt{blank: true})
	for _, ep := range eps {
		method, pattern, _ := strings.Cut(ep, " ")
		if !e.srv.Implemented(method, pattern) {
			t.Errorf("%s is not implemented", ep)
		}
		if len(endpointTests[ep]) == 0 {
			t.Errorf("%s has no test listed in endpointTests", ep)
		}
	}
	// Every test named in the list exists (go test -list would not see a typo).
	src := ""
	files, _ := os.ReadDir(".")
	for _, f := range files {
		if strings.HasSuffix(f.Name(), "_test.go") {
			b, _ := os.ReadFile(f.Name())
			src += string(b)
		}
	}
	for ep, tests := range endpointTests {
		for _, name := range tests {
			if !strings.Contains(src, "func "+name+"(t *testing.T)") {
				t.Errorf("%s: test %s does not exist", ep, name)
			}
		}
	}
	// C3 and C4 endpoints stay unregistered (501).
	for _, ep := range []string{"GET /api/assets/{id}/edit", "POST /api/develop/render", "GET /api/storage/plan", "PUT /api/storage/roots", "GET /api/settings"} {
		method, pattern, _ := strings.Cut(ep, " ")
		if e.srv.Implemented(method, pattern) {
			t.Errorf("%s is implemented by C2", ep)
		}
	}
	r := e.get("/api/assets/7/edit")
	wantErr(t, r, 501, "not_implemented", "")
	// (c) a literal endpoint of another method is 405, not GET /api/assets/{id}.
	wantErr(t, e.get("/api/assets/keywords"), 405, "method_not_allowed", "")
	wantErr(t, e.get("/api/assets/marks"), 405, "method_not_allowed", "")
	wantErr(t, e.do("PUT", "/api/folders", map[string]any{}), 405, "method_not_allowed", "")
}

// Before a library exists every C2 endpoint answers 409 no_library and status has
// "library": null; Create makes one.
func TestNoLibrary(t *testing.T) {
	e := newEnv(t, envOpt{empty: true})
	st := e.ok("GET", "/api/status", nil)
	if st["library"] != nil {
		t.Fatalf("library = %v, want null", st["library"])
	}
	for _, ep := range c2Endpoints(t) {
		method, pattern, _ := strings.Cut(ep, " ")
		path := strings.NewReplacer("{id}", "7", "{sha}", strings.Repeat("a", 64), "{rev}", "0").Replace(pattern)
		var body any
		if method != "GET" {
			body = map[string]any{}
		}
		wantErr(t, e.do(method, path, body), 409, "no_library", "")
	}
	if _, err := os.Stat(libraryapi.CatalogPath(e.state)); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("a catalog file was created before the library: %v", err)
	}
	if err := e.lib.Create(context.Background(), "not-an-id"); err == nil {
		t.Fatal("Create accepted a bad library id")
	}
	if err := e.lib.Create(context.Background(), testLibraryID); err != nil {
		t.Fatal(err)
	}
	if err := e.lib.Create(context.Background(), testLibraryID); !errors.Is(err, libraryapi.ErrLibraryExists) {
		t.Fatalf("second Create: %v", err)
	}
	st = e.ok("GET", "/api/status", nil)
	lib, _ := st["library"].(map[string]any)
	if lib == nil || lib["library_id"] != testLibraryID || num(lib["schema"]) != int64(catalog.SchemaVersion()) || num(lib["assets"]) != 0 {
		t.Fatalf("library = %v", st["library"])
	}
	f := e.ok("GET", "/api/folders", nil)
	if len(objs(f["folders"])) != 0 || num(f["total"]) != 0 {
		t.Fatalf("folders of a new library: %v", f)
	}
	// The catalog survives a restart of the holder.
	if e.lib.ID() != testLibraryID {
		t.Fatalf("ID = %q", e.lib.ID())
	}
}

func TestStatusLibrary(t *testing.T) {
	e := newEnv(t, envOpt{})
	ctx := context.Background()
	e.catalog(func(c *catalog.Catalog) error {
		return c.SetSettings(ctx, map[string]string{catalog.SettingRootWorking: "/mnt/x/photos"})
	})
	st := e.ok("GET", "/api/status", nil)
	lib, _ := st["library"].(map[string]any)
	if lib == nil {
		t.Fatal("library is null")
	}
	count := func(q string) int64 {
		return num(e.ok("GET", "/api/assets/ids?stacks=expand&"+q, nil)["matched"])
	}
	want := map[string]int64{
		"assets":  count("trashed=0"),
		"picked":  count("tier=picked"),
		"trashed": count("trashed=1"),
	}
	for k, v := range want {
		if num(lib[k]) != v || v == 0 {
			t.Errorf("library.%s = %v, want %d", k, lib[k], v)
		}
	}
	inbox, _ := lib["inbox"].(map[string]any)
	if num(inbox["count"]) != count("tier=inbox")+count("tier=inbox&trashed=1") || num(inbox["bytes"]) <= 0 {
		t.Errorf("library.inbox = %v", inbox)
	}
	roots := objs(lib["roots"])
	if len(roots) != 3 || roots[0]["role"] != "working" || roots[0]["path"] != "/mnt/x/photos" || roots[0]["state"] != "offline" ||
		roots[1]["role"] != "picked" || roots[1]["path"] != nil || roots[1]["state"] != "unset" || roots[2]["role"] != "backup" {
		t.Errorf("library.roots = %v", lib["roots"])
	}
	if lib["last_backup_at"] != nil {
		t.Errorf("last_backup_at %v", lib["last_backup_at"])
	}
	// held_demotions: stored in the picked tier, wanted in the working tier, not trashed, no
	// live operation (auto_demote is off).
	// pending_ops: live operations plus one plan operation per stored asset whose desired and
	// actual state differ and that has no live operation (the straightforward SQL).
	var held, pending, live int64
	e.catalog(func(c *catalog.Catalog) error {
		return c.View(ctx, func(conn *sqlite.Conn) error {
			err := conn.QueryRow(`SELECT
				(SELECT count(*) FROM assets WHERE tier = 'picked' AND want_tier = 'working' AND trashed_at IS NULL AND live_ops = 0),
				(SELECT count(*) FROM assets WHERE sync_pending = 1 AND tier <> '' AND live_ops = 0)
				  + (SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked')),
				(SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked'))`).Scan(&held, &pending, &live)
			return err
		})
	})
	if num(lib["held_demotions"]) != held || held == 0 {
		t.Errorf("held_demotions = %v, want %d", lib["held_demotions"], held)
	}
	if num(lib["pending_ops"]) != pending || live == 0 {
		t.Errorf("pending_ops = %v, want %d (%d live ops)", lib["pending_ops"], pending, live)
	}
	// last_backup_at: the newest backup in state ok.
	e.catalog(func(c *catalog.Catalog) error {
		return c.Update(ctx, func(tx *catalog.Tx) error {
			return tx.Conn().Exec(`INSERT INTO backups(name, at, schema_version, asset_count, state, created_at, updated_at) VALUES
				('a', '2026-12-09T03:00:00Z', 1, 0, 'ok', 'x', 'x'), ('b', '2026-12-10T03:00:41Z', 1, 0, 'ok', 'x', 'x'),
				('c', '2026-12-11T03:00:00Z', 1, 0, 'local', 'x', 'x')`)
		})
	})
	// The status hook completes the member (C4 fills in the roots).
	e.lib.SetStatusHook(func(ctx context.Context, c *catalog.Catalog, st *server.LibraryStatus) error {
		st.Roots[0].State = "online"
		return nil
	})
	lib, _ = e.ok("GET", "/api/status", nil)["library"].(map[string]any)
	if lib["last_backup_at"] != "2026-12-10T03:00:41Z" {
		t.Errorf("last_backup_at = %v", lib["last_backup_at"])
	}
	if objs(lib["roots"])[0]["state"] != "online" {
		t.Errorf("status hook ignored: %v", lib["roots"])
	}
}

// Replace swaps the catalog file while the daemon runs (restore); requests meanwhile get 503.
func TestReplace(t *testing.T) {
	e := newEnv(t, envOpt{})
	before := num(e.ok("GET", "/api/folders", nil)["total"])
	other := t.TempDir() + "/other.db"
	c, err := catalog.Open(other, nil)
	if err != nil {
		t.Fatal(err)
	}
	ctx := context.Background()
	if err := c.SetSetting(ctx, catalog.SettingLibraryID, strings.Repeat("b", 32)); err != nil {
		t.Fatal(err)
	}
	if _, err := c.CreateFolder(ctx, 0, "Only"); err != nil {
		t.Fatal(err)
	}
	c.Close()
	err = e.lib.Replace(ctx, func(path string) error {
		// While the swap runs, the gate answers 503 unavailable.
		wantErr(t, e.get("/api/folders"), 503, "unavailable", "")
		if st := e.ok("GET", "/api/status", nil); st["library"] != nil {
			t.Errorf("status during a restore: %v", st["library"])
		}
		for _, suffix := range []string{"-wal", "-shm"} {
			os.Remove(path + suffix)
		}
		return os.Rename(other, path)
	})
	if err != nil {
		t.Fatal(err)
	}
	f := e.ok("GET", "/api/folders", nil)
	if num(f["total"]) != 0 || len(objs(f["folders"])) != 1 || before == 0 {
		t.Fatalf("after replace: %v (before %d)", f, before)
	}
	if e.lib.ID() != strings.Repeat("b", 32) {
		t.Fatalf("library id after replace: %s", e.lib.ID())
	}
	// A failing swap reopens the previous file.
	boom := errors.New("boom")
	if err := e.lib.Replace(ctx, func(string) error { return boom }); !errors.Is(err, boom) {
		t.Fatalf("Replace: %v", err)
	}
	if len(objs(e.ok("GET", "/api/folders", nil)["folders"])) != 1 {
		t.Fatal("catalog not reopened after a failed swap")
	}
}

// Requests running while the catalog is replaced either complete or get 503 unavailable; none
// sees a closed catalog. Run with -race.
func TestReplaceUnderLoad(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{}, assetSpec{}, assetSpec{})
	ctx := context.Background()
	stop := make(chan struct{})
	errs := make(chan string, 64)
	var wg sync.WaitGroup
	for g := 0; g < 4; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; ; i++ {
				select {
				case <-stop:
					return
				default:
				}
				var r response
				if g%2 == 0 {
					r = e.get("/api/assets?limit=10")
				} else {
					r = e.do("POST", "/api/assets/marks", map[string]any{"ids": ids[i%3 : i%3+1], "rating": i % 6})
				}
				ok := r.status == 200 || (r.status == 503 && strings.Contains(string(r.body), `"unavailable"`)) ||
					(g%2 == 1 && r.status == 404) // the replacement catalog does not have the asset
				if !ok {
					select {
					case errs <- fmt.Sprintf("%d %s", r.status, r.body):
					default:
					}
				}
			}
		}(g)
	}
	for k := 0; k < 5; k++ {
		time.Sleep(20 * time.Millisecond)
		err := e.lib.Replace(ctx, func(path string) error { return nil }) // reopen the same file
		if err != nil {
			t.Fatal(err)
		}
	}
	close(stop)
	wg.Wait()
	close(errs)
	for msg := range errs {
		t.Error(msg)
	}
}
