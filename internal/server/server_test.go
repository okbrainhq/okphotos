package server

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"path"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"
)

// startServer runs a server on a free loopback port with scratch state and cache directories.
func startServer(t *testing.T) *Server { return startServerWith(t, nil, nil) }

// syncBuffer is a goroutine-safe log sink: the server may log after a test's last statement.
type syncBuffer struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *syncBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *syncBuffer) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}

// startServerWith lets a test adjust the Config and register handlers before Serve.
func startServerWith(t *testing.T, cfg func(*Config), before func(*Server)) *Server {
	t.Helper()
	c := Config{StateDir: t.TempDir(), CacheDir: t.TempDir(), Port: 0,
		Logger: log.New(&syncBuffer{}, "", 0)}
	if cfg != nil {
		cfg(&c)
	}
	s, err := New(c)
	if err != nil {
		t.Fatal(err)
	}
	if before != nil {
		before(s)
	}
	if err := s.Listen(); err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	go func() { done <- s.Serve() }()
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if err := s.Shutdown(ctx); err != nil {
			t.Errorf("shutdown: %v", err)
		}
		if err := <-done; err != nil {
			t.Errorf("serve: %v", err)
		}
	})
	return s
}

type reqOpt func(*http.Request)

func withHost(h string) reqOpt      { return func(r *http.Request) { r.Host = h } }
func withHeader(k, v string) reqOpt { return func(r *http.Request) { r.Header.Set(k, v) } }
func withJSON(body string) reqOpt {
	return func(r *http.Request) {
		r.Body = io.NopCloser(strings.NewReader(body))
		r.ContentLength = int64(len(body))
		r.Header.Set("Content-Type", "application/json")
	}
}

// do sends one request straight to the listener. The Go client adds no Origin or Sec-Fetch-*
// headers, so each test controls exactly what a browser would have sent.
func do(t *testing.T, s *Server, method, path string, opts ...reqOpt) (*http.Response, []byte) {
	t.Helper()
	req, err := http.NewRequest(method, "http://127.0.0.1:"+strconv.Itoa(s.Port())+path, nil)
	if err != nil {
		t.Fatal(err)
	}
	for _, o := range opts {
		o(req)
	}
	res, err := http.DefaultTransport.RoundTrip(req)
	if err != nil {
		t.Fatal(err)
	}
	defer res.Body.Close()
	body, err := io.ReadAll(res.Body)
	if err != nil {
		t.Fatal(err)
	}
	return res, body
}

func wantError(t *testing.T, res *http.Response, body []byte, status int, code string) map[string]any {
	t.Helper()
	var obj map[string]any
	if err := json.Unmarshal(body, &obj); err != nil {
		t.Fatalf("status %d: body is not JSON: %q", res.StatusCode, body)
	}
	if res.StatusCode != status || obj["error"] != code {
		t.Fatalf("got %d %v, want %d %s (body %s)", res.StatusCode, obj["error"], status, code, body)
	}
	if msg, _ := obj["message"].(string); msg == "" {
		t.Fatalf("error %s has no message: %s", code, body)
	}
	if ct := res.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("error Content-Type = %q", ct)
	}
	return obj
}

func TestBindsLoopbackOnly(t *testing.T) {
	s := startServer(t)
	addr := s.ln.Addr().(*net.TCPAddr)
	if !addr.IP.Equal(net.IPv4(127, 0, 0, 1)) {
		t.Fatalf("listening on %v, want 127.0.0.1", addr.IP)
	}
	if !strings.HasPrefix(s.URL(), "http://127.0.0.1:") {
		t.Fatalf("URL = %s", s.URL())
	}
}

