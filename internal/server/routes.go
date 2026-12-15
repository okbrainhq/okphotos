package server

import (
	"fmt"
	"net/http"
)

// HandlerFunc handles one endpoint. p holds the values of the {name} segments of the pattern.
type HandlerFunc func(w http.ResponseWriter, r *http.Request, p Params)

// Params are the {name} segments of a matched pattern: "/api/jobs/{id}" gives p["id"].
type Params = map[string]string

// planned is the endpoint index of docs/API.md section 12. Each endpoint answers
// 501 not_implemented, naming its owner, until a handler is installed with Handle. Keep this
// list in step with docs/API.md; TestPlannedRoutesMatchContract compares the two.
//
// needsLibrary marks the endpoints that need a catalog: before a library exists (and while
// Library.Ready says so) the server answers them itself with 409 no_library, so handlers can
// assume a catalog. The exceptions are those listed in docs/API.md 1.5.
var planned = []struct {
	method, pattern, owner string
	needsLibrary           bool // docs/API.md 1.5: 409 no_library before a library exists
}{
	// System (WP-00, C1): implemented in this package
	{"GET", "/api/status", "WP-00", false},
	{"GET", "/api/dev/chart", "WP-00", false},
	// System (C1)
	{"GET", "/api/events", "C1", false},
	{"GET", "/api/jobs", "C1", false},
	{"GET", "/api/jobs/{id}", "C1", false},
	{"POST", "/api/jobs/{id}/cancel", "C1", false},
	// Library (C2)
	{"GET", "/api/folders", "C2", true},
	{"POST", "/api/folders", "C2", true},
	{"GET", "/api/assets", "C2", true},
	{"GET", "/api/assets/{id}", "C2", true},
	{"GET", "/api/assets/ids", "C2", true},
	{"POST", "/api/assets/batch", "C2", true},
	{"GET", "/api/assets/facets", "C2", true},
	{"POST", "/api/assets/marks", "C2", true},
	{"POST", "/api/assets/trash", "C2", true},
	{"POST", "/api/assets/move", "C2", true},
	{"POST", "/api/assets/virtual-copy", "C2", true},
	{"POST", "/api/assets/duplicate", "C2", true},
	{"GET", "/api/filters", "C2", true},
	{"POST", "/api/filters", "C2", true},
	{"DELETE", "/api/filters/{id}", "C2", true},
	{"GET", "/api/keywords", "C2", true},
	{"POST", "/api/assets/keywords", "C2", true},
	{"GET", "/api/collections", "C2", true},
	{"POST", "/api/collections", "C2", true},
	{"POST", "/api/collections/{id}/assets", "C2", true},
	{"DELETE", "/api/collections/{id}", "C2", true},
	// Images (C2)
	{"GET", "/img/thumb/{sha}/{rev}", "C2", true},
	{"GET", "/img/preview/{sha}/{rev}", "C2", true},
	{"GET", "/img/embedded/{sha}", "C2", true},
	// Develop (C3)
	{"GET", "/api/assets/{id}/edit", "C3", true},
	{"PUT", "/api/assets/{id}/edit", "C3", true},
	{"GET", "/api/assets/{id}/edit/history", "C3", true},
	{"POST", "/api/develop/open", "C3", true},
	{"POST", "/api/develop/prefetch", "C3", true},
	{"POST", "/api/develop/close", "C3", true},
	{"POST", "/api/develop/render", "C3", true},
	{"POST", "/api/develop/histogram", "C3", true},
	{"POST", "/api/develop/wb-pick", "C3", true},
	{"POST", "/api/edits/paste", "C3", true},
	{"GET", "/api/presets", "C3", true},
	{"POST", "/api/presets", "C3", true},
	{"DELETE", "/api/presets/{id}", "C3", true},
	{"GET", "/api/export/presets", "C3", true},
	{"POST", "/api/export/presets", "C3", true},
	{"DELETE", "/api/export/presets/{id}", "C3", true},
	{"GET", "/api/export/gpu", "C3", true},
	{"POST", "/api/export", "C3", true},
	// Import (C4)
	{"GET", "/api/fs/list", "C4", false},
	{"GET", "/api/import/sources", "C4", false},
	{"POST", "/api/import/scan", "C4", true},
	{"GET", "/api/import/scan/{scan_id}", "C4", true},
	{"GET", "/api/import/scan/{scan_id}/items", "C4", true},
	{"GET", "/img/scan/{scan_id}/{index}", "C4", true},
	{"POST", "/api/import", "C4", true},
	{"POST", "/api/import/in-place", "C4", true},
	// Storage (C4)
	{"GET", "/api/storage/roots", "C4", false},
	{"PUT", "/api/storage/roots", "C4", false},
	{"POST", "/api/storage/roots/probe", "C4", true},
	{"GET", "/api/storage/plan", "C4", true},
	{"GET", "/api/storage/plan/items", "C4", true},
	{"POST", "/api/storage/apply", "C4", true},
	{"GET", "/api/storage/ops", "C4", true},
	{"POST", "/api/storage/ops/retry", "C4", true},
	{"GET", "/api/storage/cache", "C4", false},
	{"POST", "/api/storage/cache/evict", "C4", true},
	{"POST", "/api/storage/previews/warm", "C4", true},
	{"POST", "/api/storage/previews/build", "C4", true},
	{"GET", "/api/storage/temp", "C4", false},
	{"PUT", "/api/storage/temp", "C4", false},
	{"POST", "/api/storage/verify", "C4", true},
	{"POST", "/api/storage/trash/empty", "C4", true},
	{"POST", "/api/storage/rebuild", "C4", false},
	{"POST", "/api/storage/rebuild/install", "C4", false},
	// Backup and settings (C4)
	{"GET", "/api/backup", "C4", true},
	{"POST", "/api/backup/run", "C4", true},
	{"POST", "/api/backup/restore", "C4", false},
	{"GET", "/api/backup/snapshots", "C4", false},
	{"GET", "/api/settings", "C4", false},
	{"PUT", "/api/settings", "C4", false},
}

