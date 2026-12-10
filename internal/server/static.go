package server

import (
	"embed"
	"io/fs"
	"net/http"
	"path"
	"strconv"
	"strings"
)

// The web UI: plain HTML, CSS and ES modules, no build step (PLAN.md 2.1, 4). Every file under
// static/ (subdirectories included) is embedded and served at /static/<name>; adding a file
// needs no Go change as long as its extension is in staticTypes. Files with another extension,
// and names starting with "." or "_" (which go:embed leaves out), are not served.
//
// Static responses carry the headers of docs/API.md 1.3 like every other response, including
// Cache-Control: no-store (the UI is a few hundred kilobytes over loopback), and the strict CSP
// means the files may not rely on inline script, inline style or event-handler attributes.
//
//go:embed static
var staticFS embed.FS

var staticTypes = map[string]string{
	".html":  "text/html; charset=utf-8",
	".css":   "text/css; charset=utf-8",
	".js":    "text/javascript; charset=utf-8",
	".mjs":   "text/javascript; charset=utf-8",
	".json":  "application/json",
	".svg":   "image/svg+xml",
	".png":   "image/png",
	".jpg":   "image/jpeg",
	".jpeg":  "image/jpeg",
	".webp":  "image/webp",
	".gif":   "image/gif",
	".ico":   "image/x-icon",
	".woff2": "font/woff2",
	".woff":  "font/woff",
	".ttf":   "font/ttf",
	".txt":   "text/plain; charset=utf-8",
	".map":   "application/json",
}

// staticName maps a URL path to the embedded file it names, or "" when it names none.
func staticName(urlPath string) string {
	var name string
	switch {
	case urlPath == "/":
		name = "static/index.html"
	case strings.HasPrefix(urlPath, "/static/"):
		rel := strings.TrimPrefix(urlPath, "/static/")
		// embed.FS has no "..", but refuse anything that is not a clean relative name anyway.
		if rel == "" || path.Clean("/"+rel) != "/"+rel {
			return ""
		}
		name = "static/" + rel
	default:
		return ""
	}
	if _, ok := staticTypes[path.Ext(name)]; !ok {
		return ""
	}
	if st, err := fs.Stat(staticFS, name); err != nil || st.IsDir() {
		return ""
	}
	return name
}

// serveStatic answers "/" and "/static/*". It reports false when the path is not a static file,
// so the caller can go on to the API routes or a 404.
func (s *Server) serveStatic(w http.ResponseWriter, urlPath string) bool {
	name := staticName(urlPath)
	if name == "" {
		return false
	}
	data, err := staticFS.ReadFile(name)
	if err != nil {
		return false
	}
	h := w.Header()
	h.Set("Content-Type", staticTypes[path.Ext(name)])
	h.Set("Content-Length", strconv.Itoa(len(data)))
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(data)
	return true
}

// staticFiles lists the embedded files (for tests).
func staticFiles() []string {
	var out []string
	_ = fs.WalkDir(staticFS, "static", func(p string, d fs.DirEntry, err error) error {
		if err == nil && !d.IsDir() {
			out = append(out, strings.TrimPrefix(p, "static/"))
		}
		return nil
	})
	return out
}
