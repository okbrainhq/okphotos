package catalog_test

import (
	"context"
	"errors"
	"fmt"
	"math/rand/v2"
	"net/url"
	"reflect"
	"sort"
	"strings"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
)

func mustParse(t testing.TB, q string) *catalog.Filter {
	t.Helper()
	v, err := url.ParseQuery(q)
	if err != nil {
		t.Fatal(err)
	}
	f, err := catalog.ParseFilter(v)
	if err != nil {
		t.Fatalf("%q: %v", q, err)
	}
	return f
}

// Every parameter of API.md 3.2 and 3.3 with valid values, and the canonical form (3.4).
func TestParseFilterCanonical(t *testing.T) {
	cases := []struct{ in, want string }{
		{"", ""},
		{"sort=captured_at", ""},
		{"sort=captured_at:asc", ""},
		{"sort=captured_at:desc", "sort=captured_at%3Adesc"},
		{"sort=name", "sort=name%3Aasc"},
		{"sort=rating:desc", "sort=rating%3Adesc"},
		{"sort=imported_at:asc", "sort=imported_at%3Aasc"},
		{"folder=17", "folder=17"},
		{"folder=17&recursive=1", "folder=17&recursive=1"},
		{"folder=17&recursive=0", "folder=17"},
		{"recursive=1", ""}, // ignored without folder
		{"stacks=collapse", ""},
		{"stacks=expand", "stacks=expand"},
		{"trashed=0", ""},
		{"trashed=1", "trashed=1"},
		{"rating=eq:0", "rating=eq%3A0"},
		{"rating=ge:3", "rating=ge%3A3"},
		{"rating=le:5", "rating=le%3A5"},
		{"flag=none,pick", "flag=pick%2Cnone"},
		{"flag=reject&flag=pick&flag=pick", "flag=pick%2Creject"},
		{"label=purple,red,none", "label=none%2Cred%2Cpurple"},
		{"label=yellow&label=green,blue", "label=yellow%2Cgreen%2Cblue"},
		{"tier=inbox,working", "tier=working%2Cinbox"},
		{"tier=picked", "tier=picked"},
		{"pending=1", "pending=1"},
		{"pending=0", "pending=0"},
		{"camera=NL-7C2", "camera=NL-7C2"},
		{"camera=", "camera="},
		{"camera=B,A,,A", "camera=%2CA%2CB"},
		{`camera=A\,B&camera=C\\D`, `camera=A%5C%2CB%2CC%5C%5CD`},
		{"lens=FIXED 28/1.7", "lens=FIXED+28%2F1.7"},
		{"lens=", "lens="},
		{"kind=video,raw", "kind=raw%2Cvideo"},
		{"edited=1", "edited=1"},
		{"edited=0", "edited=0"},
		{"damaged=1", "damaged=1"},
		{"from=2026-08-01", "from=2026-08-01"},
		{"to=2026-08-31", "to=2026-08-31"},
		{"from=2026-08-01&to=2026-08-01", "from=2026-08-01&to=2026-08-01"},
		{"from=2024-02-29", "from=2024-02-29"},
		{"iso=1600..", "iso=1600.."},
		{"iso=..800", "iso=..800"},
		{"iso=100..400", "iso=100..400"},
		{"iso=200", "iso=200"},
		{"iso=200..200", "iso=200"},
		{"focal=24.5..70", "focal=24.5..70"},
		{"focal=28.000", "focal=28"},
		{"aperture=1.400..2.8", "aperture=1.4..2.8"},
		{"aperture=..1.125", "aperture=..1.125"},
		{"keyword=3,1,3", "keyword=1%2C3"},
		{"keyword=2&keyword=1", "keyword=1%2C2"},
		{"collection=9", "collection=9"},
		{"q=  harbour  ", "q=harbour"},
		{"q=", ""},
		{"q=%20%20", ""},
		{"q=50%25_off", "q=50%25_off"},
		// parameters in canonical order whatever the input order
		{"sort=name:desc&q=x&iso=100&rating=ge:1&folder=2&trashed=1&stacks=expand&recursive=1",
			"folder=2&recursive=1&stacks=expand&trashed=1&rating=ge%3A1&iso=100&q=x&sort=name%3Adesc"},
		// other keys are ignored by ParseFilter (the HTTP layer checks them)
		{"limit=5&after=abc&fields=rating", ""},
	}
	for _, c := range cases {
		f := mustParse(t, c.in)
		if got := f.Canonical(); got != c.want {
			t.Errorf("canonical(%q) = %q, want %q", c.in, got, c.want)
		}
		// canonical form is a fixed point
		g, err := catalog.ParseFilterString(f.Canonical())
		if err != nil {
			t.Errorf("reparse %q: %v", f.Canonical(), err)
			continue
		}
		if g.Canonical() != f.Canonical() {
			t.Errorf("canonical not stable: %q → %q", f.Canonical(), g.Canonical())
		}
		if !reflect.DeepEqual(normalise(f), normalise(g)) {
			t.Errorf("reparse of %q differs: %+v vs %+v", c.in, f, g)
		}
	}
	// typed values
	f := mustParse(t, `camera=A\,B,,C&focal=24.5..&iso=..800&rating=le:2&pending=0`)
	if !reflect.DeepEqual(f.Camera, []string{"", `A,B`, "C"}) {
		t.Errorf("camera = %q", f.Camera)
	}
	if *f.Focal.Min != 24500 || f.Focal.Max != nil || f.ISO.Min != nil || *f.ISO.Max != 800000 {
		t.Errorf("ranges %+v %+v", f.Focal, f.ISO)
	}
	if f.Rating.Op != "le" || f.Rating.N != 2 || *f.Pending {
		t.Errorf("rating %+v pending %v", f.Rating, *f.Pending)
	}
}

