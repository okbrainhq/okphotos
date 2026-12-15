package libraryapi

import (
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"slices"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
)

// maxWriteIDs bounds the id lists of the bulk writes (docs/API.md 4.5, 4.6, 4.8).
const maxWriteIDs = 50_000

// marksItem is one entry of the per-asset form.
type marksItem struct {
	ID     *int64  `json:"id"`
	Rating *int    `json:"rating"`
	Flag   *string `json:"flag"`
	Label  *string `json:"label"`
}

// decodeItem decodes one entry of items strictly. Errors name the member dotted, as docs/API.md
// 1.4 asks for nested fields: "items.rating", "items.rating_delta" (not allowed in items),
// "items.<unknown>".
func decodeItem(raw json.RawMessage) (marksItem, *server.HTTPError) {
	var it marksItem
	var members map[string]json.RawMessage
	if err := json.Unmarshal(raw, &members); err != nil || members == nil {
		return it, server.BadRequest("items", "each item must be an object {id, rating?, flag?, label?}")
	}
	for k := range members {
		switch k {
		case "id", "rating", "flag", "label":
		case "rating_delta":
			return it, server.BadRequest("items.rating_delta", "rating_delta is not allowed in items")
		default:
			return it, server.BadRequest("items."+k, fmt.Sprintf("unknown field %q in an item", k))
		}
	}
	if err := json.Unmarshal(raw, &it); err != nil {
		var te *json.UnmarshalTypeError
		if errors.As(err, &te) && te.Field != "" {
			return it, server.BadRequest("items."+te.Field, "items."+te.Field+" has the wrong type")
		}
		return it, server.BadRequest("items", "each item must be an object {id, rating?, flag?, label?}")
	}
	switch {
	case it.ID == nil || *it.ID <= 0 || *it.ID > maxJSONID:
		return it, server.BadRequest("items.id", "every item needs a positive integer id")
	case it.Rating != nil && (*it.Rating < 0 || *it.Rating > 5):
		return it, server.BadRequest("items.rating", "items.rating must be an integer 0 to 5")
	case it.Flag != nil && !slices.Contains(catalog.Flags, *it.Flag):
		return it, server.BadRequest("items.flag", "items.flag must be pick, none or reject")
	case it.Label != nil && !slices.Contains(catalog.Labels, *it.Label):
		return it, server.BadRequest("items.label", "items.label must be none, red, yellow, green, blue or purple")
	}
	return it, nil
}

type marksBody struct {
	IDs         *[]int64           `json:"ids"`
	Items       *[]json.RawMessage `json:"items"`
	Rating      *int               `json:"rating"`
	RatingDelta *int               `json:"rating_delta"`
	Flag        *string            `json:"flag"`
	Label       *string            `json:"label"`
	WithStack   *bool              `json:"with_stack"`
}

// MarksJSON are the three marks (the `prev` member).
type MarksJSON struct {
	Rating int    `json:"rating"`
	Flag   string `json:"flag"`
	Label  string `json:"label"`
}

// MarkResultJSON is one entry of the marks response (4.5).
type MarkResultJSON struct {
	ID       int64        `json:"id"`
	Rating   int          `json:"rating"`
	Flag     string       `json:"flag"`
	Label    string       `json:"label"`
	Damaged  *string      `json:"damaged"`
	MetaRev  int64        `json:"meta_rev"`
	Tier     string       `json:"tier"`
	WantTier string       `json:"want_tier"`
	Pending  *PendingJSON `json:"pending"`
	Prev     MarksJSON    `json:"prev"`
}