func TestStatus(t *testing.T) {
	s := startServer(t)
	res, body := do(t, s, "GET", "/api/status")
	if res.StatusCode != 200 {
		t.Fatalf("status %d: %s", res.StatusCode, body)
	}
	var st struct {
		App       string  `json:"app"`
		Version   string  `json:"version"`
		API       int     `json:"api"`
		PID       int     `json:"pid"`
		StartedAt string  `json:"started_at"`
		Port      int     `json:"port"`
		StateDir  string  `json:"state_dir"`
		CacheDir  string  `json:"cache_dir"`
		Library   *string `json:"library"`
		Core      struct {
			Version string   `json:"version"`
			ABI     int      `json:"abi"`
			Stub    *bool    `json:"stub"`
			Caps    []string `json:"caps"`
		} `json:"core"`
	}
	dec := json.NewDecoder(bytes.NewReader(body))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&st); err != nil {
		t.Fatalf("%v in %s", err, body)
	}
	if st.App != "okphotos" || st.Version != Version || st.API != APIVersion || st.PID != os.Getpid() ||
		st.Port != s.Port() || st.StateDir != s.cfg.StateDir || st.CacheDir != s.cfg.CacheDir {
		t.Fatalf("unexpected status %s", body)
	}
	if _, err := time.Parse(time.RFC3339, st.StartedAt); err != nil || !strings.HasSuffix(st.StartedAt, "Z") {
		t.Fatalf("started_at = %q", st.StartedAt)
	}
	if st.Core.Version == "" || st.Core.ABI < 1 || st.Core.Stub == nil || len(st.Core.Caps) < 2 {
		t.Fatalf("core = %+v", st.Core)
	}
	if !bytes.Contains(body, []byte(`"library":null`)) {
		t.Fatalf("library must be present and null: %s", body)
	}

	res, body = do(t, s, "GET", "/api/status?x=1")
	if obj := wantError(t, res, body, 400, "bad_request"); obj["param"] != "x" {
		t.Fatalf("param = %v", obj["param"])
	}
	// HEAD is accepted wherever GET is, with no body.
	res, body = do(t, s, "HEAD", "/api/status")
	if res.StatusCode != 200 || len(body) != 0 {
		t.Fatalf("HEAD: %d with %d body bytes", res.StatusCode, len(body))
	}
}

