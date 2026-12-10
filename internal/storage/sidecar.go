package storage

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

// Sidecar constants (STORAGE.md 9).
const (
	SidecarFormat  = "okphotos-sidecar"
	SidecarVersion = 1
	SidecarExt     = ".okp"
)

// SidecarName returns the rel of the sidecar of the original at rel: the original's full name
// plus ".okp" (`L1000123.DNG.okp`).
func SidecarName(rel string) string { return rel + SidecarExt }

// Sidecar is the JSON file written beside an original that has non-default metadata
// (STORAGE.md 9). WP-B7 reads it back on rebuild with ParseSidecar.
type Sidecar struct {
	Format         string           `json:"format"`
	Version        int              `json:"version"`
	SHA256         string           `json:"sha256"`
	Size           int64            `json:"size"`
	Name           string           `json:"name"`
	MetaRev        int64            `json:"meta_rev"`
	Marks          SidecarMarks     `json:"marks"`
	Keywords       []string         `json:"keywords"`
	EditRev        int64            `json:"edit_rev"`
	Edit           *json.RawMessage `json:"edit"`
	CapturedAt     *string          `json:"captured_at"`
	CapturedOffset *string          `json:"captured_offset"`
	ImportedAt     string           `json:"imported_at"`
	WrittenAt      string           `json:"written_at"`
}

// SidecarMarks always carries all three marks; Label is "none" or a colour.
type SidecarMarks struct {
	Rating int    `json:"rating"`
	Flag   string `json:"flag"`
	Label  string `json:"label"`
}

// ErrSidecarVersion: the sidecar has a higher version than this build understands. The file is
// reported and skipped, never rewritten or deleted (STORAGE.md 9).
var ErrSidecarVersion = errors.New("storage: sidecar version not supported")

// ParseSidecar parses and checks a sidecar. Unknown fields are ignored.
func ParseSidecar(b []byte) (Sidecar, error) {
	var s Sidecar
	if err := json.Unmarshal(b, &s); err != nil {
		return Sidecar{}, fmt.Errorf("storage: sidecar: %w", err)
	}
	if s.Format != SidecarFormat {
		return Sidecar{}, fmt.Errorf("storage: sidecar: format %q", s.Format)
	}
	if s.Version > SidecarVersion {
		return s, fmt.Errorf("%w: %d", ErrSidecarVersion, s.Version)
	}
	if s.Version < 1 {
		return Sidecar{}, fmt.Errorf("storage: sidecar: version %d", s.Version)
	}
	if raw, err := hex.DecodeString(s.SHA256); err != nil || len(raw) != 32 {
		return Sidecar{}, fmt.Errorf("storage: sidecar: sha256 %q", s.SHA256)
	}
	return s, nil
}

// builtSidecar is a sidecar built from the catalog at one meta_rev.
type builtSidecar struct {
	rev     int64  // the meta_rev it was built at
	json    []byte // nil when the metadata is all default: the asset has no sidecar
	tier    string // where the asset is now
	rel     string // the sidecar's rel beside the original (stored_path + ".okp")
	trashed bool
}

// buildSidecar builds the sidecar of an asset from one catalog snapshot (the content and the
// meta_rev it belongs to are read together).
func buildSidecar(conn *sqlite.Conn, assetID int64, now time.Time) (builtSidecar, error) {
	a, err := loadAsset(conn, assetID)
	if err != nil {
		return builtSidecar{}, err
	}
	out := builtSidecar{rev: a.MetaRev, tier: a.Tier, trashed: a.TrashedAt != ""}
	if a.StoredPath != "" {
		out.rel = SidecarName(a.StoredPath)
	}
	if a.metaDefault() {
		return out, nil
	}
	b, err := sidecarJSON(conn, &a, now)
	if err != nil {
		return builtSidecar{}, err
	}
	out.json = b
	return out, nil
}

func sidecarJSON(conn *sqlite.Conn, a *asset, now time.Time) ([]byte, error) {
	s := Sidecar{
		Format:     SidecarFormat,
		Version:    SidecarVersion,
		SHA256:     hex.EncodeToString(a.SHA[:]),
		Size:       a.Size,
		Name:       a.Name,
		MetaRev:    a.MetaRev,
		Marks:      SidecarMarks{Rating: a.Rating, Flag: a.Flag, Label: a.Label},
		Keywords:   []string{},
		EditRev:    a.EditRev,
		ImportedAt: a.ImportedAt,
		WrittenAt:  catalog.FormatTime(now),
	}
	if a.EditJSON != "" {
		raw := json.RawMessage(a.EditJSON)
		s.Edit = &raw
	}
	if a.CapturedAt != "" {
		v := a.CapturedAt
		s.CapturedAt = &v
	}
	if a.CapturedOffset != "" {
		v := a.CapturedOffset
		s.CapturedOffset = &v
	}
	rows := conn.Query(`SELECT k.name FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id
		WHERE ak.asset_id = ? ORDER BY k.name_fold, k.id`, a.ID)
	defer rows.Close()
	for rows.Next() {
		s.Keywords = append(s.Keywords, rows.Text(0))
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetEscapeHTML(false)
	enc.SetIndent("", "  ")
	if err := enc.Encode(s); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}
