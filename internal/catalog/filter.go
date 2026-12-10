package catalog

import (
	"errors"
	"fmt"
	"net/url"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"
)

// ErrBadFilter is the sentinel of FilterError.
var ErrBadFilter = errors.New("catalog: bad filter")

// FilterError is a filter parameter that breaks the grammar of API.md 3 (400 bad_filter).
// Param names the parameter; Message states the accepted syntax.
type FilterError struct {
	Param   string
	Message string
}

func (e *FilterError) Error() string        { return "catalog: bad filter " + e.Param + ": " + e.Message }
func (e *FilterError) Is(target error) bool { return target == ErrBadFilter }

func badFilter(param, format string, args ...any) error {
	return &FilterError{Param: param, Message: fmt.Sprintf(format, args...)}
}

// Sort keys of the sort parameter.
var SortKeys = []string{"captured_at", "name", "rating", "imported_at"}

// FacetNames are the facet fields of API.md 4.4, in the order the response lists them.
var FacetNames = []string{"rating", "flag", "label", "tier", "kind", "edited", "damaged", "pending", "camera", "lens", "date", "iso"}

// filterParams lists the scope and filter parameters and sort in canonical order (API.md 3.4).
var filterParams = []string{
	"folder", "recursive", "stacks", "trashed",
	"rating", "flag", "label", "tier", "pending", "camera", "lens", "kind", "edited", "damaged",
	"from", "to", "iso", "focal", "aperture", "keyword", "collection", "q", "sort",
}

var listParams = map[string]bool{"flag": true, "label": true, "tier": true, "camera": true, "lens": true, "kind": true, "keyword": true, "collection": true}

// IsFilterParam reports whether name is a scope or filter parameter or sort. The HTTP layer
// rejects other query parameters it does not know itself (after, limit, fields are its own).
func IsFilterParam(name string) bool {
	for _, p := range filterParams {
		if p == name {
			return true
		}
	}
	return false
}

// RatingCond is the rating parameter: Op is "eq", "ge" or "le".
type RatingCond struct {
	Op string
	N  int
}

// Range is an inclusive numeric range; a nil end is open. Values are in thousandths so that
// three fraction digits compare exactly.
type Range struct {
	Min, Max *int64 // thousandths
}

// Sort is the sort parameter.
type Sort struct {
	Key  string // one of SortKeys
	Desc bool
}

// Filter is a parsed filter: scope, filter parameters and sort (API.md 3). The zero value is
// the default filter (whole library, stacks collapsed, not trashed, captured_at ascending).
// A nil list means the parameter is absent; Camera and Lens may contain "" ("no model").
type Filter struct {
	Folder    int64
	Recursive bool
	Expand    bool // stacks=expand
	Trashed   bool

	Rating     *RatingCond
	Flag       []string
	Label      []string
	Tier       []string
	Pending    *bool
	Camera     []string
	Lens       []string
	Kind       []string
	Edited     *bool
	Damaged    *bool
	From       string // YYYY-MM-DD
	To         string
	ISO        *Range
	Focal      *Range
	Aperture   *Range
	Keyword    []int64
	Collection []int64
	Q          string

	Sort Sort
}

// ParseFilter reads the scope and filter parameters and sort from query parameters. Other keys
// are ignored here (the HTTP layer validates them). Every violation is a *FilterError.
func ParseFilter(v url.Values) (*Filter, error) {
	f := &Filter{Sort: Sort{Key: "captured_at"}}
	for _, name := range filterParams {
		vals, ok := v[name]
		if !ok {
			continue
		}
		if !listParams[name] && len(vals) > 1 {
			return nil, badFilter(name, "may appear only once")
		}
		if err := f.set(name, vals); err != nil {
			return nil, err
		}
	}
	if f.From != "" && f.To != "" && f.From > f.To {
		return nil, badFilter("to", "must not be before from")
	}
	return f, nil
}

// ParseFilterString parses the string form (saved filters, export): a query string without a
// leading '?', holding only scope and filter parameters and sort.
func ParseFilterString(s string) (*Filter, error) {
	if strings.HasPrefix(s, "?") {
		return nil, badFilter("query", "must not start with '?'")
	}
	v, err := url.ParseQuery(s)
	if err != nil {
		return nil, badFilter("query", "is not a valid query string: %v", err)
	}
	var unknown []string
	for k := range v {
		if !IsFilterParam(k) {
			unknown = append(unknown, k)
		}
	}
	if len(unknown) > 0 {
		sort.Strings(unknown)
		return nil, badFilter(unknown[0], "is not a filter parameter")
	}
	return ParseFilter(v)
}