// docs/API.md 1.2: foreign Host, foreign Origin, cross-site fetch and a missing header are all
// refused, in that order, on every path.
func TestGuards(t *testing.T) {
	s := startServer(t)
	port := strconv.Itoa(s.Port())
	good := "127.0.0.1:" + port
	hdr := withHeader(HeaderName, "1")

	refused := []struct {
		name   string
		method string
		path   string
		opts   []reqOpt
		status int
		code   string
	}{
		{"foreign host", "GET", "/api/status", []reqOpt{withHost("evil.example:" + port)}, 421, "bad_host"},
		{"foreign host, no port", "GET", "/api/status", []reqOpt{withHost("evil.example")}, 421, "bad_host"},
		{"rebinding name with our port", "GET", "/", []reqOpt{withHost("127.0.0.1.evil.example:" + port)}, 421, "bad_host"},
		{"right name, wrong port", "GET", "/api/status", []reqOpt{withHost("127.0.0.1:1")}, 421, "bad_host"},
		{"right name, no port", "GET", "/api/status", []reqOpt{withHost("localhost")}, 421, "bad_host"},
		{"LAN address", "GET", "/api/status", []reqOpt{withHost("192.168.1.10:" + port)}, 421, "bad_host"},
		{"IPv6 loopback", "GET", "/api/status", []reqOpt{withHost("[::1]:" + port)}, 421, "bad_host"},
		{"foreign host on a static file", "GET", "/static/theme.css", []reqOpt{withHost("evil.example:" + port)}, 421, "bad_host"},
		{"foreign host wins over the header", "POST", "/api/assets/marks", []reqOpt{withHost("evil.example:" + port), hdr}, 421, "bad_host"},

		{"foreign origin", "GET", "/api/status", []reqOpt{withHeader("Origin", "http://evil.example")}, 403, "origin_not_allowed"},
		{"null origin", "GET", "/api/status", []reqOpt{withHeader("Origin", "null")}, 403, "origin_not_allowed"},
		{"https origin", "GET", "/api/status", []reqOpt{withHeader("Origin", "https://"+good)}, 403, "origin_not_allowed"},
		{"origin with another port", "GET", "/api/status", []reqOpt{withHeader("Origin", "http://127.0.0.1:1")}, 403, "origin_not_allowed"},
		{"foreign origin with the header", "POST", "/api/assets/marks", []reqOpt{withHeader("Origin", "http://evil.example"), hdr}, 403, "origin_not_allowed"},
		{"foreign origin on the page", "GET", "/", []reqOpt{withHeader("Origin", "http://evil.example")}, 403, "origin_not_allowed"},

		{"cross-site fetch", "GET", "/api/status", []reqOpt{withHeader("Sec-Fetch-Site", "cross-site")}, 403, "cross_site_request"},
		{"same-site fetch", "GET", "/api/status", []reqOpt{withHeader("Sec-Fetch-Site", "same-site")}, 403, "cross_site_request"},
		{"cross-site image", "GET", "/api/dev/chart", []reqOpt{withHeader("Sec-Fetch-Site", "cross-site")}, 403, "cross_site_request"},
		{"cross-site with the header", "POST", "/api/assets/marks", []reqOpt{withHeader("Sec-Fetch-Site", "cross-site"), hdr}, 403, "cross_site_request"},
		{"cross-site as a second value", "GET", "/api/status", []reqOpt{withHeader("Sec-Fetch-Site", "same-origin"), func(r *http.Request) { r.Header.Add("Sec-Fetch-Site", "cross-site") }}, 403, "cross_site_request"},
		{"second foreign origin", "GET", "/api/status", []reqOpt{withHeader("Origin", "http://"+good), func(r *http.Request) { r.Header.Add("Origin", "http://evil.example") }}, 403, "origin_not_allowed"},
		{"PATCH without the header", "PATCH", "/api/storage/roots", nil, 403, "header_required"},

		{"POST without the header", "POST", "/api/assets/marks", []reqOpt{withJSON(`{"ids":[1],"rating":3}`)}, 403, "header_required"},
		{"POST with a wrong header value", "POST", "/api/assets/marks", []reqOpt{withHeader(HeaderName, "yes")}, 403, "header_required"},
		{"PUT without the header", "PUT", "/api/storage/roots", nil, 403, "header_required"},
		{"DELETE without the header", "DELETE", "/api/filters/1", nil, 403, "header_required"},
		{"POST without the header to an unknown path", "POST", "/nope", nil, 403, "header_required"},
		{"non-mutating POST without the header", "POST", "/api/develop/render", nil, 403, "header_required"},

		{"OPTIONS preflight", "OPTIONS", "/api/assets/marks", []reqOpt{withHeader("Origin", "http://"+good), withHeader("Access-Control-Request-Method", "POST")}, 405, "method_not_allowed"},
	}
	for _, c := range refused {
		t.Run(c.name, func(t *testing.T) {
			res, body := do(t, s, c.method, c.path, c.opts...)
			wantError(t, res, body, c.status, c.code)
			if v := res.Header.Get("Access-Control-Allow-Origin"); v != "" {
				t.Fatalf("CORS header present: %q", v)
			}
		})
	}

	allowed := []struct {
		name   string
		method string
		path   string
		opts   []reqOpt
		status int
	}{
		{"plain GET", "GET", "/api/status", nil, 200},
		{"localhost name", "GET", "/api/status", []reqOpt{withHost("localhost:" + port)}, 200},
		{"upper-case host", "GET", "/api/status", []reqOpt{withHost("LOCALHOST:" + port)}, 200},
		{"same origin", "GET", "/api/status", []reqOpt{withHeader("Origin", "http://"+good), withHeader("Sec-Fetch-Site", "same-origin")}, 200},
		{"localhost origin", "GET", "/api/status", []reqOpt{withHost("localhost:" + port), withHeader("Origin", "http://localhost:"+port)}, 200},
		{"typed into the address bar", "GET", "/", []reqOpt{withHeader("Sec-Fetch-Site", "none")}, 200},
		{"GET needs no header", "GET", "/api/dev/chart?w=16&h=16", nil, 200},
		// With the header a mutation passes the guards and reaches its (not yet built) handler.
		{"POST with the header", "POST", "/api/assets/marks", []reqOpt{hdr, withJSON(`{"ids":[1],"rating":3}`)}, 501},
		{"POST with the header and same origin", "POST", "/api/assets/marks", []reqOpt{hdr, withHeader("Origin", "http://"+good), withHeader("Sec-Fetch-Site", "same-origin")}, 501},
	}
	for _, c := range allowed {
		t.Run(c.name, func(t *testing.T) {
			res, body := do(t, s, c.method, c.path, c.opts...)
			if res.StatusCode != c.status {
				t.Fatalf("got %d, want %d (%s)", res.StatusCode, c.status, body)
			}
		})
	}
}

