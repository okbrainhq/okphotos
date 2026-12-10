package catalog

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"hash/fnv"
	"sort"
	"strconv"
	"strings"
	"sync"

	"okphotos/internal/sqlite"
)

// compiled is a filter turned into SQL over "assets a". Every value is a bound parameter;
// the SQL text depends only on which parameters are present and how many values they have.
type compiled struct {
	scope     []string // folder, recursive, stacks, trashed
	scopeArgs []any
	conds     []cond // filter parameters
	// noHint: the filter selects a small keyword or collection membership, so the planner may
	// drive the query from the membership table instead of scanning a covering index.
	noHint bool
}

// index returns the covering index to name in FROM, or "" to leave the choice to the planner.
func (c *compiled) index(name string) string {
	if c.noHint {
		return ""
	}
	return name
}

// smallMembership is the keyword or collection size below which the membership table drives
// the query.
const smallMembership = 20000

type cond struct {
	field string // facet name the condition belongs to ("" for none)
	sql   string
	args  []any
}

// pendingExpr is the pending filter: a planned operation (sync_pending) or a live row in ops
// (live_ops, kept by triggers), both inside the covering indexes.
const pendingExpr = "a.pending"

// compile validates the ids the filter names (folder, keyword, collection) against the catalog
// and builds the WHERE clauses.
func (f *Filter) compile(conn *sqlite.Conn) (*compiled, error) {
	c := &compiled{}
	if f.Trashed {
		c.scope = append(c.scope, "a.trashed = 1")
	} else {
		c.scope = append(c.scope, "a.trashed = 0")
	}
	if !f.Expand {
		c.scope = append(c.scope, "a.stack_top = 1")
	}
	if f.Folder != 0 {
		path, err := conn.QueryText("SELECT path FROM folders WHERE id = ?", f.Folder)
		if err == sqlite.ErrNoRows {
			return nil, badFilter("folder", "unknown folder id %d", f.Folder)
		}
		if err != nil {
			return nil, err
		}
		if f.Recursive {
			lo, hi := subtreeRange(path)
			c.scope = append(c.scope, "a.folder_id IN (SELECT id FROM folders WHERE path = ? OR (path > ? AND path < ?))")
			c.scopeArgs = append(c.scopeArgs, path, lo, hi)
		} else {
			c.scope = append(c.scope, "a.folder_id = ?")
			c.scopeArgs = append(c.scopeArgs, f.Folder)
		}
	}
	add := func(field, sql string, args ...any) { c.conds = append(c.conds, cond{field, sql, args}) }
	in := func(col string, vals []string) (string, []any) {
		args := make([]any, len(vals))
		for i, v := range vals {
			args[i] = v
		}
		if len(vals) == 1 {
			return col + " = ?", args
		}
		return col + " IN (" + placeholders(len(vals)) + ")", args
	}
	if r := f.Rating; r != nil {
		op := map[string]string{"eq": "=", "ge": ">=", "le": "<="}[r.Op]
		add("rating", "a.rating "+op+" ?", r.N)
	}
	if f.Flag != nil {
		s, a := in("a.flag", f.Flag)
		add("flag", s, a...)
	}
	if f.Label != nil {
		s, a := in("a.label", f.Label)
		add("label", s, a...)
	}
	if f.Tier != nil {
		vals := make([]string, len(f.Tier))
		for i, t := range f.Tier {
			if t == "inbox" {
				t = ""
			}
			vals[i] = t
		}
		s, a := in("a.tier", vals)
		add("tier", s, a...)
	}
	if f.Pending != nil {
		if *f.Pending {
			add("pending", pendingExpr)
		} else {
			add("pending", pendingExpr+" = 0")
		}
	}
	if f.Camera != nil {
		s, a := in("a.model", f.Camera)
		add("camera", s, a...)
	}
	if f.Lens != nil {
		s, a := in("a.lens", f.Lens)
		add("lens", s, a...)
	}
	if f.Kind != nil {
		s, a := in("a.kind", f.Kind)
		add("kind", s, a...)
	}
	if f.Edited != nil {
		add("edited", "a.edited = ?", *f.Edited)
	}
	if f.Damaged != nil {
		add("damaged", "a.damaged = ?", *f.Damaged)
	}
	// capture_day is '' for an unknown time, which sorts before every date; as the second
	// column of assets_sort_captured it makes the date filter an index range.
	if f.From != "" {
		add("date", "a.capture_day >= ?", f.From)
	}
	if f.To != "" {
		add("date", "a.capture_day <> '' AND a.capture_day <= ?", f.To)
	}
	if r := f.ISO; r != nil {
		s, a := rangeSQL("a.iso", r, true)
		add("iso", s, a...)
	}
	if r := f.Focal; r != nil {
		s, a := rangeSQL("a.focal", r, false)
		add("", s, a...)
	}
	if r := f.Aperture; r != nil {
		s, a := rangeSQL("a.aperture", r, false)
		add("", s, a...)
	}
	if f.Keyword != nil {
		if err := checkExist(conn, "keywords", "keyword", f.Keyword); err != nil {
			return nil, err
		}
		add("", "a.id IN (SELECT asset_id FROM asset_keywords WHERE keyword_id IN ("+placeholders(len(f.Keyword))+"))", int64Args(f.Keyword)...)
		n, err := conn.QueryInt64("SELECT count(*) FROM asset_keywords WHERE keyword_id IN ("+placeholders(len(f.Keyword))+")", int64Args(f.Keyword)...)
		if err != nil {
			return nil, err
		}
		c.noHint = c.noHint || n <= smallMembership
	}
	if f.Collection != nil {
		if err := checkExist(conn, "collections", "collection", f.Collection); err != nil {
			return nil, err
		}
		add("", "a.id IN (SELECT asset_id FROM collection_assets WHERE collection_id IN ("+placeholders(len(f.Collection))+"))", int64Args(f.Collection)...)
		n, err := conn.QueryInt64("SELECT count(*) FROM collection_assets WHERE collection_id IN ("+placeholders(len(f.Collection))+")", int64Args(f.Collection)...)
		if err != nil {
			return nil, err
		}
		c.noHint = c.noHint || n <= smallMembership
	}
	if f.Q != "" {
		// Case-insensitive substring of the name or the folder path (instr on the folded
		// text: no wildcards). The folders that match are resolved first; usually there are
		// none or a few.
		q := Fold(f.Q)
		var folders []int64
		rows := conn.Query("SELECT id FROM folders WHERE instr(path_fold, ?) > 0", q)
		for rows.Next() {
			folders = append(folders, rows.Int64(0))
		}
		if err := rows.Err(); err != nil {
			return nil, err
		}
		cond, args := "instr(a.name_fold, ?) > 0", []any{q}
		switch {
		case len(folders) > 0 && len(folders) <= 500:
			cond = "(instr(a.name_fold, ?) > 0 OR a.folder_id IN (" + placeholders(len(folders)) + "))"
			args = append(args, int64Args(folders)...)
		case len(folders) > 500:
			cond = "(instr(a.name_fold, ?) > 0 OR a.folder_id IN (SELECT id FROM folders WHERE instr(path_fold, ?) > 0))"
			args = append(args, q)
		}
		add("", cond, args...)
	}
	return c, nil
}

