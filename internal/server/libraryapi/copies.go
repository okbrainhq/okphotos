package libraryapi

import (
	"errors"
	"net/http"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
)

const maxCopyIDs = 100

// POST /api/assets/virtual-copy: creates one virtual copy per asset id, sharing the underlying
// original file while copying the selected asset's edits, marks and keywords independently.
func (a *API) postVirtualCopy(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		IDs *[]int64 `json:"ids"`
	}
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if b.IDs == nil {
		server.WriteError(w, server.BadRequest("ids", "ids is required"))
		return
	}
	if herr := checkIDList("ids", *b.IDs, 1, maxCopyIDs); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var created []catalog.Asset
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		if created, err = c.CreateVirtualCopies(r.Context(), *b.IDs); err != nil {
			return err
		}
		ids := make([]int64, 0, len(created)+len(*b.IDs))
		for _, item := range created {
			ids = append(ids, item.ID)
			if item.CopyOf != 0 {
				ids = append(ids, item.CopyOf)
			}
		}
		a.publishAssets(r.Context(), c, events.ReasonCopy, ids)
		return nil
	}) {
		return
	}
	a.pub.Publish(events.Folders(events.FoldersCounts))
	server.WriteJSON(w, http.StatusOK, map[string]any{"assets": assetsJSON(created)})
}

// POST /api/assets/duplicate: duplicates the underlying file of each asset id onto storage and
// creates a standalone catalog asset with copied edits, marks and keywords.
func (a *API) postDuplicate(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var b struct {
		IDs *[]int64 `json:"ids"`
	}
	if herr := server.DecodeJSONBody(r, &b, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if b.IDs == nil {
		server.WriteError(w, server.BadRequest("ids", "ids is required"))
		return
	}
	if herr := checkIDList("ids", *b.IDs, 1, maxCopyIDs); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := checkUniqueIDs("ids", *b.IDs); herr != nil {
		server.WriteError(w, herr)
		return
	}
	dup := a.getDuplicator()
	if dup == nil {
		server.WriteError(w, server.NewError(http.StatusNotImplemented, "not_implemented", "file duplication requires the storage service"))
		return
	}
	created, err := dup.DuplicateAssets(r.Context(), *b.IDs)
	if len(created) > 0 {
		ids := make([]int64, len(created))
		for i, item := range created {
			ids[i] = item.ID
		}
		_ = a.lib.Use(func(c *catalog.Catalog) error {
			a.publishAssets(r.Context(), c, events.ReasonDuplicate, ids)
			return nil
		})
		a.pub.Publish(events.Folders(events.FoldersCounts))
		a.PlanChanged()
	}
	if err != nil {
		apiErr := a.apiError(r, err)
		if len(created) > 0 {
			ids := make([]int64, len(created))
			for i, item := range created {
				ids[i] = item.ID
			}
			var he *server.HTTPError
			if errors.As(apiErr, &he) {
				apiErr = he.With("created_ids", ids)
			} else {
				apiErr = server.NewError(http.StatusInternalServerError, "internal_error", apiErr.Error()).With("created_ids", ids)
			}
		}
		server.WriteError(w, apiErr)
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"assets": assetsJSON(created)})
}

func checkUniqueIDs(param string, ids []int64) *server.HTTPError {
	seen := make(map[int64]bool, len(ids))
	for _, id := range ids {
		if seen[id] {
			return server.BadRequest(param, param+" must not contain duplicates")
		}
		seen[id] = true
	}
	return nil
}
