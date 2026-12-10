package libraryapi

import (
	"context"
	"encoding/json"
	"net/http"
	"strings"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
)

// GET /api/folders (4.2).
func (a *API) getFolders(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var list []catalog.Folder
	var total int64
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		list, total, err = c.Folders(r.Context())
		return err
	}) {
		return
	}
	out := make([]FolderJSON, len(list))
	for i, f := range list {
		out[i] = folderJSON(f)
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"folders": out, "total": total})
}

// folderBody is the body of POST /api/folders. ParentID is raw so that an explicit null (the top
// level) can be told from an absent member.
type folderBody struct {
	Op       *string         `json:"op"`
	ID       *int64          `json:"id"`
	ParentID json.RawMessage `json:"parent_id"`
	Name     *string         `json:"name"`
}

// parentID reads parent_id: a folder id or null (0).
func (b *folderBody) parentID() (int64, *server.HTTPError) {
	if b.ParentID == nil {
		return 0, server.BadRequest("parent_id", "parent_id is required (a folder id, or null for the top level)")
	}
	if string(b.ParentID) == "null" {
		return 0, nil
	}
	var id int64
	if err := json.Unmarshal(b.ParentID, &id); err != nil || id <= 0 || id > maxJSONID {
		return 0, server.BadRequest("parent_id", "parent_id must be a folder id or null")
	}
	return id, nil
}

// POST /api/folders (4.2): one body shape per op.
func (a *API) postFolders(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b folderBody
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if b.Op == nil {
		server.WriteError(w, server.BadRequest("op", "op is required: create, rename, move or delete"))
		return
	}
	// The members each op takes; any other member is refused (1.4).
	allowed := map[string][]string{
		"create": {"parent_id", "name"},
		"rename": {"id", "name"},
		"move":   {"id", "parent_id"},
		"delete": {"id"},
	}[*b.Op]
	if allowed == nil {
		server.WriteError(w, server.BadRequest("op", "op must be create, rename, move or delete"))
		return
	}
	present := map[string]bool{"id": b.ID != nil, "parent_id": b.ParentID != nil, "name": b.Name != nil}
	for _, name := range []string{"id", "parent_id", "name"} {
		ok := false
		for _, al := range allowed {
			ok = ok || al == name
		}
		if present[name] && !ok {
			server.WriteError(w, server.BadRequest(name, name+" is not accepted with op "+*b.Op))
			return
		}
		if !present[name] && ok {
			msg := name + " is required with op " + *b.Op
			if name == "parent_id" {
				msg += " (a folder id, or null for the top level)"
			}
			server.WriteError(w, server.BadRequest(name, msg))
			return
		}
	}
	if b.ID != nil && (*b.ID <= 0 || *b.ID > maxJSONID) {
		server.WriteError(w, server.BadRequest("id", "id must be a folder id"))
		return
	}
	var parent int64
	if b.ParentID != nil {
		var herr *server.HTTPError
		if parent, herr = b.parentID(); herr != nil {
			server.WriteError(w, herr)
			return
		}
	}
	var f catalog.Folder
	var affected int64
	reason := map[string]string{"create": events.FoldersCreate, "rename": events.FoldersRename,
		"move": events.FoldersMove, "delete": events.FoldersDelete}[*b.Op]
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		ctx := r.Context()
		switch *b.Op {
		case "create":
			if f, err = c.CreateFolder(ctx, parent, *b.Name); err == nil {
				f, err = c.Folder(ctx, f.ID)
			}
		case "rename":
			f, affected, err = c.RenameFolder(ctx, *b.ID, *b.Name)
		case "move":
			f, affected, err = c.MoveFolder(ctx, *b.ID, parent)
		case "delete":
			f, err = c.DeleteFolder(ctx, *b.ID)
		}
		if err != nil {
			return err
		}
		if affected > 0 {
			// Every asset below the folder has a new want_path: refetch those folders.
			sub, err := subtreeIDs(ctx, c, f.Path)
			if err != nil {
				return err
			}
			a.pub.Publish(events.Assets(events.ReasonMove, nil, sub))
		}
		return nil
	}) {
		return
	}
	a.pub.Publish(events.Folders(reason))
	if affected > 0 {
		a.PlanChanged()
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"folder": folderJSON(f), "affected_assets": affected})
}

// subtreeIDs returns the ids of the folder at path and of every folder below it.
func subtreeIDs(ctx context.Context, c *catalog.Catalog, path string) ([]int64, error) {
	list, _, err := c.Folders(ctx)
	if err != nil {
		return nil, err
	}
	var out []int64
	for _, f := range list {
		if f.Path == path || strings.HasPrefix(f.Path, path+"/") {
			out = append(out, f.ID)
		}
	}
	return out, nil
}