func checkExist(conn *sqlite.Conn, table, param string, ids []int64) error {
	n, err := conn.QueryInt64("SELECT count(*) FROM "+table+" WHERE id IN ("+placeholders(len(ids))+")", int64Args(ids)...)
	if err != nil {
		return err
	}
	if int(n) != len(ids) {
		return badFilter(param, "unknown %s id", param)
	}
	return nil
}

func rangeSQL(col string, r *Range, ints bool) (string, []any) {
	parts := []string{col + " > 0"} // unknown (0) never matches a range
	var args []any
	val := func(v int64) any {
		if ints {
			return v / 1000
		}
		return float64(v) / 1000
	}
	if r.Min != nil && r.Max != nil && *r.Min == *r.Max {
		return col + " > 0 AND " + col + " = ?", []any{val(*r.Min)}
	}
	if r.Min != nil {
		parts = append(parts, col+" >= ?")
		args = append(args, val(*r.Min))
	}
	if r.Max != nil {
		parts = append(parts, col+" <= ?")
		args = append(args, val(*r.Max))
	}
	return strings.Join(parts, " AND "), args
}

// where returns the WHERE clause (without the keyword) with every condition except those of
// facet field omit, and the scope only when scopeOnly is set.
func (c *compiled) where(omit string, scopeOnly bool) (string, []any) {
	parts := append([]string(nil), c.scope...)
	args := append([]any(nil), c.scopeArgs...)
	if !scopeOnly {
		for _, cd := range c.conds {
			if omit != "" && cd.field == omit {
				continue
			}
			parts = append(parts, cd.sql)
			args = append(args, cd.args...)
		}
	}
	return strings.Join(parts, " AND "), args
}

