package libraryapi

import (
	"bytes"
	"encoding/json"

	"okphotos/internal/catalog"
)

// The JSON shapes of docs/API.md section 4. Nullable members are pointers or `any` so that they
// are always present (1.6: "nullable fields are always present with value null").

// PendingJSON is the asset's `pending` member (4.1).
type PendingJSON struct {
	Kind  string `json:"kind"`
	State string `json:"state"`
	OpID  *int64 `json:"op_id"`
}

func pendingJSON(p *catalog.Pending) *PendingJSON {
	if p == nil {
		return nil
	}
	out := &PendingJSON{Kind: p.Kind, State: p.State}
	if p.OpID != 0 {
		id := p.OpID
		out.OpID = &id
	}
	return out
}

// StackJSON is `stack`.
type StackJSON struct {
	ID    int64 `json:"id"`
	Top   bool  `json:"top"`
	Count int   `json:"count"`
}

// SizeJSON is `embedded`.
type SizeJSON struct {
	Width  int `json:"width"`
	Height int `json:"height"`
}

// DevelopJSON is `develop`.
type DevelopJSON struct {
	OK     bool    `json:"ok"`
	Reason *string `json:"reason"`
}

// AssetJSON is the summary form of an asset (4.1).
type AssetJSON struct {
	ID               int64        `json:"id"`
	SHA              string       `json:"sha"`
	Kind             string       `json:"kind"`
	Name             string       `json:"name"`
	FolderID         int64        `json:"folder_id"`
	Size             int64        `json:"size"`
	CapturedAt       *string      `json:"captured_at"`
	ImportedAt       string       `json:"imported_at"`
	Model            string       `json:"model"`
	Lens             string       `json:"lens"`
	ISO              int          `json:"iso"`
	Shutter          float64      `json:"shutter"`
	Aperture         float64      `json:"aperture"`
	Focal            float64      `json:"focal"`
	Width            int          `json:"width"`
	Height           int          `json:"height"`
	Orientation      int          `json:"orientation"`
	Rating           int          `json:"rating"`
	Flag             string       `json:"flag"`
	Label            string       `json:"label"`
	Damaged          *string      `json:"damaged"`
	Tier             string       `json:"tier"`
	WantTier         string       `json:"want_tier"`
	Local            string       `json:"local"`
	Pending          *PendingJSON `json:"pending"`
	Edited           bool         `json:"edited"`
	EditRev          int64        `json:"edit_rev"`
	MetaRev          int64        `json:"meta_rev"`
	Stack            *StackJSON   `json:"stack"`
	Embedded         *SizeJSON    `json:"embedded"`
	Develop          DevelopJSON  `json:"develop"`
	TrashedAt        *string      `json:"trashed_at"`
	CopyOf           *int64       `json:"copy_of,omitempty"`
	CopyName         string       `json:"copy_name,omitempty"`
	VirtualCopyCount int          `json:"virtual_copy_count,omitempty"`
}

// IDName is a keyword or collection inside an asset detail.
type IDName struct {
	ID   int64  `json:"id"`
	Name string `json:"name"`
}

// AssetDetailJSON is the detail form (4.1, second block).
type AssetDetailJSON struct {
	AssetJSON
	Folder           string   `json:"folder"`
	Make             string   `json:"make"`
	CapturedOffset   *string  `json:"captured_offset"`
	StoredPath       *string  `json:"stored_path"`
	WantPath         string   `json:"want_path"`
	StoredVerifiedAt *string  `json:"stored_verified_at"`
	SidecarRevStored int64    `json:"sidecar_rev_stored"`
	SourcePath       string   `json:"source_path"`
	ImportID         *string  `json:"import_id"`
	Keywords         []IDName `json:"keywords"`
	Collections      []IDName `json:"collections"`
	StackMembers     []int64  `json:"stack_members"`
	CopyMasterName   string   `json:"copy_master_name,omitempty"`
	VirtualCopies    []int64  `json:"virtual_copies,omitempty"`
}

func strOrNull(s string) *string {
	if s == "" {
		return nil
	}
	return &s
}

// tierName is the API name of an actual tier ("" is the inbox).
func tierName(t string) string {
	if t == "" {
		return "inbox"
	}
	return t
}

// damagedJSON: the catalog stores damaged as 0/1; 1 is a truncated file (4.1: empty files are
// never imported).
func damagedJSON(d bool) *string {
	if d {
		s := "truncated"
		return &s
	}
	return nil
}

