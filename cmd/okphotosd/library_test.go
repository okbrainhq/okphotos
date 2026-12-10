package main

import (
	"context"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
	"okphotos/internal/server/libraryapi"
)

func getJSON(t *testing.T, url string) (int, map[string]any) {
	t.Helper()
	res, err := http.Get(url)
	if err != nil {
		t.Fatal(err)
	}
	defer res.Body.Close()
	body, _ := io.ReadAll(res.Body)
	var m map[string]any
	if err := json.Unmarshal(body, &m); err != nil {
		t.Fatalf("%s: %s", url, body)
	}
	return res.StatusCode, m
}

// The daemon opens STATE/catalog/okphotos.db at start when it exists (C2), serves the library
// endpoints from it and closes it cleanly on shutdown.
func TestDaemonOpensCatalog(t *testing.T) {
	isolateHome(t)
	base := t.TempDir()
	state, cache := filepath.Join(base, "state"), filepath.Join(base, "cache")

	// No catalog yet: no library, the library endpoints answer 409 no_library.
	d := start(t, "--state", state, "--cache", cache, "--port", "0")
	if code, m := getJSON(t, d.url+"api/status"); code != 200 || m["library"] != nil {
		t.Fatalf("status: %d %v", code, m)
	}
	if code, m := getJSON(t, d.url+"api/folders"); code != 409 || m["error"] != "no_library" {
		t.Fatalf("folders without a library: %d %v", code, m)
	}
	if code := d.stop(t); code != exitOK {
		t.Fatalf("exit %d", code)
	}
	if _, err := os.Stat(libraryapi.CatalogPath(state)); err == nil {
		t.Fatal("the daemon created a catalog without a library")
	}

	// A catalog with a library id (what the first PUT /api/storage/roots leaves behind).
	c, err := catalog.Open(libraryapi.CatalogPath(state), nil)
	if err != nil {
		t.Fatal(err)
	}
	ctx := context.Background()
	if err := c.SetSetting(ctx, catalog.SettingLibraryID, strings.Repeat("ab", 16)); err != nil {
		t.Fatal(err)
	}
	if _, err := c.CreateFolder(ctx, 0, "2026"); err != nil {
		t.Fatal(err)
	}
	c.Close()

	d = start(t, "--state", state, "--cache", cache, "--port", "0")
	code, m := getJSON(t, d.url+"api/status")
	lib, _ := m["library"].(map[string]any)
	if code != 200 || lib == nil || lib["library_id"] != strings.Repeat("ab", 16) {
		t.Fatalf("status: %d %v", code, m)
	}
	if code, m := getJSON(t, d.url+"api/folders"); code != 200 || len(m["folders"].([]any)) != 1 {
		t.Fatalf("folders: %d %v", code, m)
	}
	if code := d.stop(t); code != exitOK {
		t.Fatalf("exit %d: %s", code, d.stderr.String())
	}
	// Closed cleanly: the WAL was checkpointed and removed by the last connection.
	if _, err := os.Stat(libraryapi.CatalogPath(state) + "-wal"); err == nil {
		t.Error("catalog WAL left behind: the catalog was not closed")
	}

	// A catalog that cannot be opened stops the daemon with an error naming it.
	bad := filepath.Join(base, "bad")
	if err := os.MkdirAll(filepath.Join(bad, "catalog"), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(libraryapi.CatalogPath(bad), []byte("not a database, not at all, definitely not"), 0o600); err != nil {
		t.Fatal(err)
	}
	code, stderr := runOnce(t, "--state", bad, "--cache", filepath.Join(base, "cache2"), "--port", "0")
	if code != exitFail || !strings.Contains(stderr, "catalog") {
		t.Fatalf("broken catalog: exit %d: %s", code, stderr)
	}
}

// TestSeededLibraryWithoutRoots: a STATE with a catalog and a library id but no roots in
// config.json (what tests/ui/seedlib leaves for the browser passes) starts and serves: the
// library, roots that are not configured, no storage engine, and export: the synthetic chart
// before WP-A4, root_offline per asset after (no original anywhere). The daemon runs with umask
// 077, but the folders an export creates (and its files, before WP-A4; the file mode is unit
// tested in internal/develop) get the umask the daemon was started with (022 here).
func TestSeededLibraryWithoutRoots(t *testing.T) {
	isolateHome(t)
	dir := t.TempDir()
	state := filepath.Join(dir, "state")
	if err := os.MkdirAll(filepath.Dir(libraryapi.CatalogPath(state)), 0o700); err != nil {
		t.Fatal(err)
	}
	c, err := catalog.Open(libraryapi.CatalogPath(state), nil)
	if err != nil {
		t.Fatal(err)
	}
	ctx := context.Background()
	if err := c.SetSetting(ctx, catalog.SettingLibraryID, strings.Repeat("cd", 16)); err != nil {
		t.Fatal(err)
	}
	if _, err := catalogtest.Generate(ctx, c, catalogtest.Options{Assets: 12, Seed: 3}); err != nil {
		t.Fatal(err)
	}
	ids, err := c.AssetIDs(ctx, nil)
	if err != nil || len(ids.IDs) < 2 {
		t.Fatalf("ids %v %v", ids, err)
	}
	c.Close()

	d := startChild(t, dir, nil, "OKPHOTOSD_UMASK=022")
	if lib := d.status(); lib == nil || lib["assets"] != float64(12) {
		t.Fatalf("status library: %v", lib)
	}
	roots := d.ok(200, "GET", "/api/storage/roots", nil)
	for _, r := range roots["roots"].([]any) {
		if r := r.(map[string]any); r["path"] != nil || r["state"] != "unset" {
			t.Fatalf("roots: %v", roots)
		}
	}
	d.ok(200, "GET", "/api/settings", nil)
	// No tier root, no engine: the plan and apply need roots that are not online.
	if code, m := d.do("GET", "/api/storage/plan", nil); code != 503 || m["error"] != "root_offline" || m["root"] != "working" {
		t.Fatalf("plan without roots: %d %v", code, m)
	}
	if code, m := d.do("POST", "/api/storage/apply", map[string]any{"plan_id": "x"}); code != 503 || m["error"] != "root_offline" {
		t.Fatalf("apply without roots: %d %v", code, m)
	}

	dest := filepath.Join(dir, "out", "export")
	job := d.ok(202, "POST", "/api/export", map[string]any{"ids": ids.IDs[:2], "dest": dest, "long_edge": 64})
	j := d.waitJob(job["job_id"].(string))
	if j["state"] != "done" {
		t.Fatalf("export: %v", j)
	}
	modes := map[string]os.FileMode{filepath.Join(dir, "out"): 0o755, dest: 0o755}
	res := j["result"].(map[string]any)
	if realBases() {
		// The core builds real bases (WP-A4): an asset develops from its original, which a
		// seeded STATE does not have (not in the cache, no root): root_offline per asset.
		failed := res["failed"].([]any)
		if len(failed) != 2 || failed[0].(map[string]any)["error"] != "root_offline" || len(files(dest)) != 0 {
			t.Fatalf("export without originals: %v", j)
		}
	} else {
		names := files(dest)
		if len(names) == 0 {
			t.Fatalf("nothing exported: %v", j)
		}
		modes[filepath.Join(dest, names[0])] = 0o644
	}
	for p, want := range modes {
		fi, err := os.Stat(p)
		if err != nil {
			t.Fatal(err)
		}
		if fi.Mode().Perm() != want {
			t.Errorf("%s: mode %o, want %o", p, fi.Mode().Perm(), want)
		}
	}
	d.kill()
}