// sortSpec describes how a sort key is ordered: the ORDER BY columns (before the id
// tie-break), the library-wide covering index that yields that order, and the key's value
// column for cursors.
type sortSpec struct {
	cols  []string
	index string
	value string
}

func sortOf(key string, folderScope bool) sortSpec {
	switch key {
	case "name":
		return sortSpec{[]string{"a.name COLLATE NOCASE"}, "assets_sort_name", "a.name"}
	case "rating":
		return sortSpec{[]string{"a.rating"}, "assets_sort_rating", "a.rating"}
	case "imported_at":
		return sortSpec{[]string{"a.imported_at"}, "assets_sort_imported", "a.imported_at"}
	}
	if folderScope {
		// the order of assets_folder_captured
		return sortSpec{[]string{"a.captured_at"}, "", "a.captured_at"}
	}
	// capture_day is the date prefix of captured_at, so this is the order (captured_at, id)
	// with unknown times ('') first; the index also serves the date facet.
	return sortSpec{[]string{"a.capture_day", "a.captured_at"}, "assets_sort_captured", "a.captured_at"}
}

// cursorArgs returns the sort column values of a cursor key, in sortSpec.cols order.
func (s sortSpec) cursorArgs(k any) []any {
	if len(s.cols) == 2 {
		v := k.(string)
		day := v
		if len(day) > 10 {
			day = day[:10]
		}
		return []any{day, v}
	}
	return []any{k}
}

// from returns the FROM clause with the index the query must use: library-wide (and recursive
// folder) queries name a covering index; a single-folder query reads the folder's rows through
// a folder index (a folder holds a small part of the library); "" leaves the choice to the
// planner.
func (f *Filter) from(index string) string {
	switch {
	case index == "":
		return "assets a"
	case f.folderScope() && index == "assets_sort_name":
		return "assets a INDEXED BY assets_folder_name"
	case f.folderScope():
		return "assets a INDEXED BY assets_folder_captured"
	}
	return "assets a INDEXED BY " + index
}

// folderScope reports a single-folder scope, which the planner serves from the folder indexes.
func (f *Filter) folderScope() bool { return f.Folder != 0 && !f.Recursive }

// cursor is the decoded form of an after= value: the sort key and id of the last row of the
// previous page, plus a digest of the canonical query it belongs to.
type cursor struct {
	K any    `json:"k"`
	I int64  `json:"i"`
	H string `json:"h"`
}

func queryDigest(canonical string) string {
	h := fnv.New64a()
	h.Write([]byte(canonical))
	return strconv.FormatUint(h.Sum64(), 36)
}

func encodeCursor(k any, id int64, canonical string) string {
	b, _ := json.Marshal(cursor{K: k, I: id, H: queryDigest(canonical)})
	return base64.RawURLEncoding.EncodeToString(b)
}

func decodeCursor(s, canonical, key string) (cursor, error) {
	var c cursor
	bad := paramErr("after", "is not a cursor of this endpoint, filter and sort")
	b, err := base64.RawURLEncoding.DecodeString(s)
	if err != nil || json.Unmarshal(b, &c) != nil || c.H != queryDigest(canonical) || c.I <= 0 {
		return c, bad
	}
	switch key {
	case "rating":
		v, ok := c.K.(float64)
		if !ok || v != float64(int64(v)) {
			return c, bad
		}
		c.K = int64(v)
	default:
		if _, ok := c.K.(string); !ok {
			return c, bad
		}
	}
	return c, nil
}

// Page is one page of an asset list (API.md 4.3). Matched and Total are computed on the first
// page only (Counted); Next is "" on the last page.
type Page struct {
	Items   []Asset
	Next    string
	Counted bool
	Matched int64
	Total   int64
	Query   string // canonical(query)
}

// DefaultLimit and MaxLimit bound a page (API.md 1.7).
const (
	DefaultLimit = 200
	MaxLimit     = 1000
)