// normalise drops the differences that canonical() erases (recursive without folder).
func normalise(f *catalog.Filter) catalog.Filter {
	g := *f
	if g.Folder == 0 {
		g.Recursive = false
	}
	if g.Sort.Key == "" {
		g.Sort.Key = "captured_at"
	}
	return g
}

// Every invalid value is a *FilterError naming the parameter; nothing is applied.
func TestParseFilterInvalid(t *testing.T) {
	cases := []struct{ in, param string }{
		{"folder=", "folder"}, {"folder=0", "folder"}, {"folder=-1", "folder"}, {"folder=abc", "folder"}, {"folder=1&folder=2", "folder"},
		{"recursive=2", "recursive"}, {"recursive=", "recursive"}, {"recursive=true", "recursive"},
		{"stacks=all", "stacks"}, {"stacks=", "stacks"}, {"stacks=Expand", "stacks"},
		{"trashed=yes", "trashed"}, {"trashed=1&trashed=0", "trashed"},
		{"rating=3", "rating"}, {"rating=ge:6", "rating"}, {"rating=gt:3", "rating"}, {"rating=ge:-1", "rating"}, {"rating=", "rating"},
		{"rating=ge:1&rating=le:3", "rating"}, {"rating=EQ:1", "rating"},
		{"flag=", "flag"}, {"flag=picked", "flag"}, {"flag=pick,", "flag"}, {"flag=Pick", "flag"}, {"flag=pick,,none", "flag"},
		{"label=orange", "label"}, {"label=", "label"},
		{"tier=backup", "tier"}, {"tier=", "tier"},
		{"pending=2", "pending"}, {"pending=", "pending"},
		{`camera=a\b`, "camera"}, {`camera=trailing\`, "camera"}, {`lens=x\y`, "lens"},
		{"kind=tiff", "kind"}, {"kind=", "kind"},
		{"edited=yes", "edited"}, {"damaged=", "damaged"},
		{"from=2026-13-01", "from"}, {"from=2026-02-30", "from"}, {"from=2026-2-3", "from"}, {"from=26-02-03", "from"}, {"from=", "from"},
		{"to=2026-08-32", "to"}, {"to=yesterday", "to"},
		{"from=2026-08-02&to=2026-08-01", "to"},
		{"iso=..", "iso"}, {"iso=", "iso"}, {"iso=-100", "iso"}, {"iso=1.5", "iso"}, {"iso=800..100", "iso"}, {"iso=abc", "iso"}, {"iso=1..2..3", "iso"},
		{"focal=1.2345", "focal"}, {"focal=..", "focal"}, {"focal=-1..5", "focal"}, {"focal=5..1", "focal"}, {"focal=1,5", "focal"},
		{"aperture=f2.8", "aperture"}, {"aperture=2..1", "aperture"},
		{"keyword=", "keyword"}, {"keyword=a", "keyword"}, {"keyword=0", "keyword"}, {"keyword=1,", "keyword"},
		{"collection=-2", "collection"}, {"collection=", "collection"},
		{"q=" + strings.Repeat("x", 201), "q"}, {"q=a&q=b", "q"},
		{"sort=size", "sort"}, {"sort=name:up", "sort"}, {"sort=", "sort"}, {"sort=name&sort=rating", "sort"}, {"sort=Name", "sort"},
	}
	for _, c := range cases {
		v, err := url.ParseQuery(c.in)
		if err != nil {
			t.Fatal(err)
		}
		_, err = catalog.ParseFilter(v)
		var fe *catalog.FilterError
		if !errors.As(err, &fe) || !errors.Is(err, catalog.ErrBadFilter) {
			t.Errorf("%q: err = %v, want FilterError", c.in, err)
			continue
		}
		if fe.Param != c.param || fe.Message == "" {
			t.Errorf("%q: param %q (%s), want %q", c.in, fe.Param, fe.Message, c.param)
		}
	}
	// 200 characters is the limit after trimming
	if _, err := catalog.ParseFilter(url.Values{"q": {"  " + strings.Repeat("é", 200) + " "}}); err != nil {
		t.Errorf("200-character q refused: %v", err)
	}
	// the string form refuses '?' and unknown or paging keys
	for _, c := range []struct{ in, param string }{
		{"?rating=ge:1", "query"}, {"rating=ge:1&limit=5", "limit"}, {"after=x", "after"}, {"fields=rating", "fields"},
		{"Rating=ge:1", "Rating"}, {"rating=ge:1;flag=pick", "query"}, {"q=%zz", "query"},
	} {
		_, err := catalog.ParseFilterString(c.in)
		var fe *catalog.FilterError
		if !errors.As(err, &fe) || fe.Param != c.param {
			t.Errorf("ParseFilterString(%q) = %v, want param %q", c.in, err, c.param)
		}
	}
}

// Unknown ids are bad filters at query time, for every query entry point.
func TestFilterUnknownIDs(t *testing.T) {
	c, _ := catalogtest.New(t, catalogtest.Options{Assets: 300, Seed: 3})
	ctx := context.Background()
	for _, q := range []string{"folder=99999", "keyword=99999", "keyword=1,99999", "collection=99999", "folder=99999&recursive=1"} {
		f := mustParse(t, q)
		param := strings.SplitN(q, "=", 2)[0]
		_, err1 := c.ListAssets(ctx, f, "", 10)
		_, err2 := c.AssetIDs(ctx, f)
		_, err3 := c.Facets(ctx, f, nil)
		_, err4 := c.SaveFilter(ctx, 0, "x "+q, q)
		for i, err := range []error{err1, err2, err3, err4} {
			var fe *catalog.FilterError
			if !errors.As(err, &fe) || fe.Param != param {
				t.Errorf("%s (call %d): err = %v, want bad filter %q", q, i, err, param)
			}
		}
	}
}

// randomFilter draws a filter from the whole grammar.
func randomFilter(rng *rand.Rand, info catalogtest.Info, folders []int64) string {
	v := url.Values{}
	p := func(n int) bool { return rng.IntN(100) < n }
	subset := func(all []string) []string {
		var out []string
		for _, x := range all {
			if p(40) {
				out = append(out, x)
			}
		}
		if len(out) == 0 {
			out = append(out, all[rng.IntN(len(all))])
		}
		return out
	}
	if p(25) {
		v.Set("folder", fmt.Sprint(folders[rng.IntN(len(folders))]))
		if p(50) {
			v.Set("recursive", "1")
		}
	}
	if p(20) {
		v.Set("stacks", "expand")
	}
	if p(8) {
		v.Set("trashed", "1")
	}
	if p(25) {
		v.Set("rating", fmt.Sprintf("%s:%d", []string{"eq", "ge", "le"}[rng.IntN(3)], rng.IntN(6)))
	}
	if p(20) {
		v.Set("flag", strings.Join(subset(catalog.Flags), ","))
	}
	if p(15) {
		v.Set("label", strings.Join(subset(catalog.Labels), ","))
	}
	if p(15) {
		v.Set("tier", strings.Join(subset(catalog.Tiers), ","))
	}
	if p(12) {
		v.Set("pending", fmt.Sprint(rng.IntN(2)))
	}
	if p(15) {
		v["camera"] = subset(append(info.Models, ""))
	}
	if p(12) {
		v["lens"] = subset(info.Lenses)
	}
	if p(15) {
		v.Set("kind", strings.Join(subset(catalog.Kinds), ","))
	}
	if p(10) {
		v.Set("edited", fmt.Sprint(rng.IntN(2)))
	}
	if p(10) {
		v.Set("damaged", fmt.Sprint(rng.IntN(2)))
	}
	if p(15) {
		y := 2016 + rng.IntN(11)
		v.Set("from", fmt.Sprintf("%d-%02d-%02d", y, 1+rng.IntN(12), 1+rng.IntN(28)))
		if p(60) {
			v.Set("to", fmt.Sprintf("%d-%02d-%02d", y+rng.IntN(3), 1+rng.IntN(12), 1+rng.IntN(28)))
			if v.Get("to") < v.Get("from") {
				v.Set("from", v.Get("to"))
			}
		}
	} else if p(5) {
		v.Set("to", fmt.Sprintf("%d-12-31", 2016+rng.IntN(11)))
	}
	if p(12) {
		isos := []string{"100", "400", "800", "1600", "3200"}
		lo, hi := isos[rng.IntN(5)], isos[rng.IntN(5)]
		if len(lo) > len(hi) || (len(lo) == len(hi) && lo > hi) {
			lo, hi = hi, lo
		}
		v.Set("iso", []string{lo + "..", ".." + hi, lo + ".." + hi, lo}[rng.IntN(4)])
	}
	if p(10) {
		v.Set("focal", []string{"24..70", "50..", "..35", "28", "12.5..56.7"}[rng.IntN(5)])
	}
	if p(10) {
		v.Set("aperture", []string{"..2", "2.8..5.6", "1.7", "4.5.."}[rng.IntN(4)])
	}
	if p(10) {
		k := []string{fmt.Sprint(info.Keywords[rng.IntN(len(info.Keywords))])}
		if p(50) {
			k = append(k, fmt.Sprint(info.Keywords[rng.IntN(len(info.Keywords))]))
		}
		v.Set("keyword", strings.Join(k, ","))
	}
	if p(8) {
		v.Set("collection", fmt.Sprint(info.Collections[rng.IntN(len(info.Collections))]))
	}
	if p(10) {
		v.Set("q", []string{"00", "harbour", "NL7_0", ".jpg", "DAY2", "2019", "Q1_01", "zz"}[rng.IntN(8)])
	}
	if p(60) {
		s := catalog.SortKeys[rng.IntN(4)]
		if p(70) {
			s += []string{":asc", ":desc"}[rng.IntN(2)]
		}
		v.Set("sort", s)
	}
	return v.Encode()
}

func folderIDs(t testing.TB, c *catalog.Catalog) []int64 {
	t.Helper()
	fs, _, err := c.Folders(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	var ids []int64
	for _, f := range fs {
		ids = append(ids, f.ID)
	}
	return ids
}

// The compiler, the pages and the facets agree with the brute-force oracle on random filters
// drawn from the whole grammar (AND across fields, OR within a field, every parameter).
func TestFilterMatchesOracle(t *testing.T) {
	c, info := catalogtest.New(t, catalogtest.Options{Assets: 6000, Seed: 11})
	o := loadOracle(t, c)
	folders := folderIDs(t, c)
	ctx := context.Background()
	rng := rand.New(rand.NewPCG(5, 6))
	n := 400
	if testing.Short() {
		n = 80
	}
	nonEmpty := 0
	for i := 0; i < n; i++ {
		q := randomFilter(rng, info, folders)
		f := mustParse(t, q)
		want, total := o.ids(f)
		if len(want) > 0 {
			nonEmpty++
		}
		got, err := c.AssetIDs(ctx, f)
		if err != nil {
			t.Fatalf("%s: %v", q, err)
		}
		if !reflect.DeepEqual(got.IDs, want) && !(len(got.IDs) == 0 && len(want) == 0) {
			t.Fatalf("%s: AssetIDs gave %d ids, oracle %d\n got %v\nwant %v", q, len(got.IDs), len(want), head(got.IDs), head(want))
		}
		if got.Matched != int64(len(want)) || got.Total != int64(total) {
			t.Fatalf("%s: matched/total %d/%d, oracle %d/%d", q, got.Matched, got.Total, len(want), total)
		}
		// pages
		limit := 1 + rng.IntN(300)
		var paged []int64
		after := ""
		for pages := 0; ; pages++ {
			p, err := c.ListAssets(ctx, f, after, limit)
			if err != nil {
				t.Fatalf("%s page %d: %v", q, pages, err)
			}
			if pages == 0 {
				if !p.Counted || p.Matched != int64(len(want)) || p.Total != int64(total) {
					t.Fatalf("%s: first page matched/total %d/%d, oracle %d/%d", q, p.Matched, p.Total, len(want), total)
				}
			} else if p.Counted {
				t.Fatalf("%s: later page carries counts", q)
			}
			if p.Query != f.Canonical() {
				t.Fatalf("%s: page query %q", q, p.Query)
			}
			if len(p.Items) > limit || (p.Next != "" && len(p.Items) != limit) {
				t.Fatalf("%s: page of %d with limit %d, next %q", q, len(p.Items), limit, p.Next)
			}
			for _, a := range p.Items {
				paged = append(paged, a.ID)
			}
			if p.Next == "" {
				break
			}
			after = p.Next
		}
		if !reflect.DeepEqual(paged, want) && !(len(paged) == 0 && len(want) == 0) {
			t.Fatalf("%s (limit %d): pages gave %d ids, oracle %d", q, limit, len(paged), len(want))
		}
		// facets
		fc, err := c.Facets(ctx, f, nil)
		if err != nil {
			t.Fatalf("%s: facets: %v", q, err)
		}
		if fc.Matched != int64(len(want)) || fc.Total != int64(total) {
			t.Fatalf("%s: facets matched/total %d/%d, oracle %d/%d", q, fc.Matched, fc.Total, len(want), total)
		}
		wc, wl := o.facets(f)
		if !reflect.DeepEqual(fc.Counts, wc) {
			t.Fatalf("%s: facet counts\n got %v\nwant %v", q, fc.Counts, wc)
		}
		for name, m := range wl {
			got := fc.Lists[name]
			var keys []any
			for k := range m {
				keys = append(keys, k)
			}
			if len(got) != len(m) {
				t.Fatalf("%s: facet %s has %d values, oracle %d: %v vs %v", q, name, len(got), len(m), got, m)
			}
			for i, fv := range got {
				if m[fv.Value] != fv.Count || fv.Count == 0 {
					t.Fatalf("%s: facet %s value %v = %d, oracle %d", q, name, fv.Value, fv.Count, m[fv.Value])
				}
				if i > 0 && !facetLess(got[i-1].Value, fv.Value) {
					t.Fatalf("%s: facet %s not in ascending order: %v", q, name, got)
				}
			}
			_ = keys
		}
	}
	if nonEmpty < n/3 {
		t.Errorf("only %d of %d random filters matched anything; the generator is too strict", nonEmpty, n)
	}
}

func facetLess(a, b any) bool {
	switch x := a.(type) {
	case nil:
		return b != nil
	case string:
		y, ok := b.(string)
		return ok && x < y
	case int64:
		y, ok := b.(int64)
		return ok && x < y
	}
	return false
}

func head(ids []int64) []int64 {
	if len(ids) > 12 {
		return ids[:12]
	}
	return ids
}

// A facet ignores its own parameter and only that one.
func TestFacetIgnoresOwnParameter(t *testing.T) {
	c, _ := catalogtest.New(t, catalogtest.Options{Assets: 2000, Seed: 4})
	ctx := context.Background()
	all, err := c.Facets(ctx, mustParse(t, ""), nil)
	if err != nil {
		t.Fatal(err)
	}
	picked, err := c.Facets(ctx, mustParse(t, "flag=pick"), nil)
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(all.Counts["flag"], picked.Counts["flag"]) {
		t.Errorf("flag facet changed under flag=pick: %v vs %v", all.Counts["flag"], picked.Counts["flag"])
	}
	if picked.Counts["rating"]["0"] >= all.Counts["rating"]["0"] || picked.Matched != picked.Counts["flag"]["pick"] {
		t.Errorf("other facets must follow the flag filter: %v / matched %d", picked.Counts["rating"], picked.Matched)
	}
	dated, err := c.Facets(ctx, mustParse(t, "from=2018-01-01&to=2018-12-31"), []string{"date", "rating"})
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(dated.Lists["date"], all.Lists["date"]) {
		t.Error("date facet changed under from/to")
	}
	if len(dated.Counts) != 1 || len(dated.Lists) != 1 {
		t.Errorf("fields not honoured: %v %v", dated.Counts, dated.Lists)
	}
	if _, err := c.Facets(ctx, nil, []string{"size"}); !errors.Is(err, catalog.ErrInvalid) {
		t.Errorf("unknown facet: %v", err)
	}
	// unknown capture time is a null value listed first
	if all.Lists["date"][0].Value != nil {
		t.Errorf("first date value %v, want nil", all.Lists["date"][0].Value)
	}
}

// q is a case-insensitive substring of the name or the folder path; % and _ are literal.
func TestFilterQ(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	mk := func(path string, names ...string) {
		var f catalog.Folder
		if err := c.Update(ctx, func(tx *catalog.Tx) error {
			var err error
			f, err = tx.EnsureFolderPath(path)
			return err
		}); err != nil {
			t.Fatal(err)
		}
		for _, n := range names {
			insertAsset(t, c, f.ID, n)
		}
	}
	mk("2026/Ärger Straße", "IMG_0001.JPG", "50%_off.jpg", "plain.jpg")
	mk("2026/Kelvin", "x100.jpg", "ÉTÉ.JPG")
	cases := map[string][]string{
		"img_0001": {"IMG_0001.JPG"},
		"50%_":     {"50%_off.jpg"},
		"%":        {"50%_off.jpg"},
		"_":        {"IMG_0001.JPG", "50%_off.jpg"},
		"ärger":    {"IMG_0001.JPG", "50%_off.jpg", "plain.jpg"},
		"STRASSE":  {}, // simple folding only: ß does not become ss
		"straße":   {"IMG_0001.JPG", "50%_off.jpg", "plain.jpg"},
		"été":      {"ÉTÉ.JPG"},
		"Kelv":     {"x100.jpg", "ÉTÉ.JPG"}, // Kelvin sign folds to k
		"2026/k":   {"x100.jpg", "ÉTÉ.JPG"},
		"nothing":  {},
	}
	for q, want := range cases {
		p, err := c.ListAssets(ctx, mustParse(t, "sort=name&q="+url.QueryEscape(q)), "", 100)
		if err != nil {
			t.Fatal(err)
		}
		var got []string
		for _, a := range p.Items {
			got = append(got, a.Name)
		}
		sort.Strings(got)
		sort.Strings(want)
		if strings.Join(got, "|") != strings.Join(want, "|") {
			t.Errorf("q=%q: got %v, want %v", q, got, want)
		}
	}
}
