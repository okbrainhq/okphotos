package develop

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"strconv"
	"strings"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// editJSON is the body of GET and PUT /api/assets/{id}/edit (API.md 6.1).
type editJSON struct {
	ID        int64           `json:"id"`
	EditRev   int64           `json:"edit_rev"`
	MetaRev   int64           `json:"meta_rev"`
	Params    json.RawMessage `json:"params"`
	UpdatedAt *string         `json:"updated_at"`
}

func toEditJSON(e catalog.Edit) editJSON {
	out := editJSON{ID: e.ID, EditRev: e.EditRev, MetaRev: e.MetaRev, Params: rawOrNull(e.Params)}
	if e.Params != nil && e.UpdatedAt != "" {
		at := e.UpdatedAt
		out.UpdatedAt = &at
	}
	return out
}

// assetID parses the {id} path segment.
func assetID(p server.Params) (int64, *server.HTTPError) {
	id, err := strconv.ParseInt(p["id"], 10, 64)
	if err != nil || id < 1 {
		return 0, server.BadRequest("id", "id must be a positive integer")
	}
	return id, nil
}

// GET /api/assets/{id}/edit
func (m *Module) handleGetEdit(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, herr := assetID(p)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var e catalog.Edit
	err := m.useCatalog(func(cat *catalog.Catalog) error {
		var err error
		e, err = cat.GetEdit(r.Context(), id)
		return err
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	server.WriteJSON(w, http.StatusOK, toEditJSON(e))
}

// PUT /api/assets/{id}/edit {"params": {…}|null, "base_rev"?, "label"?}
func (m *Module) handlePutEdit(w http.ResponseWriter, r *http.Request, p server.Params) {
	id, herr := assetID(p)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var req struct {
		Params  json.RawMessage `json:"params"`
		BaseRev *int64          `json:"base_rev"`
		Label   *string         `json:"label"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Params == nil {
		server.WriteError(w, server.BadRequest("params", "params is required (an object, or null to reset)"))
		return
	}
	var canonical []byte
	if !isNull(req.Params) {
		pp, herr := paramsBody(req.Params)
		if herr != nil {
			server.WriteError(w, herr)
			return
		}
		var err error
		if canonical, err = pp.JSON(false); err != nil {
			server.WriteError(w, errInternal())
			return
		}
	}
	label := ""
	if req.Label != nil {
		label = *req.Label
		if label == "" {
			server.WriteError(w, server.BadRequest("label", "label must not be empty"))
			return
		}
	}
	ctx := r.Context()
	var a catalog.Asset
	var e catalog.Edit
	var changed bool
	errUnsupported := errors.New("unsupported")
	err := m.useCatalog(func(cat *catalog.Catalog) error {
		var err error
		if a, err = cat.Asset(ctx, id); err != nil {
			return err
		}
		if a.DevelopReason != "" {
			return errUnsupported
		}
		e, changed, err = cat.PutEdit(ctx, id, catalog.EditWrite{Params: canonical, BaseRev: req.BaseRev, Label: label})
		if err == nil && changed {
			m.editsSaved([]int64{id})
		}
		return err
	})
	if err == errUnsupported {
		server.WriteError(w, errUnsupportedFile(a.DevelopReason))
		return
	}
	var conflict *catalog.EditConflictError
	if errors.As(err, &conflict) {
		server.WriteError(w, server.NewError(http.StatusConflict, "edit_conflict",
			"the edit changed since base_rev; reload it").
			With("edit_rev", conflict.Current.EditRev).With("params", rawOrNull(conflict.Current.Params)))
		return
	}
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	if changed {
		m.pub.Publish(events.Assets(events.ReasonEdit, []int64{id}, []int64{a.FolderID}))
		m.editsChanged()
	}
	server.WriteJSON(w, http.StatusOK, toEditJSON(e))
}

// GET /api/assets/{id}/edit/history?limit=
func (m *Module) handleHistory(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r, "limit"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, herr := assetID(p)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	limit, herr := server.QueryInt(r, "limit", 100, 1, 500)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var items []catalog.EditHistoryItem
	err := m.useCatalog(func(cat *catalog.Catalog) error {
		var err error
		items, err = cat.EditHistory(r.Context(), id, limit)
		return err
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	type item struct {
		Rev    int64           `json:"rev"`
		At     string          `json:"at"`
		Label  string          `json:"label"`
		Params json.RawMessage `json:"params"`
	}
	out := make([]item, 0, len(items))
	for _, it := range items {
		out = append(out, item{Rev: it.Rev, At: it.At, Label: it.Label, Params: rawOrNull(it.Params)})
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"items": out})
}

// ---- paste and sync -----------------------------------------------------------------------

// MaxPasteTargets is the largest `to` list of POST /api/edits/paste (API.md 6.5).
const MaxPasteTargets = 10000

type pasteUpdated struct {
	ID      int64 `json:"id"`
	EditRev int64 `json:"edit_rev"`
	MetaRev int64 `json:"meta_rev"`
}

type pasteSkipped struct {
	ID     int64  `json:"id"`
	Reason string `json:"reason"`
}

// POST /api/edits/paste {"from"|"params", "to", "groups"}: one transaction for every target.
func (m *Module) handlePaste(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		From   *int64          `json:"from"`
		Params json.RawMessage `json:"params"`
		To     []int64         `json:"to"`
		Groups []string        `json:"groups"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	hasParams := req.Params != nil && !isNull(req.Params)
	if (req.From == nil) == !hasParams {
		server.WriteError(w, server.BadRequest("from", "give exactly one of from and params"))
		return
	}
	if len(req.To) < 1 || len(req.To) > MaxPasteTargets {
		server.WriteError(w, server.BadRequest("to", "to must list 1 to 10000 asset ids"))
		return
	}
	groups, herr := parseGroups(req.Groups)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	fields := fieldsOf(groups)
	ctx := r.Context()
	var source []byte // full params document
	if hasParams {
		pp, herr := paramsBody(req.Params)
		if herr != nil {
			server.WriteError(w, herr)
			return
		}
		source, _ = pp.JSON(true)
	} else {
		var e catalog.Edit
		var from catalog.Asset
		err := m.useCatalog(func(cat *catalog.Catalog) error {
			var err error
			if e, err = cat.GetEdit(ctx, *req.From); err == nil && e.Params == nil {
				from, err = cat.Asset(ctx, *req.From)
			}
			return err
		})
		if err != nil {
			server.WriteError(w, catalogError(err))
			return
		}
		doc := []byte(e.Params)
		if doc == nil {
			if doc, err = m.imageDefaults(ctx, &from); err != nil {
				server.WriteError(w, errInternal())
				return
			}
		}
		if source, err = imaging.CanonicalParams(doc, true); err != nil {
			server.WriteError(w, paramsError(err))
			return
		}
	}
	var res pasteResult
	err := m.useCatalog(func(cat *catalog.Catalog) error {
		var err error
		res, err = m.paste(ctx, cat, req.To, source, fields)
		return err
	})
	if err != nil {
		var ce *imaging.Error
		if errors.As(err, &ce) {
			server.WriteError(w, paramsError(err))
			return
		}
		server.WriteError(w, catalogError(err))
		return
	}
	server.WriteJSON(w, http.StatusOK, res)
}

type pasteResult struct {
	Updated []pasteUpdated `json:"updated"`
	Skipped []pasteSkipped `json:"skipped"`
}

// paste writes the merged edit of every target in one transaction: all or nothing.
func (m *Module) paste(ctx context.Context, cat *catalog.Catalog, to []int64, source []byte, fields map[string]bool) (pasteResult, error) {
	var err error
	if source, err = stripLayers(source); err != nil {
		return pasteResult{}, err
	}
	res := pasteResult{Updated: []pasteUpdated{}, Skipped: []pasteSkipped{}}
	type target struct {
		edit   []byte
		reason string
		folder int64
	}
	var ids []int64
	seen := map[int64]bool{}
	for _, id := range to {
		if !seen[id] {
			seen[id] = true
			ids = append(ids, id)
		}
	}
	// The image defaults of the targets without a stored edit, resolved before the
	// transaction: the lookup may open originals (WP-A7: the camera's crop is an image
	// default), which has no place under the catalog's write lock. A target whose edit is
	// removed between here and the transaction starts from the generic defaults.
	defaults := map[int64][]byte{}
	for i := 0; i < len(ids); i += 500 {
		assets, err := cat.AssetsByIDs(ctx, ids[i:min(i+500, len(ids))])
		if err != nil {
			return pasteResult{}, err
		}
		for k := range assets {
			a := &assets[k]
			if a.Edited || a.DevelopReason != "" {
				continue
			}
			doc, err := m.imageDefaults(ctx, a)
			if err != nil {
				return pasteResult{}, err
			}
			defaults[a.ID] = doc
		}
	}
	folders := map[int64]bool{}
	var updatedIDs []int64
	err = cat.Update(ctx, func(tx *catalog.Tx) error {
		res.Updated, res.Skipped, updatedIDs = res.Updated[:0], res.Skipped[:0], updatedIDs[:0]
		targets := make(map[int64]*target, len(ids))
		for i := 0; i < len(ids); i += 500 {
			chunk := ids[i:min(i+500, len(ids))]
			args := make([]any, len(chunk))
			for j, id := range chunk {
				args[j] = id
			}
			rows := tx.Conn().Query("SELECT id, edit_json, ifnull(develop_reason, ''), folder_id FROM assets WHERE id IN (?"+
				strings.Repeat(",?", len(chunk)-1)+")", args...)
			for rows.Next() {
				t := &target{reason: rows.Text(2), folder: rows.Int64(3)}
				if !rows.IsNull(1) {
					t.edit = []byte(rows.Text(1))
				}
				targets[rows.Int64(0)] = t
			}
			if err := rows.Err(); err != nil {
				return err
			}
		}
		var missing []int64
		for _, id := range ids {
			if targets[id] == nil {
				missing = append(missing, id)
			}
		}
		if missing != nil {
			return &catalog.NotFoundError{What: "asset", IDs: missing}
		}
		for _, id := range ids {
			t := targets[id]
			if t.reason != "" {
				res.Skipped = append(res.Skipped, pasteSkipped{id, "unsupported_file"})
				continue
			}
			doc := t.edit
			if doc == nil {
				if doc = defaults[id]; doc == nil {
					doc = imaging.DefaultParams()
				}
			}
			full, err := imaging.CanonicalParams(doc, true)
			if err != nil {
				return err
			}
			merged, err := mergeGroups(full, source, fields)
			if err != nil {
				return err
			}
			e, changed, err := tx.PutEdit(id, catalog.EditWrite{Params: merged, Label: "Paste"})
			if err != nil {
				return err
			}
			if !changed {
				res.Skipped = append(res.Skipped, pasteSkipped{id, "unchanged"})
				continue
			}
			res.Updated = append(res.Updated, pasteUpdated{id, e.EditRev, e.MetaRev})
			updatedIDs = append(updatedIDs, id)
			folders[t.folder] = true
		}
		return nil
	})
	if err != nil {
		return pasteResult{}, err
	}
	if len(updatedIDs) > 0 {
		f := make([]int64, 0, len(folders))
		for id := range folders {
			f = append(f, id)
		}
		m.pub.Publish(events.Assets(events.ReasonEdit, updatedIDs, f))
		m.editsChanged()
		m.editsSaved(updatedIDs)
	}
	return res, nil
}

func (m *Module) editsSaved(ids []int64) {
	if m.opts.OnEditsSaved != nil && len(ids) > 0 {
		m.opts.OnEditsSaved(ids)
	}
}

// isUnique reports a UNIQUE constraint failure.
func isUnique(err error) bool { return sqlite.IsConstraint(err, sqlite.CodeConstraintUnique) }
