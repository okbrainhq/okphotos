package main

import (
	"bytes"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"okphotos/internal/develop"
	"okphotos/internal/samples"
)

// TestSamplesDevelopProxy runs WP-E3 through the daemon on real files (one Q2 DNG and one
// A7C II ARW): the first open builds the base from the original and writes the proxy; with
// the original evicted from the SSD cache and the working root offline (its marker hidden),
// the second open is served by the proxy without fetching the original (the originals cache
// stays empty), renders the same bytes, answers 1:1 with root_offline at once, and saves an
// edit; when the root comes back, full_res turns true and 1:1 renders from the original. It
// logs open-to-ready and open-to-first-frame with and without the proxy.
func TestSamplesDevelopProxy(t *testing.T) {
	set := samples.Open(t)
	if !realBases() {
		t.Skip("the core does not build real bases")
	}
	if findCtl() == "" {
		t.Skip("okphotoctl not found")
	}
	isolateHome(t)
	dir, roots := scratch(t)
	src := filepath.Join(dir, "src", "card")
	os.MkdirAll(src, 0o700)
	var picked []string
	for _, body := range []string{"q2", "a7c2"} {
		list := set.Select(samples.Body(body), samples.Kind("raw"), samples.Intact(), samples.Decodable())
		if len(list) == 0 {
			t.Fatalf("no %s sample", body)
		}
		b, err := os.ReadFile(list[0].Path)
		if err != nil {
			t.Fatal(err)
		}
		name := filepath.Base(list[0].Path)
		if err := os.WriteFile(filepath.Join(src, name), b, 0o600); err != nil {
			t.Fatal(err)
		}
		picked = append(picked, name)
	}
	// Bases nobody uses go after 300 ms instead of 2 minutes, so that a closed session lets go
	// of its original (and the cache can evict it) within the test.
	developOpts = func(o *develop.Options) { o.BaseIdle = 300 * time.Millisecond }
	t.Cleanup(func() { developOpts = nil })
	d := startInProcess(t, dir, roots)
	d.setRoots()
	d.importStored(filepath.Join(dir, "src"), "Card")
	items := d.ok(200, "GET", "/api/assets?recursive=1&limit=10", nil)["items"].([]any)
	if len(items) != len(picked) {
		t.Fatalf("%d assets imported, want %d", len(items), len(picked))
	}
	marker := filepath.Join(roots["working"], ".okphotos", "root.json")
	for _, x := range items {
		a := x.(map[string]any)
		id, name := int64(a["id"].(float64)), a["name"].(string)
		{
			d.eventually("an empty cache", 30*time.Second, func() bool {
				d.ok(200, "POST", "/api/storage/cache/evict", map[string]any{"kinds": []string{"originals", "proxies"}})
				return d.cacheKind("originals")["count"].(float64) == 0 && d.cacheKind("proxies")["count"].(float64) == 0
			})
			params := map[string]any{"v": 1, "exposure": 0.3, "wb": map[string]any{"mode": "custom", "temp": 5000, "tint": 5}}

			// Without a proxy: fetched from the root, decoded, built.
			coldReady, coldFrame, o := d.timedOpen(id, params)
			live := d.frame(o, params, 1024)
			sess := o["session"].(string)
			d.eventually("the proxy", 60*time.Second, func() bool { return d.cacheKind("proxies")["count"].(float64) == 1 })
			proxyBytes := d.cacheKind("proxies")["bytes"].(float64)
			d.ok(200, "POST", "/api/develop/close", map[string]any{"session": sess})

			// The original leaves the SSD and its root goes offline.
			if err := os.Rename(marker, marker+".away"); err != nil {
				t.Fatal(err)
			}
			d.eventually("the working root offline", 30*time.Second, func() bool { return d.rootState("working") == "offline" })
			// Sessions let go of bases after BaseIdle; the module's original stays mapped until
			// then, but the cached file can go once nothing pins it.
			d.eventually("the original evicted", 30*time.Second, func() bool {
				d.ok(200, "POST", "/api/storage/cache/evict", map[string]any{"kinds": []string{"originals"}})
				return d.cacheKind("originals")["count"].(float64) == 0
			})
			warmReady, warmFrame, o := d.timedOpen(id, params)
			sess = o["session"].(string)
			caps := o["capabilities"].(map[string]any)
			if caps["full_res"] != false {
				t.Errorf("offline open from the proxy: full_res %v", caps["full_res"])
			}
			if got := d.frame(o, params, 1024); !bytes.Equal(got, live) {
				t.Errorf("the frame from the proxy differs from the live one")
			}
			size := o["size"].(map[string]any)
			t0 := time.Now()
			code, e := d.do("POST", "/api/develop/render", map[string]any{"session": sess, "seq": 900, "params": params,
				"view": map[string]any{"x": 0, "y": 0, "w": 0.25, "h": 0.25, "out_w": int(size["width"].(float64) / 4), "out_h": int(size["height"].(float64) / 4)}})
			if code != 503 || e["error"] != "root_offline" || time.Since(t0) > 5*time.Second {
				t.Errorf("1:1 offline: %d %v after %v", code, e, time.Since(t0))
			}
			d.ok(200, "PUT", "/api/assets/"+itoa(id)+"/edit", map[string]any{"params": params})
			if n := d.cacheKind("originals")["count"].(float64); n != 0 {
				t.Errorf("the original was fetched while offline (%v cached)", n)
			}
			t.Logf("%s: proxy %.1f MB; open to ready %v, to the first 1024 px frame %v without a proxy; %v and %v with it",
				name, proxyBytes/1e6, coldReady.Round(time.Millisecond), coldFrame.Round(time.Millisecond),
				warmReady.Round(time.Millisecond), warmFrame.Round(time.Millisecond))

			// The root comes back.
			if err := os.Rename(marker+".away", marker); err != nil {
				t.Fatal(err)
			}
			d.eventually("full_res", 30*time.Second, func() bool {
				o := d.ok(200, "POST", "/api/develop/open", map[string]any{"id": id})
				return o["capabilities"].(map[string]any)["full_res"] == true
			})
			code, _ = d.do("POST", "/api/develop/render", map[string]any{"session": sess, "seq": 901, "params": params,
				"view": map[string]any{"x": 0, "y": 0, "w": 0.1, "h": 0.1, "out_w": int(size["width"].(float64) / 10), "out_h": int(size["height"].(float64) / 10)}})
			if code != 200 {
				t.Errorf("1:1 with the root back: %d", code)
			}
			d.ok(200, "POST", "/api/develop/close", map[string]any{"session": sess})
		}
	}
}

