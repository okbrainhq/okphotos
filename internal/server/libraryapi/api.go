// Package libraryapi is the Library part of the HTTP API (WP-C2): docs/API.md sections 3, 4 and
// 5 — folders, asset lists with keyset paging, the id list and batch, asset detail, facets,
// marks, trash and move, saved filters, keywords, collections and the image renditions — plus
// the catalog's lifecycle in the daemon (Library: open at start, create, swap for a restore,
// close at shutdown) and the library part of GET /api/status.
//
// Wiring (cmd/okphotosd/modules.go):
//
//	lib, _ := libraryapi.OpenLibrary(srv.StateDir(), nil) // STATE/catalog/okphotos.db if present
//	api := libraryapi.Register(srv, lib, libraryapi.Options{Cache: c})
//
// Register installs the handlers with srv.Handle, installs lib with srv.SetLibrary and closes
// it from srv.OnShutdown. The returned *API carries the hooks other packages plug into:
//
//   - SetRenditions: the generator of missing thumbnails, previews and embedded JPEGs (B5, C3).
//     Without it a missing rendition is answered as docs/API.md 5 says for "cannot be produced
//     now": a stale one if the cache has one, else 404 no_preview (no preview for the kind) or
//     503 unavailable.
//   - SetPlanSource: the planner (B4/C4) that computes the `plan` event after a write. Without
//     it a provisional summary is computed from the catalog with the rows of STORAGE.md 7.3.
//   - PlanChanged: other packages' writes (C3 edits, C4 apply) can ask for a `plan` event.
//   - Library.Create / Library.Replace / Library.SetStatusHook: C4 creates the library on the
//     first PUT /api/storage/roots, B6/C4 swap the catalog during a restore, C4 fills in the
//     root states.
//
// Every marks write goes through catalog.SetMarks / SetMarksItems (PLAN 6.13 rule R5).
package libraryapi