func TestResponseHeaders(t *testing.T) {
	s := startServer(t)
	for _, path := range []string{"/", "/static/theme.css", "/api/status", "/api/dev/chart?w=16&h=16", "/api/nope", "/api/assets"} {
		res, _ := do(t, s, "GET", path)
		h := res.Header
		csp := h.Get("Content-Security-Policy")
		for _, want := range []string{"default-src 'none'", "script-src 'self'", "style-src 'self'", "connect-src 'self'",
			"frame-ancestors 'none'", "base-uri 'none'", "form-action 'none'"} {
			if !strings.Contains(csp, want) {
				t.Errorf("%s: CSP lacks %q: %s", path, want, csp)
			}
		}
		if strings.Contains(csp, "unsafe") || strings.Contains(csp, "*") {
			t.Errorf("%s: CSP is not strict: %s", path, csp)
		}
		for k, want := range map[string]string{
			"X-Content-Type-Options":       "nosniff",
			"Cross-Origin-Opener-Policy":   "same-origin",
			"Cross-Origin-Resource-Policy": "same-origin",
			"Referrer-Policy":              "no-referrer",
			"Cache-Control":                "no-store",
		} {
			if got := h.Get(k); got != want {
				t.Errorf("%s: %s = %q, want %q", path, k, got, want)
			}
		}
	}
	// A refused request carries them too.
	res, _ := do(t, s, "GET", "/api/status", withHost("evil.example"))
	if res.Header.Get("Content-Security-Policy") == "" || res.Header.Get("X-Content-Type-Options") != "nosniff" {
		t.Error("guard failure response lacks the base headers")
	}
}

// The embedded UI (owned by WP-D1) is served with the right types and works under the strict
// CSP. The checks are generic so that D1 can change the files freely.
func TestStaticShell(t *testing.T) {
	s := startServer(t)
	res, body := do(t, s, "GET", "/")
	if res.StatusCode != 200 || res.Header.Get("Content-Type") != "text/html; charset=utf-8" {
		t.Fatalf("GET / = %d %s", res.StatusCode, res.Header.Get("Content-Type"))
	}
	page := string(body)
	if !strings.Contains(page, "<title>") || !regexp.MustCompile(`<script[^>]+type="module"[^>]+src="\./static/[^"]+\.js"`).MatchString(page) {
		t.Errorf("index.html does not load a module script from ./static/")
	}
	files := staticFiles()
	if len(files) == 0 {
		t.Fatal("nothing embedded")
	}
	// The strict CSP forbids inline script and style; no page may rely on either.
	inlineScript := regexp.MustCompile(`(?i)<script(\s[^>]*)?>\s*[^<\s]`)
	inlineStyle := regexp.MustCompile(`(?i)<style|\sstyle=|\son[a-z]+=|javascript:`)
	for _, name := range files {
		if path.Ext(name) != ".html" {
			continue
		}
		data, _ := staticFS.ReadFile("static/" + name)
		if inlineScript.Match(data) || inlineStyle.Match(data) {
			t.Errorf("%s contains inline script, style or event handlers", name)
		}
	}
	// Everything the page references is served.
	for _, m := range regexp.MustCompile(`(?:href|src)="\./(static/[^"]+)"`).FindAllStringSubmatch(page, -1) {
		if res, _ := do(t, s, "GET", "/"+m[1]); res.StatusCode != 200 {
			t.Errorf("GET /%s = %d", m[1], res.StatusCode)
		}
	}
	// Every embedded file with a known extension is served with its type and the base headers.
	for _, name := range files {
		ctype, known := staticTypes[path.Ext(name)]
		res, body := do(t, s, "GET", "/static/"+name)
		if !known {
			if res.StatusCode != 404 {
				t.Errorf("GET /static/%s (unknown type) = %d", name, res.StatusCode)
			}
			continue
		}
		if res.StatusCode != 200 || res.Header.Get("Content-Type") != ctype || res.Header.Get("Content-Length") != strconv.Itoa(len(body)) ||
			res.Header.Get("Cache-Control") != "no-store" || res.Header.Get("Content-Security-Policy") != CSP {
			t.Errorf("GET /static/%s = %d %q (%d bytes) %v", name, res.StatusCode, res.Header.Get("Content-Type"), len(body), res.Header)
		}
		res, body = do(t, s, "HEAD", "/static/"+name)
		if res.StatusCode != 200 || len(body) != 0 || res.Header.Get("Content-Type") != ctype {
			t.Errorf("HEAD /static/%s = %d, %d body bytes", name, res.StatusCode, len(body))
		}
	}

	for _, p := range []string{"/static/", "/static/missing.css", "/static/../server.go", "/static/%2e%2e/static.go",
		"/static/theme.css/", "/static//theme.css", "/index.html", "/favicon.ico", "/static", "/static/.hidden.js"} {
		res, body := do(t, s, "GET", p)
		wantError(t, res, body, 404, "not_found")
	}
	res, body = do(t, s, "POST", "/", withHeader(HeaderName, "1"))
	wantError(t, res, body, 405, "method_not_allowed")
}

