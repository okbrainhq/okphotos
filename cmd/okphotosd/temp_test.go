package main

import (
	"bytes"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"testing"

	"okphotos/internal/server/config"
)

func apiJSON(t *testing.T, method, url string, body any) (int, map[string]any) {
	t.Helper()
	var r io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			t.Fatal(err)
		}
		r = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, url, r)
	if err != nil {
		t.Fatal(err)
	}
	if method != http.MethodGet && method != http.MethodHead {
		req.Header.Set("X-OKPhotos", "1")
		req.Header.Set("Content-Type", "application/json")
	}
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer res.Body.Close()
	raw, _ := io.ReadAll(res.Body)
	var out map[string]any
	_ = json.Unmarshal(raw, &out)
	return res.StatusCode, out
}

// Verify CLI (--temp) > env (OKPHOTOS_TEMP) > config.json > default precedence, plus safe fallback
// if a saved config.json temp_dir is missing on restart, and OKPHOTOS_STATE / OKPHOTOS_CACHE env
// support in isolated temp fixtures.
func TestTempVarPrecedenceAndFallback(t *testing.T) {
	isolateHome(t)
	base, err := filepath.EvalSymlinks(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	state := filepath.Join(base, "state")
	cache := filepath.Join(base, "cache")
	cfgTemp := filepath.Join(base, "cfg-temp")
	envTemp := filepath.Join(base, "env-temp")
	cliTemp := filepath.Join(base, "cli-temp")
	for _, d := range []string{cfgTemp, envTemp, cliTemp} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			t.Fatal(err)
		}
	}

	// 1. Env fallback for STATE & CACHE + default temp dir.
	t.Setenv(config.EnvStateDir, state)
	t.Setenv(config.EnvCacheDir, cache)
	t.Setenv(config.EnvTempDir, "")
	d1 := start(t, "--port", "0")
	code, st := apiJSON(t, "GET", d1.url+"api/status", nil)
	if code != 200 || st["state_dir"] != state || st["cache_dir"] != cache {
		t.Fatalf("env state/cache status: %d %v", code, st)
	}
	code, td := apiJSON(t, "GET", d1.url+"api/storage/temp", nil)
	if code != 200 || td["source"] != "default" || td["effective_path"] != filepath.Join(cache, "tmp") {
		t.Fatalf("default temp: %d %v", code, td)
	}
	// Save config.json temp_dir.
	code, td = apiJSON(t, "PUT", d1.url+"api/storage/temp", map[string]any{"path": cfgTemp})
	if code != 200 || td["source"] != "config" || td["effective_path"] != cfgTemp || td["overridden"] != false {
		t.Fatalf("config temp: %d %v", code, td)
	}
	if exit := d1.stop(t); exit != exitOK {
		t.Fatalf("d1 exit %d", exit)
	}

	// 2. OKPHOTOS_TEMP overrides config.json.
	t.Setenv(config.EnvTempDir, envTemp)
	d2 := start(t, "--port", "0")
	code, td = apiJSON(t, "GET", d2.url+"api/storage/temp", nil)
	if code != 200 || td["source"] != "env" || td["effective_path"] != envTemp || td["configured_path"] != cfgTemp || td["overridden"] != true || td["restart_required"] != true {
		t.Fatalf("env override temp: %d %v", code, td)
	}
	if exit := d2.stop(t); exit != exitOK {
		t.Fatalf("d2 exit %d", exit)
	}

	// 3. --temp CLI flag beats both OKPHOTOS_TEMP and config.json.
	d3 := start(t, "--temp", cliTemp, "--port", "0")
	code, td = apiJSON(t, "GET", d3.url+"api/storage/temp", nil)
	if code != 200 || td["source"] != "cli" || td["effective_path"] != cliTemp || td["configured_path"] != cfgTemp || td["overridden"] != true {
		t.Fatalf("cli override temp: %d %v", code, td)
	}
	if exit := d3.stop(t); exit != exitOK {
		t.Fatalf("d3 exit %d", exit)
	}

	// 4. Saved config.json temp_dir removed before restart: daemon still starts safely and falls
	// back to <CACHE>/tmp with fallback_reason set.
	t.Setenv(config.EnvTempDir, "")
	if err := os.RemoveAll(cfgTemp); err != nil {
		t.Fatal(err)
	}
	d4 := start(t, "--port", "0")
	code, td = apiJSON(t, "GET", d4.url+"api/storage/temp", nil)
	if code != 200 || td["source"] != "default" || td["effective_path"] != filepath.Join(cache, "tmp") || td["configured_path"] != cfgTemp || td["fallback_reason"] == nil {
		t.Fatalf("fallback temp: %d %v", code, td)
	}
	if exit := d4.stop(t); exit != exitOK {
		t.Fatalf("d4 exit %d", exit)
	}
}
