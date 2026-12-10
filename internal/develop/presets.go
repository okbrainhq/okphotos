package develop

import (
	"encoding/json"
	"net/http"
	"strconv"
	"unicode/utf8"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/sqlite"
)

// presetJSON is a preset of API.md 6.5.
type presetJSON struct {
	ID        int64           `json:"id"`
	Name      string          `json:"name"`
	Groups    []string        `json:"groups"`
	Params    json.RawMessage `json:"params"`
	CreatedAt string          `json:"created_at"`
}

func errPresetNotFound() *server.HTTPError {
	return server.NewError(http.StatusNotFound, "preset_not_found", "no such preset")
}

func scanPreset(rows *sqlite.Rows) (presetJSON, error) {
	p := presetJSON{ID: rows.Int64(0), Name: rows.Text(1), Params: json.RawMessage(rows.Text(3)), CreatedAt: rows.Text(4)}
	if err := json.Unmarshal([]byte(rows.Text(2)), &p.Groups); err != nil {
		return p, err
	}
	return p, nil
}

const presetCols = "id, name, groups, params, created_at"

// GET /api/presets
func (m *Module) handleListPresets(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	cat, herr := m.catalog()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	out := []presetJSON{}
	err := cat.View(r.Context(), func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT " + presetCols + " FROM presets ORDER BY name_fold, id")
		defer rows.Close()
		for rows.Next() {
			p, err := scanPreset(rows)
			if err != nil {
				return err
			}
			out = append(out, p)
		}
		return rows.Err()
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"presets": out})
}

// POST /api/presets {"id"?, "name", "groups", "params"}: create, or replace with id.
func (m *Module) handleSavePreset(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		ID     *int64          `json:"id"`
		Name   *string         `json:"name"`
		Groups []string        `json:"groups"`
		Params json.RawMessage `json:"params"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Name == nil || *req.Name == "" || utf8.RuneCountInString(*req.Name) > 100 || !utf8.ValidString(*req.Name) {
		server.WriteError(w, server.BadRequest("name", "name must be 1 to 100 characters"))
		return
	}
	groups, herr := parseGroups(req.Groups)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if isNull(req.Params) {
		server.WriteError(w, server.BadRequest("params", "params is required"))
		return
	}
	pp, herr := paramsBody(req.Params)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	canonical, err := pp.JSON(false)
	if err == nil {
		canonical, err = onlyGroups(canonical, fieldsOf(groups))
	}
	if err != nil {
		server.WriteError(w, errInternal())
		return
	}
	groupsJSON, _ := json.Marshal(groups)
	cat, herr := m.catalog()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	name := *req.Name
	var out presetJSON
	err = cat.Update(r.Context(), func(tx *catalog.Tx) error {
		conn := tx.Conn()
		now := catalog.FormatTime(tx.Now())
		id := int64(0)
		if req.ID != nil {
			id = *req.ID
			n, err := conn.ExecChanges("UPDATE presets SET name = ?, name_fold = ?, groups = ?, params = ?, updated_at = ? WHERE id = ?",
				name, catalog.Fold(name), string(groupsJSON), string(canonical), now, id)
			if err != nil {
				return err
			}
			if n == 0 {
				return errPresetNotFound()
			}
		} else {
			if err := conn.Exec("INSERT INTO presets(name, name_fold, groups, params, created_at, updated_at) VALUES(?,?,?,?,?,?)",
				name, catalog.Fold(name), string(groupsJSON), string(canonical), now, now); err != nil {
				return err
			}
			id = conn.LastInsertRowID()
		}
		rows := conn.Query("SELECT "+presetCols+" FROM presets WHERE id = ?", id)
		defer rows.Close()
		if !rows.Next() {
			if err := rows.Err(); err != nil {
				return err
			}
			return errPresetNotFound()
		}
		var err error
		out, err = scanPreset(rows)
		return err
	})
	if isUnique(err) {
		server.WriteError(w, server.NewError(http.StatusConflict, "conflict", "a preset with this name exists"))
		return
	}
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"preset": out})
}

// DELETE /api/presets/{id}
func (m *Module) handleDeletePreset(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeEmptyBody(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, err := strconv.ParseInt(p["id"], 10, 64)
	if err != nil || id < 1 {
		server.WriteError(w, errPresetNotFound())
		return
	}
	cat, herr := m.catalog()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var n int64
	err = cat.Update(r.Context(), func(tx *catalog.Tx) error {
		var err error
		n, err = tx.Conn().ExecChanges("DELETE FROM presets WHERE id = ?", id)
		return err
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	if n == 0 {
		server.WriteError(w, errPresetNotFound())
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]int64{"deleted": n})
}
