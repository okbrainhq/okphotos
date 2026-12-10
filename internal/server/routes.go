package server

import "net/http"

// planned is the endpoint index of docs/API.md section 12 minus the endpoints WP-00 implements.
// Each answers 501 not_implemented, naming its owner, until that work package registers a real
// handler for the same method and pattern (router.add replaces the entry). Keep this list in
// step with docs/API.md; TestPlannedRoutesMatchContract compares the two.
var planned = []struct{ method, pattern, owner string }{
	// System (C1)
	{"GET", "/api/events", "C1"},
	{"GET", "/api/jobs", "C1"},
	{"GET", "/api/jobs/{id}", "C1"},
	{"POST", "/api/jobs/{id}/cancel", "C1"},
	// Library (C2)
	{"GET", "/api/folders", "C2"},
	{"POST", "/api/folders", "C2"},
	{"GET", "/api/assets", "C2"},
	{"GET", "/api/assets/{id}", "C2"},
	{"GET", "/api/assets/ids", "C2"},
	{"POST", "/api/assets/batch", "C2"},
	{"GET", "/api/assets/facets", "C2"},
	{"POST", "/api/assets/marks", "C2"},
	{"POST", "/api/assets/trash", "C2"},
	{"POST", "/api/assets/move", "C2"},
	{"GET", "/api/filters", "C2"},
	{"POST", "/api/filters", "C2"},
	{"DELETE", "/api/filters/{id}", "C2"},
	{"GET", "/api/keywords", "C2"},
	{"POST", "/api/assets/keywords", "C2"},
	{"GET", "/api/collections", "C2"},
	{"POST", "/api/collections", "C2"},
	{"POST", "/api/collections/{id}/assets", "C2"},
	{"DELETE", "/api/collections/{id}", "C2"},
	// Images (C2)
	{"GET", "/img/thumb/{sha}/{rev}", "C2"},
	{"GET", "/img/preview/{sha}/{rev}", "C2"},
	{"GET", "/img/embedded/{sha}", "C2"},
	// Develop (C3)
	{"GET", "/api/assets/{id}/edit", "C3"},
	{"PUT", "/api/assets/{id}/edit", "C3"},
	{"GET", "/api/assets/{id}/edit/history", "C3"},
	{"POST", "/api/develop/open", "C3"},
	{"POST", "/api/develop/close", "C3"},
	{"POST", "/api/develop/render", "C3"},
	{"POST", "/api/develop/histogram", "C3"},
	{"POST", "/api/develop/wb-pick", "C3"},
	{"POST", "/api/edits/paste", "C3"},
	{"GET", "/api/presets", "C3"},
	{"POST", "/api/presets", "C3"},
	{"DELETE", "/api/presets/{id}", "C3"},
	{"POST", "/api/export", "C3"},
	// Import (C4)
	{"GET", "/api/fs/list", "C4"},
	{"GET", "/api/import/sources", "C4"},
	{"POST", "/api/import/scan", "C4"},
	{"GET", "/api/import/scan/{scan_id}", "C4"},
	{"GET", "/api/import/scan/{scan_id}/items", "C4"},
	{"GET", "/img/scan/{scan_id}/{index}", "C4"},
	{"POST", "/api/import", "C4"},
	{"POST", "/api/import/in-place", "C4"},
	// Storage (C4)
	{"GET", "/api/storage/roots", "C4"},
	{"PUT", "/api/storage/roots", "C4"},
	{"POST", "/api/storage/roots/probe", "C4"},
	{"GET", "/api/storage/plan", "C4"},
	{"GET", "/api/storage/plan/items", "C4"},
	{"POST", "/api/storage/apply", "C4"},
	{"GET", "/api/storage/ops", "C4"},
	{"POST", "/api/storage/ops/retry", "C4"},
	{"GET", "/api/storage/cache", "C4"},
	{"POST", "/api/storage/cache/evict", "C4"},
	{"POST", "/api/storage/verify", "C4"},
	{"POST", "/api/storage/trash/empty", "C4"},
	// Backup and settings (C4)
	{"GET", "/api/backup", "C4"},
	{"POST", "/api/backup/run", "C4"},
	{"POST", "/api/backup/restore", "C4"},
	{"GET", "/api/backup/snapshots", "C4"},
	{"GET", "/api/settings", "C4"},
	{"PUT", "/api/settings", "C4"},
}

func (s *Server) registerRoutes() {
	for _, p := range planned {
		owner := p.owner
		s.router.add(p.method, p.pattern, owner, func(w http.ResponseWriter, _ *http.Request, _ map[string]string) {
			WriteError(w, NewError(http.StatusNotImplemented, "not_implemented",
				"this endpoint is part of the contract (docs/API.md) but work package "+owner+" has not landed yet").
				With("owner", owner))
		})
	}
	s.router.add("GET", "/api/status", "WP-00", s.handleStatus)
	s.router.add("GET", "/api/dev/chart", "WP-00", s.handleChart)
}