func itoa(n int64) string { return strconv.FormatInt(n, 10) }

// timedOpen opens a photo and returns the time to base.state ready and to the first frame.
func (d *testDaemon) timedOpen(id int64, params any) (ready, first time.Duration, o map[string]any) {
	d.t.Helper()
	t0 := time.Now()
	o = d.ok(200, "POST", "/api/develop/open", map[string]any{"id": id})
	for o["base"].(map[string]any)["state"] != "ready" {
		time.Sleep(2 * time.Millisecond)
		o = d.ok(200, "POST", "/api/develop/open", map[string]any{"id": id})
		if time.Since(t0) > time.Minute {
			d.t.Fatalf("open: not ready: %v", o)
		}
	}
	ready = time.Since(t0)
	d.frame(o, params, 1024)
	return ready, time.Since(t0), o
}

var frameSeq int64

// frame renders the whole developed photo out_w pixels wide and returns the RGBA bytes.
func (d *testDaemon) frame(o map[string]any, params any, outW int) []byte {
	d.t.Helper()
	size := o["size"].(map[string]any)
	w, h := size["width"].(float64), size["height"].(float64)
	frameSeq++
	b, _ := json.Marshal(map[string]any{"session": o["session"], "seq": frameSeq, "params": params,
		"view": map[string]any{"x": 0, "y": 0, "w": 1, "h": 1, "out_w": outW, "out_h": int(float64(outW) * h / w)}})
	req, _ := http.NewRequest("POST", d.url+"/api/develop/render", bytes.NewReader(b))
	req.Header.Set("X-OKPhotos", "1")
	req.Header.Set("Content-Type", "application/json")
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		d.t.Fatal(err)
	}
	defer res.Body.Close()
	body, _ := io.ReadAll(res.Body)
	if res.StatusCode != 200 {
		d.t.Fatalf("render: %d %s", res.StatusCode, body)
	}
	return body
}

func (d *testDaemon) cacheKind(kind string) map[string]any {
	d.t.Helper()
	for _, k := range d.ok(200, "GET", "/api/storage/cache", nil)["kinds"].([]any) {
		if m := k.(map[string]any); m["kind"] == kind {
			return m
		}
	}
	d.t.Fatalf("no cache kind %s", kind)
	return nil
}

func (d *testDaemon) rootState(role string) string {
	d.t.Helper()
	r := d.ok(200, "GET", "/api/storage/roots", nil)
	list, _ := r["roots"].([]any)
	for _, x := range list {
		if m := x.(map[string]any); m["role"] == role {
			return m["state"].(string)
		}
	}
	return ""
}