// POST /api/assets/marks (4.5). Both forms go through catalog.SetMarks / SetMarksItems, the one
// place that applies R1-R4 (R5), in one transaction.
func (a *API) postMarks(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b marksBody
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var ids []int64
	var items []catalog.MarksItem
	var change catalog.MarksChange
	switch {
	case b.IDs != nil && b.Items != nil:
		server.WriteError(w, server.BadRequest("items", "give exactly one of ids and items"))
		return
	case b.IDs == nil && b.Items == nil:
		server.WriteError(w, server.BadRequest("ids", "ids or items is required"))
		return
	case b.IDs != nil:
		if herr := checkIDList("ids", *b.IDs, 1, maxWriteIDs); herr != nil {
			server.WriteError(w, herr)
			return
		}
		ids = *b.IDs
		if b.Rating == nil && b.RatingDelta == nil && b.Flag == nil && b.Label == nil {
			server.WriteError(w, server.BadRequest("rating", "at least one of rating, rating_delta, flag, label is required"))
			return
		}
		change = catalog.MarksChange{Rating: b.Rating, Flag: b.Flag, Label: b.Label}
		if b.RatingDelta != nil {
			if *b.RatingDelta != 1 && *b.RatingDelta != -1 {
				server.WriteError(w, server.BadRequest("rating_delta", "rating_delta must be 1 or -1"))
				return
			}
			change.RatingDelta = *b.RatingDelta
		}
	default:
		for _, name := range []struct {
			set  bool
			name string
		}{{b.Rating != nil, "rating"}, {b.RatingDelta != nil, "rating_delta"}, {b.Flag != nil, "flag"}, {b.Label != nil, "label"}} {
			if name.set {
				server.WriteError(w, server.BadRequest(name.name, name.name+" belongs inside each item in the items form"))
				return
			}
		}
		if b.WithStack != nil {
			server.WriteError(w, server.BadRequest("with_stack", "with_stack is not accepted with items: each item names exactly the asset it changes"))
			return
		}
		if len(*b.Items) < 1 || len(*b.Items) > maxWriteIDs {
			server.WriteError(w, server.BadRequest("items", "items must list 1 to 50000 entries"))
			return
		}
		items = make([]catalog.MarksItem, len(*b.Items))
		for i, raw := range *b.Items {
			it, herr := decodeItem(raw)
			if herr != nil {
				server.WriteError(w, herr)
				return
			}
			items[i] = catalog.MarksItem{ID: *it.ID, Rating: it.Rating, Flag: it.Flag, Label: it.Label}
		}
	}
	withStack := b.WithStack == nil || *b.WithStack
	var res []catalog.MarkResult
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		if items != nil {
			res, err = c.SetMarksItems(r.Context(), items)
		} else {
			res, err = c.SetMarks(r.Context(), ids, change, withStack)
		}
		if err != nil {
			return err
		}
		changed := make([]int64, 0, len(res))
		for _, m := range res {
			if m.Changed {
				changed = append(changed, m.ID)
			}
		}
		if len(changed) > 0 {
			a.publishAssets(r.Context(), c, events.ReasonMarks, changed)
		}
		return nil
	}) {
		return
	}
	out := struct {
		Changed int              `json:"changed"`
		Assets  []MarkResultJSON `json:"assets"`
	}{Assets: make([]MarkResultJSON, len(res))}
	for i, m := range res {
		if m.Changed {
			out.Changed++
		}
		out.Assets[i] = MarkResultJSON{
			ID: m.ID, Rating: m.Rating, Flag: m.Flag, Label: m.Label, Damaged: damagedJSON(m.Damaged),
			MetaRev: m.MetaRev, Tier: tierName(m.Tier), WantTier: m.WantTier, Pending: pendingJSON(m.Pending),
			Prev: MarksJSON{m.Prev.Rating, m.Prev.Flag, m.Prev.Label},
		}
	}
	if out.Changed > 0 {
		a.PlanChanged()
	}
	server.WriteJSON(w, http.StatusOK, out)
}

// POST /api/assets/trash (4.6).
func (a *API) postTrash(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		IDs        *[]int64 `json:"ids"`
		Trashed    *bool    `json:"trashed"`
		WithStack  *bool    `json:"with_stack"`
		WithCopies *bool    `json:"with_copies"`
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
	if b.Trashed == nil {
		server.WriteError(w, server.BadRequest("trashed", "trashed (true or false) is required"))
		return
	}
	withStack := b.WithStack == nil || *b.WithStack
	withCopies := b.WithCopies != nil && *b.WithCopies
	var res []catalog.TrashResult
	if !a.use(w, r, func(c *catalog.Catalog) error {
		// Capture folder IDs before SetTrashedWithCopies so deleted virtual copies still report their folders.
		beforeFolders, _ := folderIDsOf(r.Context(), c, *b.IDs)
		var err error
		if res, err = c.SetTrashedWithCopies(r.Context(), *b.IDs, *b.Trashed, withStack, withCopies); err != nil {
			return err
		}
		ids := make([]int64, len(res))
		for i, t := range res {
			ids[i] = t.ID
		}
		a.publishAssets(r.Context(), c, events.ReasonTrash, ids, beforeFolders...)
		return nil
	}) {
		return
	}
	a.pub.Publish(events.Folders(events.FoldersCounts))
	a.PlanChanged()
	type item struct {
		ID        int64        `json:"id"`
		TrashedAt *string      `json:"trashed_at"`
		MetaRev   int64        `json:"meta_rev"`
		Pending   *PendingJSON `json:"pending"`
		Deleted   bool         `json:"deleted,omitempty"`
	}
	out := make([]item, len(res))
	for i, t := range res {
		out[i] = item{t.ID, strOrNull(t.TrashedAt), t.MetaRev, pendingJSON(t.Pending), t.Deleted}
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"assets": out})
}

// POST /api/assets/move (4.6).
func (a *API) postMove(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		IDs       *[]int64 `json:"ids"`
		FolderID  *int64   `json:"folder_id"`
		WithStack *bool    `json:"with_stack"`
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
	if b.FolderID == nil || *b.FolderID <= 0 || *b.FolderID > maxJSONID {
		server.WriteError(w, server.BadRequest("folder_id", "folder_id must be a folder id"))
		return
	}
	withStack := b.WithStack == nil || *b.WithStack
	var res []catalog.MoveResult
	if !a.use(w, r, func(c *catalog.Catalog) error {
		// The folders the assets leave, for the event.
		from, err := folderIDsOf(r.Context(), c, *b.IDs)
		if err != nil {
			return err
		}
		if res, err = c.MoveAssets(r.Context(), *b.IDs, *b.FolderID, withStack); err != nil {
			return err
		}
		ids := make([]int64, len(res))
		for i, m := range res {
			ids[i] = m.ID
		}
		a.publishAssets(r.Context(), c, events.ReasonMove, ids, from...)
		return nil
	}) {
		return
	}
	a.pub.Publish(events.Folders(events.FoldersCounts))
	a.PlanChanged()
	type item struct {
		ID       int64        `json:"id"`
		FolderID int64        `json:"folder_id"`
		Name     string       `json:"name"`
		WantPath string       `json:"want_path"`
		Pending  *PendingJSON `json:"pending"`
	}
	out := make([]item, len(res))
	for i, m := range res {
		out[i] = item{m.ID, m.FolderID, m.Name, m.WantPath, pendingJSON(m.Pending)}
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"assets": out})
}