// The synthetic chart travels C -> cgo -> HTTP as a raw RGBA8 frame (docs/API.md 6.3).
func TestChartEndpoint(t *testing.T) {
	s := startServer(t)
	res, body := do(t, s, "GET", "/api/dev/chart")
	if res.StatusCode != 200 {
		t.Fatalf("status %d: %s", res.StatusCode, body)
	}
	h := res.Header
	if h.Get("Content-Type") != "application/octet-stream" || h.Get("X-OKPhotos-Width") != "960" ||
		h.Get("X-OKPhotos-Height") != "640" || h.Get("X-OKPhotos-Format") != "rgba8" {
		t.Fatalf("frame headers: %v", h)
	}
	if len(body) != 960*640*4 {
		t.Fatalf("frame is %d bytes, want %d", len(body), 960*640*4)
	}
	px := func(buf []byte, w, x, y int) [4]byte {
		i := (y*w + x) * 4
		return [4]byte{buf[i], buf[i+1], buf[i+2], buf[i+3]}
	}
	near := func(a, b [4]byte) bool {
		for i := range a {
			if d := int(a[i]) - int(b[i]); d < -1 || d > 1 {
				return false
			}
		}
		return true
	}
	for _, c := range []struct {
		name string
		x, y int
		want [4]byte
	}{
		{"top-left marker (red)", 28, 20, [4]byte{255, 0, 0, 255}},
		{"top-right marker (green)", 932, 20, [4]byte{0, 255, 0, 255}},
		{"bottom-left marker (blue)", 28, 620, [4]byte{0, 0, 255, 255}},
		{"bottom-right marker (white)", 932, 620, [4]byte{255, 255, 255, 255}},
		{"yellow bar", 180, 96, [4]byte{225, 225, 0, 255}},
		{"blue bar", 780, 96, [4]byte{0, 0, 225, 255}},
	} {
		if got := px(body, 960, c.x, c.y); !near(got, c.want) {
			t.Errorf("%s at (%d,%d) = %v, want %v", c.name, c.x, c.y, got, c.want)
		}
	}

	// Parameters reach the C renderer.
	res, small := do(t, s, "GET", "/api/dev/chart?w=240&h=160&exposure=-1")
	if res.StatusCode != 200 || len(small) != 240*160*4 || res.Header.Get("X-OKPhotos-Width") != "240" {
		t.Fatalf("small chart: %d, %d bytes", res.StatusCode, len(small))
	}
	if got := px(small, 240, 45, 24); !near(got, [4]byte{165, 165, 0, 255}) {
		t.Errorf("yellow bar at -1 EV = %v, want about (165,165,0)", got)
	}

	for _, c := range []struct{ query, param string }{
		{"w=15", "w"}, {"w=4097", "w"}, {"w=abc", "w"}, {"w=", "w"}, {"w=100&w=200", "w"},
		{"h=0", "h"}, {"h=1e3", "h"},
		{"exposure=5.5", "exposure"}, {"exposure=-6", "exposure"}, {"exposure=NaN", "exposure"}, {"exposure=x", "exposure"},
		{"scale=2", "scale"},
	} {
		res, body := do(t, s, "GET", "/api/dev/chart?"+c.query)
		if obj := wantError(t, res, body, 400, "bad_request"); obj["param"] != c.param {
			t.Errorf("%s: param = %v, want %s", c.query, obj["param"], c.param)
		}
	}
	res, body = do(t, s, "POST", "/api/dev/chart", withHeader(HeaderName, "1"))
	wantError(t, res, body, 405, "method_not_allowed")
}

