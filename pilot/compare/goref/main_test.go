//go:build okpcompare

package main

import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// scratch makes a disposable directory under the repository's build/ (same fs as the C side).
func scratch(t *testing.T) string {
	t.Helper()
	build, err := filepath.Abs(filepath.Join("..", "..", "..", "build"))
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(build, 0o755); err != nil {
		t.Fatal(err)
	}
	d, err := os.MkdirTemp(build, "goref-test-")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		filepath.WalkDir(d, func(p string, e os.DirEntry, err error) error {
			if err == nil && e.IsDir() {
				os.Chmod(p, 0o700)
			}
			return nil
		})
		os.RemoveAll(d)
	})
	return d
}

func testJPEG(t *testing.T, seed int) []byte {
	t.Helper()
	img := image.NewRGBA(image.Rect(0, 0, 48, 32))
	for y := 0; y < 32; y++ {
		for x := 0; x < 48; x++ {
			img.Set(x, y, color.RGBA{uint8(seed * 40), uint8(x * 5), uint8(y * 7), 255})
		}
	}
	var b bytes.Buffer
	if err := jpeg.Encode(&b, img, nil); err != nil {
		t.Fatal(err)
	}
	return b.Bytes()
}

func shaOf(s string) string {
	sum := sha256.Sum256([]byte(s))
	return hex.EncodeToString(sum[:])
}

// writeThumb places data at root/thumbs/ab/cd/<sha>-<rev>.jpg.
func writeThumb(t *testing.T, root, sha string, rev int64, data []byte) string {
	t.Helper()
	p := filepath.Join(root, "thumbs", sha[0:2], sha[2:4], fmt.Sprintf("%s-%d.jpg", sha, rev))
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, data, 0o644); err != nil {
		t.Fatal(err)
	}
	return p
}

// readOnly makes the input tree read-only so any write into it fails.
func readOnly(t *testing.T, root string) {
	t.Helper()
	var dirs []string
	filepath.WalkDir(root, func(p string, e os.DirEntry, err error) error {
		if err != nil {
			t.Fatal(err)
		}
		if e.IsDir() {
			dirs = append(dirs, p)
		} else {
			os.Chmod(p, 0o444)
		}
		return nil
	})
	for i := len(dirs) - 1; i >= 0; i-- {
		os.Chmod(dirs[i], 0o555)
	}
}

func snapshot(t *testing.T, root string) string {
	t.Helper()
	var b strings.Builder
	filepath.WalkDir(root, func(p string, e os.DirEntry, err error) error {
		if err != nil {
			t.Fatal(err)
		}
		info, _ := e.Info()
		data := []byte{}
		if e.Type().IsRegular() {
			data, _ = os.ReadFile(p)
		}
		fmt.Fprintf(&b, "%s %v %d %x\n", p, info.Mode(), info.ModTime().UnixNano(), sha256.Sum256(data))
		return nil
	})
	return b.String()
}

