package catalog_test

// A brute-force oracle: the filter grammar of API.md 3 evaluated in Go over every asset, used
// to check the SQL compiler, the keyset pages and the facet counts.

import (
	"context"
	"sort"
	"strings"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

type oracle struct {
	assets   []catalog.Asset
	folders  map[int64]string // id → path
	keywords map[int64]map[int64]bool
	colls    map[int64]map[int64]bool
}

func loadOracle(t testing.TB, c *catalog.Catalog) *oracle {
	t.Helper()
	ctx := context.Background()
	o := &oracle{folders: map[int64]string{}, keywords: map[int64]map[int64]bool{}, colls: map[int64]map[int64]bool{}}
	var ids []int64
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT id FROM assets ORDER BY id")
		for rows.Next() {
			ids = append(ids, rows.Int64(0))
		}
		if err := rows.Err(); err != nil {
			return err
		}
		rows = conn.Query("SELECT id, path FROM folders")
		for rows.Next() {
			o.folders[rows.Int64(0)] = rows.Text(1)
		}
		if err := rows.Err(); err != nil {
			return err
		}
		rows = conn.Query("SELECT asset_id, keyword_id FROM asset_keywords")
		for rows.Next() {
			a := rows.Int64(0)
			if o.keywords[a] == nil {
				o.keywords[a] = map[int64]bool{}
			}
			o.keywords[a][rows.Int64(1)] = true
		}
		if err := rows.Err(); err != nil {
			return err
		}
		rows = conn.Query("SELECT asset_id, collection_id FROM collection_assets")
		for rows.Next() {
			a := rows.Int64(0)
			if o.colls[a] == nil {
				o.colls[a] = map[int64]bool{}
			}
			o.colls[a][rows.Int64(1)] = true
		}
		return rows.Err()
	})
	if err != nil {
		t.Fatal(err)
	}
	for len(ids) > 0 {
		n := min(len(ids), 1000)
		part, err := c.AssetsByIDs(ctx, ids[:n])
		if err != nil {
			t.Fatal(err)
		}
		o.assets = append(o.assets, part...)
		ids = ids[n:]
	}
	return o
}

func inStr(v string, l []string) bool {
	for _, x := range l {
		if x == v {
			return true
		}
	}
	return false
}

func inRange(v float64, r *catalog.Range) bool {
	if v <= 0 {
		return false
	}
	if r.Min != nil && v < float64(*r.Min)/1000 {
		return false
	}
	if r.Max != nil && v > float64(*r.Max)/1000 {
		return false
	}
	return true
}

// inScope applies folder, recursive, stacks and trashed.
func (o *oracle) inScope(a *catalog.Asset, f *catalog.Filter) bool {
	if (a.TrashedAt != "") != f.Trashed {
		return false
	}
	if !f.Expand && !a.StackTop {
		return false
	}
	if f.Folder != 0 {
		if f.Recursive {
			p, ap := o.folders[f.Folder], o.folders[a.FolderID]
			if ap != p && !strings.HasPrefix(ap, p+"/") {
				return false
			}
		} else if a.FolderID != f.Folder {
			return false
		}
	}
	return true
}

// matchField evaluates one facet field (or "" for the non-facet parameters).
func (o *oracle) matchField(a *catalog.Asset, f *catalog.Filter, field string) bool {
	switch field {
	case "rating":
		if r := f.Rating; r != nil {
			switch r.Op {
			case "eq":
				return a.Rating == r.N
			case "ge":
				return a.Rating >= r.N
			case "le":
				return a.Rating <= r.N
			}
		}
	case "flag":
		return f.Flag == nil || inStr(a.Flag, f.Flag)
	case "label":
		return f.Label == nil || inStr(a.Label, f.Label)
	case "tier":
		t := a.Tier
		if t == "" {
			t = "inbox"
		}
		return f.Tier == nil || inStr(t, f.Tier)
	case "pending":
		return f.Pending == nil || *f.Pending == (a.Pending != nil)
	case "camera":
		return f.Camera == nil || inStr(a.Model, f.Camera)
	case "lens":
		return f.Lens == nil || inStr(a.Lens, f.Lens)
	case "kind":
		return f.Kind == nil || inStr(a.Kind, f.Kind)
	case "edited":
		return f.Edited == nil || *f.Edited == a.Edited
	case "damaged":
		return f.Damaged == nil || *f.Damaged == a.Damaged
	case "date":
		day := ""
		if len(a.CapturedAt) >= 10 {
			day = a.CapturedAt[:10]
		}
		if f.From != "" && (day == "" || day < f.From) {
			return false
		}
		if f.To != "" && (day == "" || day > f.To) {
			return false
		}
	case "iso":
		return f.ISO == nil || inRange(float64(a.ISO), f.ISO)
	case "":
		if f.Focal != nil && !inRange(a.Focal, f.Focal) {
			return false
		}
		if f.Aperture != nil && !inRange(a.Aperture, f.Aperture) {
			return false
		}
		if f.Keyword != nil {
			ok := false
			for _, k := range f.Keyword {
				ok = ok || o.keywords[a.ID][k]
			}
			if !ok {
				return false
			}
		}
		if f.Collection != nil {
			ok := false
			for _, k := range f.Collection {
				ok = ok || o.colls[a.ID][k]
			}
			if !ok {
				return false
			}
		}
		if f.Q != "" {
			q := catalog.Fold(f.Q)
			if !strings.Contains(catalog.Fold(a.Name), q) && !strings.Contains(catalog.Fold(o.folders[a.FolderID]), q) {
				return false
			}
		}
	}
	return true
}