// pageQuery is the SQL of one page of ids (limit+1 rows, with the sort key of each row).
func (f *Filter) pageQuery(cp *compiled, key string, cur *cursor, limit int) (string, []any) {
	where, args := cp.where("", false)
	spec := sortOf(key, f.folderScope())
	dir, cmp := "ASC", ">"
	if f.Sort.Desc {
		dir, cmp = "DESC", "<"
	}
	if cur != nil {
		where += " AND (" + strings.Join(spec.cols, ", ") + ", a.id) " + cmp + " (" + placeholders(len(spec.cols)) + ", ?)"
		args = append(args, spec.cursorArgs(cur.K)...)
		args = append(args, cur.I)
	}
	order := make([]string, 0, len(spec.cols)+1)
	for _, col := range append(spec.cols, "a.id") {
		order = append(order, col+" "+dir)
	}
	args = append(args, limit+1)
	return "SELECT a.id, " + spec.value + " FROM " + f.from(cp.index(spec.index)) + " WHERE " + where +
		" ORDER BY " + strings.Join(order, ", ") + " LIMIT ?", args
}

// ListAssets returns one page of the assets selected by f, in f's order, after the cursor
// after ("" for the first page). limit 0 means DefaultLimit.
func (c *Catalog) ListAssets(ctx context.Context, f *Filter, after string, limit int) (Page, error) {
	if f == nil {
		f = &Filter{}
	}
	if limit == 0 {
		limit = DefaultLimit
	}
	if limit < 1 || limit > MaxLimit {
		return Page{}, paramErr("limit", "must be between 1 and %d", MaxLimit)
	}
	p := Page{Query: f.Canonical()}
	key := f.Sort.Key
	if key == "" {
		key = "captured_at"
	}
	var cur *cursor
	if after != "" {
		cc, err := decodeCursor(after, p.Query, key)
		if err != nil {
			return p, err
		}
		cur = &cc
	}
	gen := c.db.Generation()
	var cp *compiled
	setup := func(conn *sqlite.Conn) error {
		var err error
		cp, err = f.compile(conn)
		return err
	}
	items := func(conn *sqlite.Conn) error {
		// The page's ids come from the covering index of the sort (one row more tells whether
		// there is a next page); then the full rows are read by id.
		q, args := f.pageQuery(cp, key, cur, limit)
		rows := conn.Query(q, args...)
		var ids []int64
		var keys []any
		for rows.Next() {
			ids = append(ids, rows.Int64(0))
			keys = append(keys, rows.Value(1))
		}
		if err := rows.Err(); err != nil {
			return err
		}
		if len(ids) > limit {
			p.Next = encodeCursor(keys[limit-1], ids[limit-1], p.Query)
			ids = ids[:limit]
		}
		var err error
		if p.Items, err = assetsByIDs(conn, ids, autoDemote(conn)); err != nil {
			return err
		}
		if len(p.Items) != len(ids) {
			return fmt.Errorf("catalog: page rows vanished inside one snapshot")
		}
		return nil
	}
	var err error
	if cur != nil {
		err = c.View(ctx, func(conn *sqlite.Conn) error {
			if err := setup(conn); err != nil {
				return err
			}
			return items(conn)
		})
		return p, err
	}
	// First page: the counts run beside the page query, on the same snapshot.
	p.Counted = true
	err = c.db.ReadConcurrent(ctx, setup, items, func(conn *sqlite.Conn) error {
		var err error
		if p.Matched, err = countWhere(conn, f, cp); err != nil {
			return err
		}
		p.Total, err = c.total(conn, gen, f, cp)
		return err
	})
	return p, err
}

// countWhere counts the assets matching the scope and the filter. A filter on one field that
// has a narrow index (PLAN 6.3) counts on that index; anything else counts on the covering
// assets_facets index.
func countWhere(conn *sqlite.Conn, f *Filter, cp *compiled) (int64, error) {
	q, args := countQuery(f, cp)
	return conn.QueryInt64(q, args...)
}

func countQuery(f *Filter, cp *compiled) (string, []any) {
	where, args := cp.where("", false)
	index := "assets_facets"
	if field, ok := cp.singleField(); ok {
		switch field {
		case "label":
			index = "assets_label"
		case "tier":
			index = "assets_tier"
		case "camera":
			index = "assets_model"
		case "lens":
			index = "assets_lens"
		case "date":
			index = "assets_sort_captured"
		case "rating":
			if r := f.Rating; (r.Op == "ge" || r.Op == "eq") && r.N >= 1 {
				index, where = "assets_rated", where+" AND a.rating > 0"
			}
		case "flag":
			if !inList("none", f.Flag) {
				index, where = "assets_flagged", where+" AND a.flag <> 'none'"
			}
		}
	}
	return "SELECT count(*) FROM " + f.from(cp.index(index)) + " WHERE " + where, args
}