var (
	reRating  = regexp.MustCompile(`^(eq|ge|le):([0-5])$`)
	reID      = regexp.MustCompile(`^[1-9][0-9]{0,15}$`)
	reDate    = regexp.MustCompile(`^[0-9]{4}-[0-9]{2}-[0-9]{2}$`)
	reInt     = regexp.MustCompile(`^[0-9]{1,12}$`)
	reDecimal = regexp.MustCompile(`^[0-9]{1,9}(\.[0-9]{1,3})?$`)
)

func parseBool(name, s string) (bool, error) {
	switch s {
	case "1":
		return true, nil
	case "0":
		return false, nil
	}
	return false, badFilter(name, "must be 1 or 0")
}

// splitList splits the values of a list parameter on commas. With escapes (camera, lens) "\,"
// is a literal comma and "\\" a literal backslash, and empty elements are kept; otherwise an
// empty element is an error.
func splitList(name string, vals []string, escapes bool) ([]string, error) {
	var out []string
	for _, v := range vals {
		if !escapes {
			for _, p := range strings.Split(v, ",") {
				if p == "" {
					return nil, badFilter(name, "must be a comma list without empty values")
				}
				out = append(out, p)
			}
			continue
		}
		var cur strings.Builder
		for i := 0; i < len(v); i++ {
			switch ch := v[i]; ch {
			case '\\':
				if i+1 < len(v) && (v[i+1] == ',' || v[i+1] == '\\') {
					cur.WriteByte(v[i+1])
					i++
				} else {
					return nil, badFilter(name, `a backslash must be written \\ and a comma inside a value \,`)
				}
			case ',':
				out = append(out, cur.String())
				cur.Reset()
			default:
				cur.WriteByte(ch)
			}
		}
		out = append(out, cur.String())
	}
	for _, s := range out {
		if !utf8.ValidString(s) {
			return nil, badFilter(name, "must be valid UTF-8")
		}
	}
	return dedupe(out), nil
}

func dedupe(in []string) []string {
	seen := map[string]bool{}
	out := in[:0]
	for _, s := range in {
		if !seen[s] {
			seen[s] = true
			out = append(out, s)
		}
	}
	return out
}

func enumList(name string, vals []string, allowed []string) ([]string, error) {
	items, err := splitList(name, vals, false)
	if err != nil {
		return nil, err
	}
	for _, it := range items {
		if !inList(it, allowed) {
			return nil, badFilter(name, "values must be among %s", strings.Join(allowed, ", "))
		}
	}
	// enum values in table order
	var out []string
	for _, a := range allowed {
		if inList(a, items) {
			out = append(out, a)
		}
	}
	return out, nil
}

func idList(name string, vals []string) ([]int64, error) {
	items, err := splitList(name, vals, false)
	if err != nil {
		return nil, err
	}
	var out []int64
	for _, it := range items {
		if !reID.MatchString(it) {
			return nil, badFilter(name, "must be a comma list of ids")
		}
		n, _ := strconv.ParseInt(it, 10, 64)
		out = append(out, n)
	}
	return uniqueInt64(out), nil
}

