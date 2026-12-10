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