// Handle installs the real handler of a contract endpoint, replacing its 501 placeholder. It is
// how C2, C3 and C4 plug in, package by package, without editing this file:
//
//	func Register(s *server.Server, cat *catalog.Catalog) {
//		s.Handle("GET", "/api/folders", h.listFolders)
//		…
//	}
//
// called from cmd/okphotosd before Serve. The pattern must be written exactly as in
// docs/API.md section 12 ("/api/assets/{id}/edit"). Before the handler runs, the server has
// applied the guards, the body size limit and, for endpoints that need a catalog, the
// no_library check. Handle panics on a pattern that is not in the contract, on a second
// registration of the same endpoint and after Serve has started: these are programming errors.
func (s *Server) Handle(method, pattern string, h HandlerFunc) {
	if s.serving.Load() {
		panic(fmt.Sprintf("server: Handle(%s %s) after Serve", method, pattern))
	}
	if h == nil {
		panic(fmt.Sprintf("server: Handle(%s %s) with a nil handler", method, pattern))
	}
	r := s.router.lookup(method, pattern)
	if r == nil {
		panic(fmt.Sprintf("server: %s %s is not in the endpoint index of docs/API.md section 12", method, pattern))
	}
	if r.implemented {
		panic(fmt.Sprintf("server: %s %s is registered twice", method, pattern))
	}
	r.handle = h
	r.implemented = true
}

// Implemented reports whether an endpoint has a real handler (not the 501 placeholder).
func (s *Server) Implemented(method, pattern string) bool {
	r := s.router.lookup(method, pattern)
	return r != nil && r.implemented
}

func notImplemented(owner string) HandlerFunc {
	return func(w http.ResponseWriter, _ *http.Request, _ Params) {
		WriteError(w, NewError(http.StatusNotImplemented, "not_implemented",
			"this endpoint is part of the contract (docs/API.md) but work package "+owner+" has not landed yet").
			With("owner", owner))
	}
}

func (s *Server) registerRoutes() {
	for _, p := range planned {
		r := s.router.add(p.method, p.pattern, p.owner, notImplemented(p.owner))
		r.needsLibrary = p.needsLibrary
	}
	s.Handle("GET", "/api/status", s.handleStatus)
	s.Handle("GET", "/api/dev/chart", s.handleChart)
	s.Handle("GET", "/api/events", s.handleEvents)
	s.Handle("GET", "/api/jobs", s.handleJobs)
	s.Handle("GET", "/api/jobs/{id}", s.handleJob)
	s.Handle("POST", "/api/jobs/{id}/cancel", s.handleJobCancel)
}