// singleField reports the facet field when every filter condition belongs to that one field.
func (c *compiled) singleField() (string, bool) {
	if len(c.conds) == 0 {
		return "", false
	}
	field := c.conds[0].field
	for _, cd := range c.conds {
		if cd.field != field || field == "" {
			return "", false
		}
	}
	return field, true
}

// totalCache remembers scope-only counts (the API's total) per catalog generation.
type totalCache struct {
	mu  sync.Mutex
	gen uint64
	m   map[string]int64
}

// total counts the assets selected by the scope alone (folder, recursive, stacks, trashed).
func (c *Catalog) total(conn *sqlite.Conn, gen uint64, f *Filter, cp *compiled) (int64, error) {
	key := fmt.Sprintf("%d|%t|%t|%t", f.Folder, f.Recursive, f.Expand, f.Trashed)
	c.totals.mu.Lock()
	if c.totals.gen == gen {
		if n, ok := c.totals.m[key]; ok {
			c.totals.mu.Unlock()
			return n, nil
		}
	}
	c.totals.mu.Unlock()
	where, args := cp.where("", true)
	n, err := conn.QueryInt64("SELECT count(*) FROM "+f.from("assets_facets")+" WHERE "+where, args...) // scope only: no hint change
	if err != nil {
		return 0, err
	}
	c.totals.mu.Lock()
	if c.totals.gen != gen || c.totals.m == nil {
		c.totals.gen, c.totals.m = gen, map[string]int64{}
	}
	c.totals.m[key] = n
	c.totals.mu.Unlock()
	return n, nil
}

// MaxIDs caps AssetIDs (API.md 4.3).
const MaxIDs = 1_000_000

// IDList is the result of AssetIDs.
type IDList struct {
	IDs       []int64
	Matched   int64
	Total     int64
	Truncated bool
	Query     string
}

// AssetIDs returns every matching id in f's order (at most MaxIDs), for the virtualised grid,
// loupe navigation and select-all.
func (c *Catalog) AssetIDs(ctx context.Context, f *Filter) (IDList, error) {
	if f == nil {
		f = &Filter{}
	}
	out := IDList{Query: f.Canonical()}
	gen := c.db.Generation()
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		cp, err := f.compile(conn)
		if err != nil {
			return err
		}
		where, args := cp.where("", false)
		spec := sortOf(f.Sort.Key, f.folderScope())
		dir := "ASC"
		if f.Sort.Desc {
			dir = "DESC"
		}
		order := make([]string, 0, len(spec.cols)+1)
		for _, col := range append(spec.cols, "a.id") {
			order = append(order, col+" "+dir)
		}
		args = append(args, MaxIDs+1)
		rows := conn.Query("SELECT a.id FROM "+f.from(cp.index(spec.index))+" WHERE "+where+" ORDER BY "+strings.Join(order, ", ")+" LIMIT ?", args...)
		defer rows.Close()
		for rows.Next() {
			if len(out.IDs) == MaxIDs {
				out.Truncated = true
				break
			}
			out.IDs = append(out.IDs, rows.Int64(0))
		}
		if err := rows.Err(); err != nil {
			return err
		}
		rows.Close()
		out.Matched = int64(len(out.IDs))
		if out.Truncated {
			if out.Matched, err = countWhere(conn, f, cp); err != nil {
				return err
			}
		}
		out.Total, err = c.total(conn, gen, f, cp)
		return err
	})
	return out, err
}

// FacetValue is one entry of a value-list facet (camera, lens, date, iso). Value is a string,
// nil (date: no capture time) or an int64 (iso).
type FacetValue struct {
	Value any
	Count int64
}

// Facets are the facet counts of API.md 4.4. Counts holds the enum facets (every value
// present, zero included); Lists holds camera, lens, date and iso.
type Facets struct {
	Matched int64
	Total   int64
	Counts  map[string]map[string]int64
	Lists   map[string][]FacetValue
}

var facetEnum = map[string][]string{
	"rating":  {"0", "1", "2", "3", "4", "5"},
	"flag":    Flags,
	"label":   Labels,
	"tier":    Tiers,
	"kind":    Kinds,
	"edited":  {"0", "1"},
	"damaged": {"0", "1"},
	"pending": {"0", "1"},
}