// parseRange parses MIN..MAX, MIN.., ..MAX or N (= N..N). Integers only when ints is set,
// otherwise decimals with at most 3 fraction digits. Negative numbers, ".." alone and MIN > MAX
// are errors.
func parseRange(name, s string, ints bool) (*Range, error) {
	syntax := "must be MIN..MAX, MIN.., ..MAX or N with non-negative numbers"
	if ints {
		syntax += " (integers)"
	} else {
		syntax += " (at most 3 decimals)"
	}
	num := func(t string) (*int64, error) {
		if t == "" {
			return nil, nil
		}
		re := reDecimal
		if ints {
			re = reInt
		}
		if !re.MatchString(t) {
			return nil, badFilter(name, "%s", syntax)
		}
		whole, frac, _ := strings.Cut(t, ".")
		w, _ := strconv.ParseInt(whole, 10, 64)
		frac = (frac + "000")[:3]
		fr, _ := strconv.ParseInt(frac, 10, 64)
		v := w*1000 + fr
		return &v, nil
	}
	var r Range
	var err error
	if lo, hi, ok := strings.Cut(s, ".."); ok {
		if lo == "" && hi == "" {
			return nil, badFilter(name, "%s", syntax)
		}
		if r.Min, err = num(lo); err != nil {
			return nil, err
		}
		if r.Max, err = num(hi); err != nil {
			return nil, err
		}
	} else {
		if s == "" {
			return nil, badFilter(name, "%s", syntax)
		}
		if r.Min, err = num(s); err != nil {
			return nil, err
		}
		r.Max = r.Min
	}
	if r.Min != nil && r.Max != nil && *r.Min > *r.Max {
		return nil, badFilter(name, "MIN must not be greater than MAX")
	}
	return &r, nil
}

func parseDate(name, s string) (string, error) {
	if !reDate.MatchString(s) {
		return "", badFilter(name, "must be a date YYYY-MM-DD")
	}
	if _, err := time.Parse("2006-01-02", s); err != nil {
		return "", badFilter(name, "must be a real calendar date YYYY-MM-DD")
	}
	return s, nil
}

func (f *Filter) set(name string, vals []string) error {
	single := ""
	if len(vals) > 0 {
		single = vals[0]
	}
	if !listParams[name] && name != "q" && single == "" {
		return badFilter(name, "must not be empty")
	}
	var err error
	switch name {
	case "folder":
		if !reID.MatchString(single) {
			return badFilter(name, "must be a folder id")
		}
		f.Folder, _ = strconv.ParseInt(single, 10, 64)
	case "recursive":
		f.Recursive, err = parseBool(name, single)
	case "stacks":
		switch single {
		case "collapse":
			f.Expand = false
		case "expand":
			f.Expand = true
		default:
			return badFilter(name, "must be collapse or expand")
		}
	case "trashed":
		f.Trashed, err = parseBool(name, single)
	case "rating":
		m := reRating.FindStringSubmatch(single)
		if m == nil {
			return badFilter(name, "must be eq:N, ge:N or le:N with N from 0 to 5")
		}
		n, _ := strconv.Atoi(m[2])
		f.Rating = &RatingCond{Op: m[1], N: n}
	case "flag":
		f.Flag, err = enumList(name, vals, Flags)
	case "label":
		f.Label, err = enumList(name, vals, Labels)
	case "tier":
		f.Tier, err = enumList(name, vals, Tiers)
	case "kind":
		f.Kind, err = enumList(name, vals, Kinds)
	case "pending", "edited", "damaged":
		var b bool
		if b, err = parseBool(name, single); err == nil {
			switch name {
			case "pending":
				f.Pending = &b
			case "edited":
				f.Edited = &b
			default:
				f.Damaged = &b
			}
		}
	case "camera", "lens":
		var l []string
		if l, err = splitList(name, vals, true); err == nil {
			sort.Strings(l) // strings in byte order
			if name == "camera" {
				f.Camera = l
			} else {
				f.Lens = l
			}
		}
	case "from":
		f.From, err = parseDate(name, single)
	case "to":
		f.To, err = parseDate(name, single)
	case "iso":
		f.ISO, err = parseRange(name, single, true)
	case "focal":
		f.Focal, err = parseRange(name, single, false)
	case "aperture":
		f.Aperture, err = parseRange(name, single, false)
	case "keyword":
		f.Keyword, err = idList(name, vals)
	case "collection":
		f.Collection, err = idList(name, vals)
	case "q":
		q := strings.TrimSpace(single)
		if !utf8.ValidString(q) {
			return badFilter(name, "must be valid UTF-8")
		}
		if utf8.RuneCountInString(q) > 200 {
			return badFilter(name, "must be at most 200 characters")
		}
		f.Q = q
	case "sort":
		key, dir, hasDir := strings.Cut(single, ":")
		if !inList(key, SortKeys) || (hasDir && dir != "asc" && dir != "desc") {
			return badFilter(name, "must be captured_at, name, rating or imported_at, optionally followed by :asc or :desc")
		}
		f.Sort = Sort{Key: key, Desc: dir == "desc"}
	}
	return err
}