func TestServesSeededThumbs(t *testing.T) {
	dir := scratch(t)
	input := filepath.Join(dir, "input")
	work := filepath.Join(dir, "work")
	type want struct {
		sha  string
		rev  int64
		data []byte
	}
	wants := []want{{shaOf("a"), 0, testJPEG(t, 1)}, {shaOf("b"), 3, testJPEG(t, 2)}, {shaOf("c"), 1, testJPEG(t, 3)}}
	for _, w := range wants {
		writeThumb(t, input, w.sha, w.rev, w.data)
	}
	readOnly(t, input)
	before := snapshot(t, input)

	pr, pw := io.Pipe()
	sigs := make(chan os.Signal, 1)
	stdinR, stdinW := io.Pipe()
	var stderr bytes.Buffer
	exit := make(chan int, 1)
	go func() {
		code := run([]string{"-thumbs", input, "-work", work, "-exit-on-eof"}, stdinR, pw, &stderr, sigs)
		pw.Close()
		exit <- code
	}()
	line, err := bufio.NewReader(pr).ReadString('\n')
	if err != nil {
		t.Fatalf("no ready line: %v\n%s", err, stderr.String())
	}
	go io.Copy(io.Discard, pr)
	var ready struct {
		Ready    bool   `json:"ready"`
		URL      string `json:"url"`
		Manifest string `json:"manifest"`
		Count    int    `json:"count"`
	}
	if err := json.Unmarshal([]byte(line), &ready); err != nil || !ready.Ready || ready.Count != len(wants) {
		t.Fatalf("ready line %q: %v", line, err)
	}
	if !strings.HasPrefix(ready.URL, "http://127.0.0.1:") {
		t.Fatalf("url %q", ready.URL)
	}
	data, err := os.ReadFile(ready.Manifest)
	if err != nil {
		t.Fatal(err)
	}
	var m manifest
	if err := json.Unmarshal(data, &m); err != nil {
		t.Fatal(err)
	}
	if m.URL != ready.URL || m.Work != work || len(m.Thumbs) != len(wants) || m.WorkDev == 0 || m.WorkDev != m.InputDev {
		t.Fatalf("manifest %+v", m)
	}
	for _, d := range []string{m.State, m.Cache, m.Temp, m.Catalog, os.Getenv("HOME"), os.Getenv("TMPDIR")} {
		if !strings.HasPrefix(d, work+string(filepath.Separator)) {
			t.Fatalf("%s is outside the work directory", d)
		}
	}

	client := &http.Client{Timeout: 10 * time.Second, Transport: &http.Transport{Proxy: nil}}
	get := func(path string, hdr ...string) (*http.Response, []byte) {
		t.Helper()
		req, _ := http.NewRequest("GET", ready.URL+path, nil)
		for i := 0; i+1 < len(hdr); i += 2 {
			req.Header.Set(hdr[i], hdr[i+1])
		}
		resp, err := client.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		defer resp.Body.Close()
		body, err := io.ReadAll(resp.Body)
		if err != nil {
			t.Fatal(err)
		}
		return resp, body
	}
	byPath := map[string]thumb{}
	for _, th := range m.Thumbs {
		byPath[th.Path] = th
	}
	for _, w := range wants {
		path := fmt.Sprintf("/img/thumb/%s/%d", w.sha, w.rev)
		th, ok := byPath[path]
		sum := sha256.Sum256(w.data)
		if !ok || th.Bytes != int64(len(w.data)) || th.SHA256 != hex.EncodeToString(sum[:]) {
			t.Fatalf("manifest entry for %s: %+v", path, th)
		}
		if cached, err := os.ReadFile(th.CacheFile); err != nil || !bytes.Equal(cached, w.data) ||
			!strings.HasPrefix(th.CacheFile, m.Cache+"/thumbs/"+w.sha[:2]+"/"+w.sha[2:4]+"/") {
			t.Fatalf("cache file %s: %v", th.CacheFile, err)
		}
		resp, body := get(path)
		if resp.StatusCode != 200 || !bytes.Equal(body, w.data) || resp.Header.Get("ETag") != th.ETag ||
			resp.Header.Get("Content-Type") != "image/jpeg" ||
			resp.Header.Get("Cache-Control") != "private, max-age=31536000, immutable" {
			t.Fatalf("GET %s: %d %v (%d bytes)", path, resp.StatusCode, resp.Header, len(body))
		}
		if resp, _ := get(path, "If-None-Match", th.ETag); resp.StatusCode != 304 {
			t.Fatalf("conditional GET %s: %d", path, resp.StatusCode)
		}
	}
	if resp, _ := get("/img/thumb/" + shaOf("missing") + "/0"); resp.StatusCode != 404 {
		t.Fatalf("unknown sha: %d", resp.StatusCode)
	}

	stdinW.Close() // the harness went away
	select {
	case code := <-exit:
		if code != 0 {
			t.Fatalf("exit %d\n%s", code, stderr.String())
		}
	case <-time.After(20 * time.Second):
		t.Fatal("no exit after stdin EOF")
	}
	if _, err := os.Lstat(work); !os.IsNotExist(err) {
		t.Fatalf("work directory left behind: %v", err)
	}
	if after := snapshot(t, input); after != before {
		t.Fatalf("input changed:\n%s\n---\n%s", before, after)
	}
	if _, err := client.Get(ready.URL + "/api/status"); err == nil {
		t.Fatal("server still answers after exit")
	}
}