func assetJSON(a *catalog.Asset) AssetJSON {
	out := AssetJSON{
		ID: a.ID, SHA: a.SHA(), Kind: a.Kind, Name: a.Name, FolderID: a.FolderID, Size: a.Size,
		CapturedAt: strOrNull(a.CapturedAt), ImportedAt: a.ImportedAt,
		Model: a.Model, Lens: a.Lens, ISO: a.ISO, Shutter: a.Shutter, Aperture: a.Aperture, Focal: a.Focal,
		Width: a.Width, Height: a.Height, Orientation: a.Orientation,
		Rating: a.Rating, Flag: a.Flag, Label: a.Label, Damaged: damagedJSON(a.Damaged),
		Tier: tierName(a.Tier), WantTier: a.WantTier, Local: a.LocalState, Pending: pendingJSON(a.Pending),
		Edited: a.Edited, EditRev: a.EditRev, MetaRev: a.MetaRev,
		Develop:          DevelopJSON{OK: a.DevelopReason == "", Reason: strOrNull(a.DevelopReason)},
		TrashedAt:        strOrNull(a.TrashedAt),
		CopyName:         a.CopyName,
		VirtualCopyCount: a.VirtualCopyCount,
	}
	if a.CopyOf != 0 {
		m := a.CopyOf
		out.CopyOf = &m
	}
	if out.Orientation == 0 {
		out.Orientation = 1
	}
	if a.StackID != 0 {
		out.Stack = &StackJSON{ID: a.StackID, Top: a.StackTop, Count: a.StackCount}
	}
	if a.EmbeddedWidth > 0 {
		out.Embedded = &SizeJSON{Width: a.EmbeddedWidth, Height: a.EmbeddedHeight}
	}
	return out
}

func assetsJSON(list []catalog.Asset) []AssetJSON {
	out := make([]AssetJSON, len(list))
	for i := range list {
		out[i] = assetJSON(&list[i])
	}
	return out
}

func assetDetailJSON(d *catalog.AssetDetail) AssetDetailJSON {
	out := AssetDetailJSON{
		AssetJSON: assetJSON(&d.Asset), Folder: d.Folder, Make: d.Make,
		CapturedOffset: strOrNull(d.CapturedOffset), StoredPath: strOrNull(d.StoredPath), WantPath: d.WantPath,
		StoredVerifiedAt: strOrNull(d.StoredVerifiedAt), SidecarRevStored: d.SidecarRevStored,
		SourcePath: d.SourcePath, ImportID: strOrNull(d.ImportID),
		Keywords: []IDName{}, Collections: []IDName{}, StackMembers: d.StackMembers,
		CopyMasterName: d.CopyMasterName, VirtualCopies: d.VirtualCopies,
	}
	for _, k := range d.Keywords {
		out.Keywords = append(out.Keywords, IDName{k.ID, k.Name})
	}
	for _, c := range d.Collections {
		out.Collections = append(out.Collections, IDName{c.ID, c.Name})
	}
	if out.StackMembers == nil {
		out.StackMembers = []int64{d.ID} // not stacked: the asset alone
	}
	return out
}

// FolderJSON is one folder of GET /api/folders (4.2).
type FolderJSON struct {
	ID             int64  `json:"id"`
	ParentID       *int64 `json:"parent_id"`
	Name           string `json:"name"`
	Path           string `json:"path"`
	Count          int64  `json:"count"`
	CountRecursive int64  `json:"count_recursive"`
}

func folderJSON(f catalog.Folder) FolderJSON {
	out := FolderJSON{ID: f.ID, Name: f.Name, Path: f.Path, Count: f.Count, CountRecursive: f.CountRecursive}
	if f.ParentID != 0 {
		p := f.ParentID
		out.ParentID = &p
	}
	return out
}

// KeywordJSON is a keyword with its asset count (4.8).
type KeywordJSON struct {
	ID    int64  `json:"id"`
	Name  string `json:"name"`
	Count int64  `json:"count"`
}

// CollectionJSON is a collection (4.8).
type CollectionJSON struct {
	ID        int64  `json:"id"`
	Name      string `json:"name"`
	Count     int64  `json:"count"`
	CreatedAt string `json:"created_at"`
}

func collectionJSON(c catalog.Collection) CollectionJSON {
	return CollectionJSON{ID: c.ID, Name: c.Name, Count: c.Count, CreatedAt: c.CreatedAt}
}

// FilterJSON is a saved filter (4.7).
type FilterJSON struct {
	ID        int64  `json:"id"`
	Name      string `json:"name"`
	Query     string `json:"query"`
	CreatedAt string `json:"created_at"`
	UpdatedAt string `json:"updated_at"`
}

func filterJSON(s catalog.SavedFilter) FilterJSON {
	return FilterJSON{ID: s.ID, Name: s.Name, Query: s.Query, CreatedAt: s.CreatedAt, UpdatedAt: s.UpdatedAt}
}

// orderedObject is a JSON object whose members keep their order (enum facets list their values
// in the order of the contract's tables, as the examples show).
type orderedObject struct {
	keys []string
	vals []any
}

func (o *orderedObject) add(k string, v any) {
	o.keys = append(o.keys, k)
	o.vals = append(o.vals, v)
}

func (o orderedObject) MarshalJSON() ([]byte, error) {
	var b bytes.Buffer
	b.WriteByte('{')
	for i, k := range o.keys {
		if i > 0 {
			b.WriteByte(',')
		}
		kb, _ := json.Marshal(k)
		b.Write(kb)
		b.WriteByte(':')
		vb, err := json.Marshal(o.vals[i])
		if err != nil {
			return nil, err
		}
		b.Write(vb)
	}
	b.WriteByte('}')
	return b.Bytes(), nil
}