// Canonical is canonical(query) of API.md 3.4.
func (f *Filter) Canonical() string {
	var parts []string
	add := func(k, v string) { parts = append(parts, k+"="+queryEscape(v)) }
	b := func(v bool) string {
		if v {
			return "1"
		}
		return "0"
	}
	if f.Folder != 0 {
		add("folder", strconv.FormatInt(f.Folder, 10))
		if f.Recursive {
			add("recursive", "1")
		}
	}
	if f.Expand {
		add("stacks", "expand")
	}
	if f.Trashed {
		add("trashed", "1")
	}
	if f.Rating != nil {
		add("rating", fmt.Sprintf("%s:%d", f.Rating.Op, f.Rating.N))
	}
	if f.Flag != nil {
		add("flag", strings.Join(f.Flag, ","))
	}
	if f.Label != nil {
		add("label", strings.Join(f.Label, ","))
	}
	if f.Tier != nil {
		add("tier", strings.Join(f.Tier, ","))
	}
	if f.Pending != nil {
		add("pending", b(*f.Pending))
	}
	esc := strings.NewReplacer(`\`, `\\`, `,`, `\,`)
	escList := func(l []string) string {
		out := make([]string, len(l))
		for i, s := range l {
			out[i] = esc.Replace(s)
		}
		return strings.Join(out, ",")
	}
	if f.Camera != nil {
		add("camera", escList(f.Camera))
	}
	if f.Lens != nil {
		add("lens", escList(f.Lens))
	}
	if f.Kind != nil {
		add("kind", strings.Join(f.Kind, ","))
	}
	if f.Edited != nil {
		add("edited", b(*f.Edited))
	}
	if f.Damaged != nil {
		add("damaged", b(*f.Damaged))
	}
	if f.From != "" {
		add("from", f.From)
	}
	if f.To != "" {
		add("to", f.To)
	}
	if f.ISO != nil {
		add("iso", f.ISO.String())
	}
	if f.Focal != nil {
		add("focal", f.Focal.String())
	}
	if f.Aperture != nil {
		add("aperture", f.Aperture.String())
	}
	ids := func(l []int64) string {
		s := make([]string, len(l))
		for i, v := range l {
			s[i] = strconv.FormatInt(v, 10)
		}
		return strings.Join(s, ",")
	}
	if f.Keyword != nil {
		add("keyword", ids(f.Keyword))
	}
	if f.Collection != nil {
		add("collection", ids(f.Collection))
	}
	if f.Q != "" {
		add("q", f.Q)
	}
	dir := "asc"
	if f.Sort.Desc {
		dir = "desc"
	}
	key := f.Sort.Key
	if key == "" {
		key = "captured_at"
	}
	if key != "captured_at" || dir != "asc" {
		add("sort", key+":"+dir)
	}
	return strings.Join(parts, "&")
}

// canonicalUnescaped are the characters that url.QueryEscape encodes but canonical(query) keeps
// literal (API.md 3.4): ':' (rating=ge:3, sort=name:desc) and ',' (list separators). Both are
// legal in a query string, and every form decoder reads them the same either way.
var canonicalUnescaped = strings.NewReplacer("%3A", ":", "%2C", ",")

// queryEscape is application/x-www-form-urlencoded (url.QueryEscape: space as '+', everything
// but A-Z a-z 0-9 - _ . ~ percent-encoded) with ':' and ',' left literal.
func queryEscape(v string) string { return canonicalUnescaped.Replace(url.QueryEscape(v)) }

func thousandths(v int64) string {
	s := strconv.FormatInt(v/1000, 10)
	if fr := v % 1000; fr != 0 {
		s += strings.TrimRight(fmt.Sprintf(".%03d", fr), "0")
	}
	return s
}

// String is the canonical text of a range: "N" when both ends are equal, else MIN..MAX with an
// open end left empty.
func (r *Range) String() string {
	if r.Min != nil && r.Max != nil && *r.Min == *r.Max {
		return thousandths(*r.Min)
	}
	var lo, hi string
	if r.Min != nil {
		lo = thousandths(*r.Min)
	}
	if r.Max != nil {
		hi = thousandths(*r.Max)
	}
	return lo + ".." + hi
}