import (
	"context"
	"errors"
	"log"
	"net/http"
	"strconv"
	"sync"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// Options are the dependencies of Register besides the server and the library.
type Options struct {
	// Cache is the SSD cache the image endpoints serve from. Nil: every rendition is a miss.
	Cache *cache.Cache
	// Renditions generates missing renditions (may be set later with SetRenditions).
	Renditions Renditions
	// PlanDebounce is how long after a write the plan is recomputed (several writes in that time
	// give one computation). Zero: 200 ms.
	PlanDebounce time.Duration
}

// API is the registered library API.
type API struct {
	srv   *server.Server
	lib   *Library
	cache *cache.Cache
	pub   events.Publisher
	log   *log.Logger

	mu         sync.Mutex
	renditions Renditions
	planSource PlanSource
	duplicator Duplicator

	planKick chan struct{}
	stop     chan struct{}
	stopped  chan struct{}
	debounce time.Duration
}

// Register installs every library endpoint of docs/API.md section 12 (owner C2) on srv,
// installs lib as the server's library (status and the no_library gate) and closes it at
// shutdown.
func Register(srv *server.Server, lib *Library, opt Options) *API {
	a := &API{
		srv: srv, lib: lib, cache: opt.Cache, pub: srv.Events(), log: srv.Logger(),
		renditions: opt.Renditions,
		planKick:   make(chan struct{}, 1),
		stop:       make(chan struct{}),
		stopped:    make(chan struct{}),
		debounce:   opt.PlanDebounce,
	}
	if a.debounce <= 0 {
		a.debounce = 200 * time.Millisecond
	}
	for _, r := range a.routes() {
		srv.Handle(r.method, r.pattern, r.h)
	}
	srv.SetLibrary(lib)
	go a.planLoop()
	srv.OnShutdown(func() {
		close(a.stop)
		<-a.stopped
		if err := lib.Close(); err != nil {
			a.log.Printf("catalog close: %v", err)
		}
	})
	return a
}

type routeDef struct {
	method, pattern string
	h               server.HandlerFunc
}

// routes is this package's part of the endpoint index of docs/API.md section 12.
func (a *API) routes() []routeDef {
	return []routeDef{
		{"GET", "/api/folders", a.getFolders},
		{"POST", "/api/folders", a.postFolders},
		{"GET", "/api/assets", a.getAssets},
		{"GET", "/api/assets/{id}", a.getAsset},
		{"GET", "/api/assets/ids", a.getAssetIDs},
		{"POST", "/api/assets/batch", a.postAssetsBatch},
		{"GET", "/api/assets/facets", a.getFacets},
		{"POST", "/api/assets/marks", a.postMarks},
		{"POST", "/api/assets/trash", a.postTrash},
		{"POST", "/api/assets/move", a.postMove},
		{"POST", "/api/assets/virtual-copy", a.postVirtualCopy},
		{"POST", "/api/assets/duplicate", a.postDuplicate},
		{"GET", "/api/filters", a.getFilters},
		{"POST", "/api/filters", a.postFilters},
		{"DELETE", "/api/filters/{id}", a.deleteFilter},
		{"GET", "/api/keywords", a.getKeywords},
		{"POST", "/api/assets/keywords", a.postAssetKeywords},
		{"GET", "/api/collections", a.getCollections},
		{"POST", "/api/collections", a.postCollections},
		{"POST", "/api/collections/{id}/assets", a.postCollectionAssets},
		{"DELETE", "/api/collections/{id}", a.deleteCollection},
		{"GET", "/img/thumb/{sha}/{rev}", a.getRendition(cache.Thumbs)},
		{"GET", "/img/preview/{sha}/{rev}", a.getRendition(cache.Previews)},
		{"GET", "/img/embedded/{sha}", a.getEmbedded},
	}
}

// Library returns the library the API serves.
func (a *API) Library() *Library { return a.lib }

// SetRenditions installs the generator of missing renditions (nil removes it).
func (a *API) SetRenditions(r Renditions) {
	a.mu.Lock()
	a.renditions = r
	a.mu.Unlock()
}

func (a *API) getRenditions() Renditions {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.renditions
}

// Duplicator copies one or more assets' underlying files to create standalone physical duplicates.
type Duplicator interface {
	DuplicateAssets(ctx context.Context, ids []int64) ([]catalog.Asset, error)
}

// SetDuplicator installs the physical-file duplicator (nil removes it).
func (a *API) SetDuplicator(d Duplicator) {
	a.mu.Lock()
	a.duplicator = d
	a.mu.Unlock()
}

func (a *API) getDuplicator() Duplicator {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.duplicator
}

// ---- errors ------------------------------------------------------------------------------

// apiError maps catalog errors to the error codes of docs/API.md section 11.
func (a *API) apiError(r *http.Request, err error) error {
	var he *server.HTTPError
	var fe *catalog.FilterError
	var pe *catalog.ParamError
	var nf *catalog.NotFoundError
	var ce *catalog.ConflictError
	switch {
	case err == nil:
		return nil
	case errors.As(err, &he):
		return he
	case errors.Is(err, server.ErrNoLibrary):
		return server.NewError(http.StatusConflict, "no_library", "there is no library yet: set the storage roots or restore a backup")
	case errors.As(err, &fe):
		return server.NewError(http.StatusBadRequest, "bad_filter", fe.Param+" "+fe.Message).With("param", fe.Param)
	case errors.As(err, &pe):
		return server.BadRequest(pe.Param, pe.Param+" "+pe.Message)
	case errors.As(err, &nf):
		what := nf.What
		e := server.NewError(http.StatusNotFound, what+"_not_found", "unknown "+what+" "+idsText(nf.IDs))
		if what == "asset" && len(nf.IDs) > 0 {
			e.With("ids", nf.IDs)
		}
		return e
	case errors.As(err, &ce):
		e := server.NewError(http.StatusConflict, ce.Code, ce.Message)
		if len(ce.IDs) > 0 {
			e.With("ids", ce.IDs)
		}
		return e
	case errors.Is(err, context.Canceled) && r.Context().Err() != nil:
		// The client went away; nobody reads this answer.
		return server.NewError(http.StatusServiceUnavailable, "unavailable", "request cancelled")
	case sqlite.IsBusy(err):
		a.log.Printf("%s %s: %v", r.Method, r.URL.Path, err)
		return server.NewError(http.StatusServiceUnavailable, "unavailable", "the catalog is busy; try again")
	}
	a.log.Printf("%s %s: %v", r.Method, r.URL.Path, err)
	return server.NewError(http.StatusInternalServerError, "internal_error", "internal error; see the daemon log")
}

func idsText(ids []int64) string {
	s := ""
	for i, id := range ids {
		if i == 8 {
			s += ", …"
			break
		}
		if i > 0 {
			s += ", "
		}
		s += strconv.FormatInt(id, 10)
	}
	return s
}

// use runs fn with the catalog and writes the mapped error, if any. It reports success.
func (a *API) use(w http.ResponseWriter, r *http.Request, fn func(c *catalog.Catalog) error) bool {
	if err := a.lib.Use(fn); err != nil {
		server.WriteError(w, a.apiError(r, err))
		return false
	}
	return true
}

// maxJSONID is the largest id the API accepts (docs/API.md 1.6: below 2^53).
const maxJSONID = 1<<53 - 1

// pathID reads a {id} path segment: a positive decimal integer below 2^53.
func pathID(p server.Params, name string) (int64, *server.HTTPError) {
	s := p[name]
	v, err := strconv.ParseInt(s, 10, 64)
	if err != nil || v <= 0 || v > maxJSONID || strconv.FormatInt(v, 10) != s {
		return 0, server.BadRequest(name, name+" must be a positive integer id")
	}
	return v, nil
}

// checkIDList validates an id array of a request body: min to max entries, each a positive id.
func checkIDList(param string, ids []int64, min, max int) *server.HTTPError {
	if len(ids) < min || len(ids) > max {
		return server.BadRequest(param, param+" must list "+strconv.Itoa(min)+" to "+strconv.Itoa(max)+" ids")
	}
	for _, id := range ids {
		if id <= 0 || id > maxJSONID {
			return server.BadRequest(param, param+" must contain positive integer ids")
		}
	}
	return nil
}

// ---- events ------------------------------------------------------------------------------

// folderIDsOf returns the distinct folders of the assets, ascending.
func folderIDsOf(ctx context.Context, c *catalog.Catalog, ids []int64) ([]int64, error) {
	seen := map[int64]bool{}
	var out []int64
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		for start := 0; start < len(ids); start += 500 {
			part := ids[start:min(start+500, len(ids))]
			args := make([]any, len(part))
			q := "SELECT DISTINCT folder_id FROM assets WHERE id IN ("
			for i, id := range part {
				args[i] = id
				if i > 0 {
					q += ","
				}
				q += "?"
			}
			rows := conn.Query(q+")", args...)
			for rows.Next() {
				if f := rows.Int64(0); !seen[f] {
					seen[f] = true
					out = append(out, f)
				}
			}
			if err := rows.Err(); err != nil {
				return err
			}
		}
		return nil
	})
	sortInt64(out)
	return out, err
}

func sortInt64(s []int64) {
	for i := 1; i < len(s); i++ {
		for j := i; j > 0 && s[j] < s[j-1]; j-- {
			s[j], s[j-1] = s[j-1], s[j]
		}
	}
}

// publishAssets sends the `assets` event for the changed assets: ids (null beyond 500) and their
// folders (plus extra folders, for example the target of a move).
func (a *API) publishAssets(ctx context.Context, c *catalog.Catalog, reason string, ids []int64, extraFolders ...int64) {
	folders, err := folderIDsOf(ctx, c, ids)
	if err != nil {
		a.log.Printf("assets event: %v", err)
		folders = nil // "refetch everything"
		ids = nil
	}
	for _, f := range extraFolders {
		found := false
		for _, g := range folders {
			found = found || g == f
		}
		if !found && err == nil {
			folders = append(folders, f)
		}
	}
	sortInt64(folders)
	a.pub.Publish(events.Assets(reason, ids, folders))
}