// facetKeyFields are the enum facets packed in assets.facet_key: name, bit shift, bit width
// (see the schema). Their values are the facetEnum lists in order.
var facetKeyFields = []struct {
	name         string
	shift, width uint
}{
	{"rating", 0, 3}, {"flag", 3, 2}, {"label", 5, 3}, {"tier", 8, 2}, {"kind", 10, 2},
	{"damaged", 12, 1}, {"edited", 13, 1}, {"pending", 14, 1},
}

// mask returns the SQL truth value "the row passes every facet-backed filter except those of
// facet omit" ("1" when there is none).
func (c *compiled) mask(omit string) (string, []any) {
	var parts []string
	var args []any
	for _, cd := range c.conds {
		if cd.field == "" || cd.field == omit {
			continue
		}
		parts = append(parts, "("+cd.sql+")")
		args = append(args, cd.args...)
	}
	if len(parts) == 0 {
		return "1", nil
	}
	return "(" + strings.Join(parts, " AND ") + ")", args
}

// base returns the scope and the filters that no facet stands for (focal, aperture, keyword,
// collection, q): they apply to every facet.
func (c *compiled) base() (string, []any) {
	parts := append([]string(nil), c.scope...)
	args := append([]any(nil), c.scopeArgs...)
	for _, cd := range c.conds {
		if cd.field == "" {
			parts = append(parts, cd.sql)
			args = append(args, cd.args...)
		}
	}
	return strings.Join(parts, " AND "), args
}

// prefilter returns a condition every row that counts in at least one facet satisfies: it
// passes all facet-backed fields but at most one. With fewer than two such fields it is "".
func (c *compiled) prefilter() (string, []any) {
	byField := map[string][]cond{}
	var order []string
	for _, cd := range c.conds {
		if cd.field == "" {
			continue
		}
		if _, ok := byField[cd.field]; !ok {
			order = append(order, cd.field)
		}
		byField[cd.field] = append(byField[cd.field], cd)
	}
	if len(order) < 2 {
		return "", nil
	}
	var terms []string
	var args []any
	for _, field := range order {
		var parts []string
		for _, cd := range byField[field] {
			parts = append(parts, "("+cd.sql+")")
			args = append(args, cd.args...)
		}
		terms = append(terms, "("+strings.Join(parts, " AND ")+")")
	}
	return "(" + strings.Join(terms, " + ") + ") >= " + strconv.Itoa(len(order)-1), args
}

func (c *compiled) has(field string) bool {
	for _, cd := range c.conds {
		if cd.field == field {
			return true
		}
	}
	return false
}

// facetQuery is the main facet scan: one row per (stack_top, facet_key, model, lens, iso)
// group with one conditional count per distinct mask; maskCol maps a facet name ("" for the
// full filter) to its count column after the five group columns.
func (f *Filter) facetQuery(cp *compiled) (string, []any, map[string]int) {
	var aggs []string
	var aggArgs []any
	maskCol := map[string]int{}
	byOmit := map[string]int{}
	for _, name := range append([]string{""}, FacetNames...) {
		omit := ""
		if name != "" && cp.has(name) {
			omit = name
		}
		if i, ok := byOmit[omit]; ok {
			maskCol[name] = i
			continue
		}
		m, a := cp.mask(omit)
		aggs = append(aggs, "sum("+m+")")
		aggArgs = append(aggArgs, a...)
		byOmit[omit] = len(aggs) - 1
		maskCol[name] = len(aggs) - 1
	}
	baseWhere, baseArgs := cp.base()
	args := append(aggArgs, baseArgs...)
	if pre, preArgs := cp.prefilter(); pre != "" {
		baseWhere += " AND " + pre
		args = append(args, preArgs...)
	}
	// Grouping by stack_top too keeps the GROUP BY on the index order when stacks=expand
	// leaves stack_top unconstrained; the halves are summed by the caller.
	const groupCols = "a.stack_top, a.facet_key, a.model, a.lens, a.iso"
	return "SELECT " + groupCols + ", " + strings.Join(aggs, ", ") + " FROM " + f.from(cp.index("assets_facets")) +
		" WHERE " + baseWhere + " GROUP BY " + groupCols, args, maskCol
}

