package catalog_test

import (
	"context"
	"errors"
	"reflect"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
)

// Keyset pagination is total and stable under every sort and direction: the pages
// concatenate to exactly the oracle's order, with ties (equal keys) broken by id, and a page
// fetched with a cursor is unaffected by writes made after the cursor was issued to rows the
// cursor has already passed.
func TestKeysetPaginationEverySort(t *testing.T) {
	c, _ := catalogtest.New(t, catalogtest.Options{Assets: 3000, Seed: 21})
	o := loadOracle(t, c)
	ctx := context.Background()
	folders := folderIDs(t, c)
	for _, key := range catalog.SortKeys {
		for _, dir := range []string{"asc", "desc"} {
			for _, scope := range []string{"", "folder=" + fmtInt(folders[3]), "folder=" + fmtInt(folders[0]) + "&recursive=1", "stacks=expand", "flag=pick"} {
				q := "sort=" + key + ":" + dir
				if scope != "" {
					q = scope + "&" + q
				}
				f := mustParse(t, q)
				want, _ := o.ids(f)
				for _, limit := range []int{1, 7, 200} {
					if limit == 1 && len(want) > 400 {
						continue
					}
					var got []int64
					after := ""
					for {
						p, err := c.ListAssets(ctx, f, after, limit)
						if err != nil {
							t.Fatalf("%s: %v", q, err)
						}
						for _, a := range p.Items {
							got = append(got, a.ID)
						}
						if p.Next == "" {
							break
						}
						after = p.Next
					}
					if !reflect.DeepEqual(got, want) && !(len(got) == 0 && len(want) == 0) {
						t.Fatalf("%s limit %d: %d ids, want %d; first %v vs %v", q, limit, len(got), len(want), head(got), head(want))
					}
				}
				ids, err := c.AssetIDs(ctx, f)
				if err != nil || !reflect.DeepEqual(ids.IDs, want) && len(want) > 0 {
					t.Fatalf("%s: AssetIDs differ (%v)", q, err)
				}
			}
		}
	}
}

// Ties: many assets with the same key (unknown capture time, same rating, same name in
// different folders) page by id.
func TestKeysetTiesAndStability(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	var ids []int64
	for i := 0; i < 5; i++ {
		f := folder(t, c, "f"+fmtInt(int64(i)))
		for j := 0; j < 6; j++ {
			// equal names across folders, equal under NOCASE, and equal capture times
			name := []string{"same.jpg", "a.jpg", "b.jpg", "c.jpg", "d.jpg", "e.jpg"}[j]
			if i%2 == 1 && j == 0 {
				name = "SAME.JPG"
			}
			ids = append(ids, insertAsset(t, c, f.ID, name, func(n *catalog.NewAsset) {
				if j%2 == 0 {
					n.CapturedAt = ""
				}
			}))
		}
	}
	for _, q := range []string{"sort=captured_at", "sort=captured_at:desc", "sort=name", "sort=name:desc", "sort=rating", "sort=rating:desc", "sort=imported_at:desc"} {
		f := mustParse(t, q)
		all, err := c.AssetIDs(ctx, f)
		if err != nil {
			t.Fatal(err)
		}
		var got []int64
		after := ""
		for {
			p, err := c.ListAssets(ctx, f, after, 4)
			if err != nil {
				t.Fatal(err)
			}
			for _, a := range p.Items {
				got = append(got, a.ID)
			}
			if p.Next == "" {
				break
			}
			// a write to an earlier row does not disturb the next page
			if _, err := c.SetMarks(ctx, []int64{p.Items[0].ID}, catalog.MarksChange{Label: sp("red")}, false); err != nil {
				t.Fatal(err)
			}
			after = p.Next
		}
		if !reflect.DeepEqual(got, all.IDs) || len(got) != len(ids) {
			t.Fatalf("%s: pages %v, ids %v", q, got, all.IDs)
		}
	}
	// nulls first in asc, last in desc
	asc, _ := c.ListAssets(ctx, mustParse(t, "sort=captured_at"), "", 1000)
	desc, _ := c.ListAssets(ctx, mustParse(t, "sort=captured_at:desc"), "", 1000)
	if asc.Items[0].CapturedAt != "" || desc.Items[len(desc.Items)-1].CapturedAt != "" || desc.Items[0].CapturedAt == "" {
		t.Fatal("unknown capture time must order first in asc and last in desc")
	}
}

func TestCursorAndLimitErrors(t *testing.T) {
	c, _ := catalogtest.New(t, catalogtest.Options{Assets: 500, Seed: 2})
	ctx := context.Background()
	f := mustParse(t, "sort=name")
	p, err := c.ListAssets(ctx, f, "", 10)
	if err != nil || p.Next == "" {
		t.Fatal(err)
	}
	for _, bad := range []struct {
		q, after string
	}{
		{"sort=name:desc", p.Next},      // another sort
		{"sort=name&flag=pick", p.Next}, // another filter
		{"sort=name", "not-base64!"},
		{"sort=name", "eyJrIjoxfQ"},
		{"sort=rating", p.Next},
	} {
		_, err := c.ListAssets(ctx, mustParse(t, bad.q), bad.after, 10)
		if !isParam(err, "after") {
			t.Errorf("%s with %q: %v", bad.q, bad.after, err)
		}
	}
	for _, l := range []int{-1, 1001} {
		if _, err := c.ListAssets(ctx, f, "", l); !isParam(err, "limit") {
			t.Errorf("limit %d: %v", l, err)
		}
	}
	p2, err := c.ListAssets(ctx, f, p.Next, 0)
	if err != nil || p2.Counted || len(p2.Items) == 0 {
		t.Fatalf("second page %v", err)
	}
	if _, err := c.ListAssets(ctx, f, p.Next, 0); errors.Is(err, catalog.ErrInvalid) {
		t.Fatal("cursor reuse refused")
	}
}