var oracleFields = []string{"", "rating", "flag", "label", "tier", "pending", "camera", "lens", "kind", "edited", "damaged", "date", "iso"}

func (o *oracle) match(a *catalog.Asset, f *catalog.Filter, omit string) bool {
	if !o.inScope(a, f) {
		return false
	}
	for _, field := range oracleFields {
		if field != "" && field == omit {
			continue
		}
		if !o.matchField(a, f, field) {
			return false
		}
	}
	return true
}

// less orders two assets by the filter's sort, ties by id in the same direction.
func less(a, b *catalog.Asset, s catalog.Sort) bool {
	c := 0
	switch s.Key {
	case "name":
		c = strings.Compare(asciiLower(a.Name), asciiLower(b.Name))
	case "rating":
		c = a.Rating - b.Rating
	case "imported_at":
		c = strings.Compare(a.ImportedAt, b.ImportedAt)
	default:
		c = strings.Compare(a.CapturedAt, b.CapturedAt)
	}
	if c == 0 {
		c = int(a.ID - b.ID)
	}
	if s.Desc {
		return c > 0
	}
	return c < 0
}

func asciiLower(s string) string {
	b := []byte(s)
	for i, ch := range b {
		if ch >= 'A' && ch <= 'Z' {
			b[i] = ch + 32
		}
	}
	return string(b)
}

// ids returns the matching ids in order, and the scope total.
func (o *oracle) ids(f *catalog.Filter) (ids []int64, total int) {
	var sel []*catalog.Asset
	for i := range o.assets {
		a := &o.assets[i]
		if o.inScope(a, f) {
			total++
		}
		if o.match(a, f, "-") {
			sel = append(sel, a)
		}
	}
	s := f.Sort
	if s.Key == "" {
		s.Key = "captured_at"
	}
	sort.Slice(sel, func(i, j int) bool { return less(sel[i], sel[j], s) })
	for _, a := range sel {
		ids = append(ids, a.ID)
	}
	return ids, total
}

var facetValues = map[string][]string{
	"rating": {"0", "1", "2", "3", "4", "5"}, "flag": catalog.Flags, "label": catalog.Labels,
	"tier": catalog.Tiers, "kind": catalog.Kinds, "edited": {"0", "1"}, "damaged": {"0", "1"}, "pending": {"0", "1"},
}

func b01(b bool) string {
	if b {
		return "1"
	}
	return "0"
}

// facets computes the facet counts the slow way.
func (o *oracle) facets(f *catalog.Filter) (map[string]map[string]int64, map[string]map[any]int64) {
	counts := map[string]map[string]int64{}
	lists := map[string]map[any]int64{}
	for name, vals := range facetValues {
		counts[name] = map[string]int64{}
		for _, v := range vals {
			counts[name][v] = 0
		}
	}
	for _, name := range []string{"camera", "lens", "date", "iso"} {
		lists[name] = map[any]int64{}
	}
	for i := range o.assets {
		a := &o.assets[i]
		for _, name := range catalog.FacetNames {
			if !o.match(a, f, name) {
				continue
			}
			switch name {
			case "rating":
				counts[name][string(rune('0'+a.Rating))]++
			case "flag":
				counts[name][a.Flag]++
			case "label":
				counts[name][a.Label]++
			case "tier":
				t := a.Tier
				if t == "" {
					t = "inbox"
				}
				counts[name][t]++
			case "kind":
				counts[name][a.Kind]++
			case "edited":
				counts[name][b01(a.Edited)]++
			case "damaged":
				counts[name][b01(a.Damaged)]++
			case "pending":
				counts[name][b01(a.Pending != nil)]++
			case "camera":
				lists[name][a.Model]++
			case "lens":
				lists[name][a.Lens]++
			case "iso":
				lists[name][int64(a.ISO)]++
			case "date":
				var v any
				if a.CapturedAt != "" {
					v = a.CapturedAt[:10]
				}
				lists[name][v]++
			}
		}
	}
	return counts, lists
}