func TestRouting(t *testing.T) {
	s := startServer(t)
	hdr := withHeader(HeaderName, "1")
	// Every planned endpoint answers 501 with its owner until its package lands.
	for _, p := range planned {
		if s.Implemented(p.method, p.pattern) {
			continue
		}
		path := regexp.MustCompile(`\{[a-z_]+\}`).ReplaceAllString(p.pattern, "7")
		res, body := do(t, s, p.method, path, hdr)
		obj := wantError(t, res, body, 501, "not_implemented")
		if obj["owner"] != p.owner {
			t.Errorf("%s %s: owner = %v, want %s", p.method, p.pattern, obj["owner"], p.owner)
		}
	}
	for _, c := range []struct {
		method, path string
		status       int
		code         string
	}{
		{"GET", "/api/nope", 404, "not_found"},
		{"GET", "/api", 404, "not_found"},
		{"GET", "/api/status/", 404, "not_found"},
		{"GET", "/api/assets//edit", 404, "not_found"},
		{"GET", "/img/thumb/abc", 404, "not_found"},
		{"DELETE", "/api/status", 405, "method_not_allowed"},
		{"PUT", "/api/assets/marks", 405, "method_not_allowed"},
		{"POST", "/api/assets/7", 405, "method_not_allowed"},
		{"GET", "/api/assets/keywords", 405, "method_not_allowed"},
		{"GET", "/api/assets/marks", 405, "method_not_allowed"},
		{"PATCH", "/api/storage/roots", 405, "method_not_allowed"},
	} {
		res, body := do(t, s, c.method, c.path, hdr)
		wantError(t, res, body, c.status, c.code)
	}
}

// A literal segment wins over a {name} segment, and re-registering takes an endpoint over.
func TestRouterPrecedence(t *testing.T) {
	var rt router
	hit := ""
	mk := func(name string) func(http.ResponseWriter, *http.Request, map[string]string) {
		return func(_ http.ResponseWriter, _ *http.Request, p map[string]string) { hit = name + ":" + p["id"] }
	}
	rt.add("GET", "/api/assets/{id}", "C2", mk("one"))
	rt.add("GET", "/api/assets/facets", "C2", mk("facets"))
	rt.add("GET", "/api/assets/{id}/edit", "C3", mk("edit"))
	for path, want := range map[string]string{
		"/api/assets/42":      "one:42",
		"/api/assets/facets":  "facets:",
		"/api/assets/42/edit": "edit:42",
	} {
		r, params, _ := rt.find("GET", path)
		if r == nil {
			t.Fatalf("%s: no route", path)
		}
		r.handle(nil, nil, params)
		if hit != want {
			t.Errorf("%s -> %s, want %s", path, hit, want)
		}
	}
	if r, _, known := rt.find("POST", "/api/assets/42"); r != nil || !known {
		t.Errorf("POST on a GET path: route=%v known=%v", r, known)
	}
	// A literal endpoint of another method wins over a {name} pattern of this one (405).
	rt.add("POST", "/api/assets/keywords", "C2", mk("keywords"))
	if r, _, known := rt.find("GET", "/api/assets/keywords"); r != nil || !known {
		t.Errorf("GET on a POST-only literal path: route=%v known=%v", r, known)
	}
	if r, _, _ := rt.find("POST", "/api/assets/keywords"); r == nil || r.pattern != "/api/assets/keywords" {
		t.Errorf("POST /api/assets/keywords: route=%v", r)
	}
	if r, _, known := rt.find("GET", "/api/other"); r != nil || known {
		t.Errorf("unknown path: route=%v known=%v", r, known)
	}
	rt.add("GET", "/api/assets/facets", "C2", mk("replaced"))
	r, params, _ := rt.find("HEAD", "/api/assets/facets")
	r.handle(nil, nil, params)
	if hit != "replaced:" || len(rt.routes) != 4 {
		t.Errorf("re-registration: hit=%s routes=%d", hit, len(rt.routes))
	}
}

