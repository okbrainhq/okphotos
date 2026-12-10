package libraryapi

import (
	"net/http"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
)

// ---- saved filters (4.7) -------------------------------------------------------------------

// GET /api/filters.
func (a *API) getFilters(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var list []catalog.SavedFilter
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		list, err = c.SavedFilters(r.Context())
		return err
	}) {
		return
	}
	out := make([]FilterJSON, len(list))
	for i, s := range list {
		out[i] = filterJSON(s)
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"filters": out})
}

// POST /api/filters: create, or replace with "id".
func (a *API) postFilters(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		ID    *int64  `json:"id"`
		Name  *string `json:"name"`
		Query *string `json:"query"`
	}
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if b.Name == nil {
		server.WriteError(w, server.BadRequest("name", "name is required"))
		return
	}
	if b.Query == nil {
		server.WriteError(w, server.BadRequest("query", "query is required (a filter query string, docs/API.md 3.5)"))
		return
	}
	var id int64
	if b.ID != nil {
		if *b.ID <= 0 || *b.ID > maxJSONID {
			server.WriteError(w, server.BadRequest("id", "id must be a saved filter id"))
			return
		}
		id = *b.ID
	}
	var s catalog.SavedFilter
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		s, err = c.SaveFilter(r.Context(), id, *b.Name, *b.Query)
		return err
	}) {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"filter": filterJSON(s)})
}

// DELETE /api/filters/{id}.
func (a *API) deleteFilter(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, herr := pathID(p, "id")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeEmptyBody(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if !a.use(w, r, func(c *catalog.Catalog) error { return c.DeleteSavedFilter(r.Context(), id) }) {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"deleted": id})
}

// ---- keywords (4.8) ------------------------------------------------------------------------

// GET /api/keywords.
func (a *API) getKeywords(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var list []catalog.Keyword
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		list, err = c.Keywords(r.Context())
		return err
	}) {
		return
	}
	out := make([]KeywordJSON, len(list))
	for i, k := range list {
		out[i] = KeywordJSON{k.ID, k.Name, k.Count}
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"keywords": out})
}

// POST /api/assets/keywords: add keywords by name, remove by id, on every asset.
func (a *API) postAssetKeywords(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		IDs    *[]int64 `json:"ids"`
		Add    []string `json:"add"`
		Remove []int64  `json:"remove"`
	}
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if b.IDs == nil {
		server.WriteError(w, server.BadRequest("ids", "ids is required"))
		return
	}
	if herr := checkIDList("ids", *b.IDs, 1, maxWriteIDs); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if len(b.Add) == 0 && len(b.Remove) == 0 {
		server.WriteError(w, server.BadRequest("add", "add or remove must list at least one keyword"))
		return
	}
	for _, id := range b.Remove {
		if id <= 0 || id > maxJSONID {
			server.WriteError(w, server.BadRequest("remove", "remove must contain keyword ids"))
			return
		}
	}
	var kws []catalog.Keyword
	var revs []catalog.AssetRev
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		if kws, revs, err = c.UpdateAssetKeywords(r.Context(), *b.IDs, b.Add, b.Remove); err != nil {
			return err
		}
		a.publishAssets(r.Context(), c, events.ReasonKeywords, *b.IDs)
		return nil
	}) {
		return
	}
	a.PlanChanged() // meta_rev bumped: sidecars are out of date
	type rev struct {
		ID      int64 `json:"id"`
		MetaRev int64 `json:"meta_rev"`
	}
	outK := make([]KeywordJSON, len(kws))
	for i, k := range kws {
		outK[i] = KeywordJSON{k.ID, k.Name, k.Count}
	}
	outA := make([]rev, len(revs))
	for i, v := range revs {
		outA[i] = rev{v.ID, v.MetaRev}
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"keywords": outK, "assets": outA})
}

// ---- collections (4.8) ---------------------------------------------------------------------

// GET /api/collections.
func (a *API) getCollections(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var list []catalog.Collection
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		list, err = c.Collections(r.Context())
		return err
	}) {
		return
	}
	out := make([]CollectionJSON, len(list))
	for i, c := range list {
		out[i] = collectionJSON(c)
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"collections": out})
}

// POST /api/collections: create, or rename with "id".
func (a *API) postCollections(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		ID   *int64  `json:"id"`
		Name *string `json:"name"`
	}
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if b.Name == nil {
		server.WriteError(w, server.BadRequest("name", "name is required"))
		return
	}
	var id int64
	if b.ID != nil {
		if *b.ID <= 0 || *b.ID > maxJSONID {
			server.WriteError(w, server.BadRequest("id", "id must be a collection id"))
			return
		}
		id = *b.ID
	}
	var col catalog.Collection
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		col, err = c.SaveCollection(r.Context(), id, *b.Name)
		return err
	}) {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"collection": collectionJSON(col)})
}

// POST /api/collections/{id}/assets: add and remove members.
func (a *API) postCollectionAssets(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, herr := pathID(p, "id")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		Add    []int64 `json:"add"`
		Remove []int64 `json:"remove"`
	}
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if len(b.Add)+len(b.Remove) == 0 || len(b.Add)+len(b.Remove) > maxWriteIDs {
		server.WriteError(w, server.BadRequest("add", "add and remove must list 1 to 50000 asset ids in total"))
		return
	}
	if herr := checkIDList("add", b.Add, 0, maxWriteIDs); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := checkIDList("remove", b.Remove, 0, maxWriteIDs); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var col catalog.Collection
	var added, removed int64
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		if col, added, removed, err = c.UpdateCollectionAssets(r.Context(), id, b.Add, b.Remove); err != nil {
			return err
		}
		if added+removed > 0 {
			a.publishAssets(r.Context(), c, events.ReasonCollections, append(append([]int64(nil), b.Add...), b.Remove...))
		}
		return nil
	}) {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"collection": collectionJSON(col), "added": added, "removed": removed})
}

// DELETE /api/collections/{id}: the assets are untouched.
func (a *API) deleteCollection(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, herr := pathID(p, "id")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeEmptyBody(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if !a.use(w, r, func(c *catalog.Catalog) error { return c.DeleteCollection(r.Context(), id) }) {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"deleted": id})
}