func TestSignalStops(t *testing.T) {
	dir := scratch(t)
	input, work := filepath.Join(dir, "input"), filepath.Join(dir, "work")
	writeThumb(t, input, shaOf("s"), 2, testJPEG(t, 4))
	pr, pw := io.Pipe()
	sigs := make(chan os.Signal, 1)
	exit := make(chan int, 1)
	var stderr bytes.Buffer
	go func() {
		exit <- run([]string{"-thumbs", input, "-work", work}, strings.NewReader(""), pw, &stderr, sigs)
		pw.Close()
	}()
	if _, err := bufio.NewReader(pr).ReadString('\n'); err != nil {
		t.Fatalf("no ready line: %v\n%s", err, stderr.String())
	}
	go io.Copy(io.Discard, pr)
	sigs <- syscall.SIGTERM
	if code := <-exit; code != 0 {
		t.Fatalf("exit %d\n%s", code, stderr.String())
	}
	if _, err := os.Lstat(work); !os.IsNotExist(err) {
		t.Fatalf("work directory left behind: %v", err)
	}
}

func TestRefusesBadInput(t *testing.T) {
	good := testJPEG(t, 5)
	sha := shaOf("x")
	cases := []struct {
		name  string
		setup func(t *testing.T, input, dir string) (work string)
		code  int
	}{
		{"work outside build", func(t *testing.T, input, dir string) string {
			writeThumb(t, input, sha, 0, good)
			return filepath.Join(filepath.Dir(filepath.Dir(dir)), "goref-not-build") // the repository root
		}, exitUsage},
		{"work exists", func(t *testing.T, input, dir string) string {
			writeThumb(t, input, sha, 0, good)
			os.Mkdir(filepath.Join(dir, "work"), 0o700)
			return filepath.Join(dir, "work")
		}, exitUsage},
		{"work inside input", func(t *testing.T, input, dir string) string {
			writeThumb(t, input, sha, 0, good)
			return filepath.Join(input, "work")
		}, exitUsage},
		{"no thumbs dir", func(t *testing.T, input, dir string) string {
			os.MkdirAll(input, 0o755)
			return filepath.Join(dir, "work")
		}, exitUsage},
		{"empty", func(t *testing.T, input, dir string) string {
			os.MkdirAll(filepath.Join(input, "thumbs"), 0o755)
			return filepath.Join(dir, "work")
		}, exitFail},
		{"symlink", func(t *testing.T, input, dir string) string {
			p := writeThumb(t, input, sha, 0, good)
			other := filepath.Join(dir, "elsewhere.jpg")
			os.WriteFile(other, good, 0o644)
			os.Remove(p)
			os.Symlink(other, p)
			return filepath.Join(dir, "work")
		}, exitFail},
		{"wrong shard", func(t *testing.T, input, dir string) string {
			p := filepath.Join(input, "thumbs", "00", "00", sha+"-0.jpg")
			os.MkdirAll(filepath.Dir(p), 0o755)
			os.WriteFile(p, good, 0o644)
			return filepath.Join(dir, "work")
		}, exitFail},
		{"stray file", func(t *testing.T, input, dir string) string {
			writeThumb(t, input, sha, 0, good)
			os.WriteFile(filepath.Join(input, "thumbs", sha[:2], "notes.txt"), []byte("x"), 0o644)
			return filepath.Join(dir, "work")
		}, exitFail},
		{"two revs", func(t *testing.T, input, dir string) string {
			writeThumb(t, input, sha, 0, good)
			writeThumb(t, input, sha, 1, good)
			return filepath.Join(dir, "work")
		}, exitFail},
		{"not a jpeg", func(t *testing.T, input, dir string) string {
			writeThumb(t, input, sha, 0, []byte("not a jpeg at all"))
			return filepath.Join(dir, "work")
		}, exitFail},
		{"non-canonical name", func(t *testing.T, input, dir string) string {
			p := filepath.Join(input, "thumbs", sha[:2], sha[2:4], sha+"-01.jpg")
			os.MkdirAll(filepath.Dir(p), 0o755)
			os.WriteFile(p, good, 0o644)
			return filepath.Join(dir, "work")
		}, exitFail},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			dir := scratch(t)
			input := filepath.Join(dir, "input")
			work := c.setup(t, input, dir)
			_, existed := os.Lstat(work)
			var out, stderr bytes.Buffer
			code := run([]string{"-thumbs", input, "-work", work}, strings.NewReader(""), &out, &stderr, make(chan os.Signal))
			if code != c.code || out.Len() != 0 {
				t.Fatalf("exit %d (want %d), stdout %q, stderr %s", code, c.code, out.String(), stderr.String())
			}
			t.Log(strings.TrimSpace(stderr.String()))
			if _, err := os.Lstat(work); existed != nil && !os.IsNotExist(err) {
				t.Fatalf("work directory created: %v", err)
			}
		})
	}
}