// The route table and the endpoint index of docs/API.md section 12 list the same endpoints.
func TestPlannedRoutesMatchContract(t *testing.T) {
	doc, err := os.ReadFile("../../docs/API.md")
	if err != nil {
		t.Fatal(err)
	}
	text := string(doc)
	start := strings.Index(text, "## 12. Endpoint index and owners")
	end := strings.Index(text, "## 13.")
	if start < 0 || end < start {
		t.Fatal("docs/API.md: section 12 not found")
	}
	inDoc := map[string]bool{}
	for _, m := range regexp.MustCompile("`(GET|POST|PUT|DELETE) (/[^`]*)`").FindAllStringSubmatch(text[start:end], -1) {
		inDoc[m[1]+" "+m[2]] = true
	}
	inCode := map[string]bool{"GET /": true, "GET /static/*": true}
	s := startServer(t)
	for _, r := range s.router.routes {
		inCode[r.method+" "+r.pattern] = true
	}
	var missing, extra []string
	for k := range inDoc {
		if !inCode[k] {
			missing = append(missing, k)
		}
	}
	for k := range inCode {
		if !inDoc[k] {
			extra = append(extra, k)
		}
	}
	sort.Strings(missing)
	sort.Strings(extra)
	if len(missing)+len(extra) > 0 {
		t.Fatalf("docs/API.md section 12 and internal/server/routes.go disagree\n  in the contract only: %v\n  in the code only: %v", missing, extra)
	}
	if len(inDoc) < 60 {
		t.Fatalf("only %d endpoints parsed from the contract", len(inDoc))
	}
}

func TestDecodeJSONBody(t *testing.T) {
	type marks struct {
		IDs    []int `json:"ids"`
		Rating *int  `json:"rating"`
	}
	mk := func(body, ctype string) *http.Request {
		r, _ := http.NewRequest("POST", "http://x/", strings.NewReader(body))
		if ctype != "" {
			r.Header.Set("Content-Type", ctype)
		}
		return r
	}
	var m marks
	if herr := DecodeJSONBody(mk(`{"ids":[1,2],"rating":3}`, "application/json; charset=utf-8"), &m, false); herr != nil {
		t.Fatal(herr)
	}
	if len(m.IDs) != 2 || m.Rating == nil || *m.Rating != 3 {
		t.Fatalf("decoded %+v", m)
	}
	if herr := DecodeJSONBody(mk("", ""), &m, true); herr != nil {
		t.Fatalf("empty body with allowEmpty: %v", herr)
	}
	for _, c := range []struct {
		name, body, ctype string
		status            int
		code, param       string
	}{
		{"no content type", `{}`, "", 415, "unsupported_media_type", ""},
		{"form post", `ids=1`, "application/x-www-form-urlencoded", 415, "unsupported_media_type", ""},
		{"empty", ``, "application/json", 400, "invalid_json", ""},
		{"array", `[1]`, "application/json", 400, "invalid_json", ""},
		{"truncated", `{"ids":[1`, "application/json", 400, "invalid_json", ""},
		{"trailing data", `{"ids":[1]} {}`, "application/json", 400, "invalid_json", ""},
		{"unknown field", `{"ids":[1],"stars":3}`, "application/json", 400, "bad_request", "stars"},
		{"wrong type", `{"ids":"1"}`, "application/json", 400, "bad_request", "ids"},
		{"too large", `{"ids":[` + strings.Repeat("1,", MaxJSONBody/2) + `1]}`, "application/json", 413, "too_large", ""},
	} {
		var v marks
		herr := DecodeJSONBody(mk(c.body, c.ctype), &v, false)
		if herr == nil || herr.Status != c.status || herr.Code != c.code {
			t.Errorf("%s: got %v, want %d %s", c.name, herr, c.status, c.code)
			continue
		}
		if c.param != "" && fmt.Sprint(herr.Extra["param"]) != c.param {
			t.Errorf("%s: param = %v, want %s", c.name, herr.Extra["param"], c.param)
		}
	}
}