// dateFacetQuery counts per capture day, streaming on assets_sort_captured.
func (f *Filter) dateFacetQuery(cp *compiled) (string, []any) {
	baseWhere, baseArgs := cp.base()
	m, margs := cp.mask("date")
	return "SELECT a.capture_day, sum(" + m + ") FROM " + f.from(cp.index("assets_sort_captured")) +
		" WHERE " + baseWhere + " GROUP BY a.capture_day", append(margs, baseArgs...)
}

// Facets computes the facet counts for f: each facet with every scope and filter parameter
// applied except its own (date ignores from and to). fields nil means all of FacetNames.
//
// It runs one scan for all facets but date: a GROUP BY over the leading columns of the
// assets_facets covering index (rating … iso) whose aggregates are conditional counts, one per
// distinct "every filter except F" mask, so each facet's own filter is left out without a
// separate scan. The date facet is a second streaming GROUP BY on assets_sort_captured.
func (c *Catalog) Facets(ctx context.Context, f *Filter, fields []string) (Facets, error) {
	if f == nil {
		f = &Filter{}
	}
	if fields == nil {
		fields = FacetNames
	}
	want := map[string]bool{}
	for _, name := range fields {
		if _, ok := facetEnum[name]; !ok && name != "camera" && name != "lens" && name != "date" && name != "iso" {
			return Facets{}, paramErr("fields", "unknown facet %q", name)
		}
		want[name] = true
	}
	out := Facets{Counts: map[string]map[string]int64{}, Lists: map[string][]FacetValue{}}
	gen := c.db.Generation()
	var cp *compiled
	var dates []FacetValue
	setup := func(conn *sqlite.Conn) error {
		var err error
		if cp, err = f.compile(conn); err != nil {
			return err
		}
		out.Total, err = c.total(conn, gen, f, cp)
		return err
	}
	main := func(conn *sqlite.Conn) error {
		q, args, maskCol := f.facetQuery(cp)
		for name, vals := range facetEnum {
			if want[name] {
				m := make(map[string]int64, len(vals))
				for _, v := range vals {
					m[v] = 0
				}
				out.Counts[name] = m
			}
		}
		lists := map[string]map[any]int64{}
		for _, name := range []string{"camera", "lens", "iso"} {
			if want[name] {
				lists[name] = map[any]int64{}
			}
		}
		const n = 5
		rows := conn.Query(q, args...)
		for rows.Next() {
			out.Matched += rows.Int64(n + maskCol[""])
			key := rows.Int64(1)
			for _, kf := range facetKeyFields {
				if !want[kf.name] {
					continue
				}
				if cnt := rows.Int64(n + maskCol[kf.name]); cnt != 0 {
					code := (key >> kf.shift) & (1<<kf.width - 1)
					vals := facetEnum[kf.name]
					if int(code) < len(vals) {
						out.Counts[kf.name][vals[code]] += cnt
					}
				}
			}
			for i, name := range []string{"camera", "lens", "iso"} {
				if !want[name] {
					continue
				}
				if cnt := rows.Int64(n + maskCol[name]); cnt != 0 {
					if name == "iso" {
						lists[name][rows.Int64(2+i)] += cnt
					} else {
						lists[name][rows.Text(2+i)] += cnt
					}
				}
			}
		}
		if err := rows.Err(); err != nil {
			return err
		}
		for name, m := range lists {
			list := make([]FacetValue, 0, len(m))
			for v, cnt := range m {
				list = append(list, FacetValue{Value: v, Count: cnt})
			}
			sort.Slice(list, func(i, j int) bool {
				if name == "iso" {
					return list[i].Value.(int64) < list[j].Value.(int64)
				}
				return list[i].Value.(string) < list[j].Value.(string)
			})
			out.Lists[name] = list
		}
		return nil
	}
	date := func(conn *sqlite.Conn) error {
		if !want["date"] {
			return nil
		}
		{
			q, args := f.dateFacetQuery(cp)
			rows := conn.Query(q, args...)
			defer rows.Close()
			list := []FacetValue{}
			for rows.Next() {
				cnt := rows.Int64(1)
				if cnt == 0 {
					continue
				}
				var v any
				if d := rows.Text(0); d != "" {
					v = d
				}
				list = append(list, FacetValue{Value: v, Count: cnt})
			}
			if err := rows.Err(); err != nil {
				return err
			}
			dates = list
		}
		return nil
	}
	// The date facet scans another index; it runs beside the main scan on the same snapshot.
	err := c.db.ReadConcurrent(ctx, setup, main, date)
	if err == nil && want["date"] {
		out.Lists["date"] = dates
	}
	return out, err
}
