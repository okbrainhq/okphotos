package catalog_test

import (
	"context"
	"fmt"
	"os"
	"sort"
	"strconv"
	"strings"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
)

// WP-B1 budgets on the 100,000-asset fixture (PLAN 11, B1).
const (
	pageBudget  = 10 * time.Millisecond
	facetBudget = 50 * time.Millisecond
)

// defaultPerfSlack is the sanity bound of `make test`: three times the budgets (30 ms a page,
// 150 ms the facets). The budgets themselves are enforced by `make bench-gate` (WP-E1,
// tests/bench/budgets.txt), which measures this test several times and compares the best run:
// asserted here at 1x, a 10 ms budget that the worst query meets with about 1 ms to spare
// failed whenever other work loaded the shared machine. Three times still catches what a unit
// test can see reliably (a lost index costs 10-100x, and TestQueryPlans catches it directly).
const defaultPerfSlack = 3

// perfSlack multiplies the budgets: OKPHOTOS_PERF_SLACK=1 asserts the PLAN budgets themselves;
// `make bench-gate` sets a large value and compares the logged numbers itself. The budgets
// are not asserted under the race detector (the numbers are still printed).
func perfSlack(t *testing.T) float64 {
	if v := os.Getenv("OKPHOTOS_PERF_SLACK"); v != "" {
		f, err := strconv.ParseFloat(v, 64)
		if err != nil || f <= 0 {
			t.Fatalf("OKPHOTOS_PERF_SLACK=%q", v)
		}
		return f
	}
	return defaultPerfSlack
}

// perfQueries: every filter parameter alone, every sort, the scopes, and combinations.
func perfQueries(info catalogtest.Info, folder int64, top int64) []string {
	return []string{
		"",
		"sort=name", "sort=name:desc", "sort=rating:desc", "sort=imported_at:desc", "sort=captured_at:desc",
		"rating=ge:3", "rating=eq:0", "rating=le:1", "rating=eq:5",
		"flag=pick", "flag=reject", "flag=none,reject",
		"label=red", "label=none",
		"tier=picked", "tier=inbox", "tier=working,inbox",
		"pending=1", "pending=0",
		"camera=" + info.Models[1], "camera=", "lens=", "lens=" + info.Lenses[1],
		"kind=raw", "kind=video", "kind=jpeg,other",
		"edited=1", "edited=0", "damaged=1", "damaged=0",
		"from=2020-01-01", "to=2018-06-30", "from=2021-03-01&to=2021-05-31",
		"iso=1600..", "iso=..200", "iso=800",
		"focal=50..85", "focal=28", "aperture=..2", "aperture=4..8",
		fmt.Sprintf("keyword=%d", info.Keywords[0]), fmt.Sprintf("keyword=%d,%d", info.Keywords[10], info.Keywords[20]),
		fmt.Sprintf("collection=%d", info.Collections[0]),
		"q=harbour", "q=00123", "q=nl7_0",
		"stacks=expand", "stacks=expand&kind=jpeg", "trashed=1",
		fmt.Sprintf("folder=%d", folder), fmt.Sprintf("folder=%d&sort=rating:desc", folder),
		fmt.Sprintf("folder=%d&recursive=1", top), fmt.Sprintf("folder=%d&recursive=1&flag=pick&sort=name", top),
		// combinations
		"rating=ge:1&flag=none", "flag=pick&rating=eq:0", "tier=working&flag=pick",
		"rating=ge:3&camera=" + info.Models[1] + "&iso=800..", "flag=pick&kind=raw&sort=name",
		"rating=ge:2&label=red,green&from=2019-01-01&sort=rating:desc", "damaged=0&edited=1&pending=0",
		"q=market&rating=ge:1&sort=imported_at:desc", "lens=&focal=..30&aperture=..2.8",
		fmt.Sprintf("keyword=%d&flag=pick", info.Keywords[1]),
		"stacks=expand&rating=ge:4&tier=picked&from=2022-01-01&to=2024-12-31&iso=100..800&sort=name:desc",
	}
}

type perfRow struct {
	q                  string
	page, deep, facets time.Duration
	pageMax, facetsMax time.Duration
	matched            int64
}

func median(d []time.Duration) time.Duration {
	s := append([]time.Duration(nil), d...)
	sort.Slice(s, func(i, j int) bool { return s[i] < s[j] })
	return s[len(s)/2]
}

func maxDur(d []time.Duration) time.Duration {
	m := d[0]
	for _, x := range d {
		if x > m {
			m = x
		}
	}
	return m
}

// perfRuns is the number of measurements per query; the median is asserted.
const perfRuns = 7

// TestCatalogPerf100k measures the B1 budgets on the 100,000-asset fixture: a first page
// (items, matched and total) of any single-field or combined filter under 10 ms and the
// facets under 50 ms. Each query runs 7 times; the median is compared with the budget times
// perfSlack (3 in `make test`: a sanity bound; `make bench-gate` enforces the budgets). The
// numbers and the query plans of the slowest queries are logged (go test -v).
func TestCatalogPerf100k(t *testing.T) {
	if testing.Short() {
		t.Skip("100,000-asset fixture: not in -short")
	}
	start := time.Now()
	c, info := catalogtest.New(t, catalogtest.Options{})
	t.Logf("fixture: %d assets, %d folders, generated in %v", info.Assets, info.Folders, time.Since(start).Round(time.Millisecond))
	ctx := context.Background()
	fs, _, err := c.Folders(ctx)
	if err != nil {
		t.Fatal(err)
	}
	var folderID, topID int64
	for _, f := range fs {
		if f.ParentID == 0 && topID == 0 {
			topID = f.ID
		}
		if f.Count > 300 && folderID == 0 {
			folderID = f.ID
		}
	}
	slack := perfSlack(t)
	measure := func(q string) perfRow {
		f := mustParse(t, q)
		r := perfRow{q: q}
		var pt, dt, ft []time.Duration
		for i := 0; i < perfRuns; i++ {
			s := time.Now()
			p, err := c.ListAssets(ctx, f, "", catalog.DefaultLimit)
			pt = append(pt, time.Since(s))
			if err != nil {
				t.Fatalf("%s: %v", q, err)
			}
			r.matched = p.Matched
			if p.Next != "" {
				s = time.Now()
				if _, err := c.ListAssets(ctx, f, p.Next, catalog.DefaultLimit); err != nil {
					t.Fatalf("%s: page 2: %v", q, err)
				}
				dt = append(dt, time.Since(s))
			}
			s = time.Now()
			if _, err := c.Facets(ctx, f, nil); err != nil {
				t.Fatalf("%s: facets: %v", q, err)
			}
			ft = append(ft, time.Since(s))
		}
		r.page, r.pageMax, r.facets, r.facetsMax = median(pt), maxDur(pt), median(ft), maxDur(ft)
		if len(dt) > 0 {
			r.deep = median(dt)
		}
		return r
	}
	over := func(r perfRow) bool {
		return float64(r.page) > float64(pageBudget)*slack || float64(r.deep) > float64(pageBudget)*slack ||
			float64(r.facets) > float64(facetBudget)*slack
	}
	var rows []perfRow
	for _, q := range perfQueries(info, folderID, topID) {
		r := measure(q)
		// Slack for a busy machine (go test runs packages in parallel): a query over budget is
		// measured again, twice at most, and keeps its best medians.
		for retry := 0; retry < 2 && over(r); retry++ {
			again := measure(q)
			r.page, r.deep, r.facets = min(r.page, again.page), min(r.deep, again.deep), min(r.facets, again.facets)
			r.pageMax, r.facetsMax = again.pageMax, again.facetsMax
		}
		rows = append(rows, r)
	}
	var b strings.Builder
	fmt.Fprintf(&b, "%-80s %9s %9s %9s %9s %9s %7s\n", "query", "page p50", "page max", "page 2", "facet p50", "facet max", "matched")
	var worstPage, worstFacet perfRow
	for _, r := range rows {
		fmt.Fprintf(&b, "%-80s %9s %9s %9s %9s %9s %7d\n", r.q, ms(r.page), ms(r.pageMax), ms(r.deep), ms(r.facets), ms(r.facetsMax), r.matched)
		if r.page > worstPage.page {
			worstPage = r
		}
		if r.facets > worstFacet.facets {
			worstFacet = r
		}
	}
	t.Logf("budgets: page %v, facets %v (asserted x%.2g)\n%s", pageBudget, facetBudget, slack, b.String())
	// Plans of the slowest queries.
	sort.Slice(rows, func(i, j int) bool { return rows[i].page+rows[i].facets/5 > rows[j].page+rows[j].facets/5 })
	for _, r := range rows[:5] {
		plans, err := c.ExplainQueries(ctx, mustParse(t, r.q))
		if err != nil {
			t.Fatal(err)
		}
		t.Logf("EXPLAIN %q:\n  page:   %v\n  count:  %v\n  facets: %v\n  date:   %v", r.q, plans["page"], plans["count"], plans["facets"], plans["date"])
	}
	// Bulk marks (select-all + star), for the record.
	all, err := c.AssetIDs(ctx, mustParse(t, "stacks=expand"))
	if err != nil {
		t.Fatal(err)
	}
	for _, n := range []int{1, 1000, 50000} {
		s := time.Now()
		if _, err := c.SetMarks(ctx, all.IDs[:n], catalog.MarksChange{Rating: ip(3)}, true); err != nil {
			t.Fatal(err)
		}
		t.Logf("SetMarks on %d ids (with_stack): %v", n, time.Since(s).Round(time.Microsecond))
	}
	if raceEnabled {
		t.Log("race detector on: budgets not asserted")
		return
	}
	for _, r := range rows {
		if float64(r.page) > float64(pageBudget)*slack {
			t.Errorf("%q: page p50 %v over %g x the %v budget", r.q, r.page, slack, pageBudget)
		}
		if r.deep > 0 && float64(r.deep) > float64(pageBudget)*slack {
			t.Errorf("%q: page 2 p50 %v over %g x the %v budget", r.q, r.deep, slack, pageBudget)
		}
		if float64(r.facets) > float64(facetBudget)*slack {
			t.Errorf("%q: facets p50 %v over %g x the %v budget", r.q, r.facets, slack, facetBudget)
		}
	}
	t.Logf("worst page p50 %v (%q), worst facets p50 %v (%q)", worstPage.page, worstPage.q, worstFacet.facets, worstFacet.q)
}

func ms(d time.Duration) string {
	if d == 0 {
		return "-"
	}
	return fmt.Sprintf("%.2fms", float64(d.Microseconds())/1000)
}

// Every library-wide query runs on the covering index it was written for: no table scan, no
// sort of the whole library for ORDER BY or GROUP BY.
func TestQueryPlans(t *testing.T) {
	c, info := catalogtest.New(t, catalogtest.Options{Assets: 3000, Seed: 9})
	ctx := context.Background()
	for _, q := range perfQueries(info, 1, 1) {
		if strings.HasPrefix(q, "folder=") || strings.Contains(q, "keyword=") || strings.Contains(q, "collection=") {
			continue // folder scopes and small memberships are left to the planner on purpose
		}
		plans, err := c.ExplainQueries(ctx, mustParse(t, q))
		if err != nil {
			t.Fatal(err)
		}
		for name, plan := range plans {
			text := strings.Join(plan, " | ")
			if strings.Contains(text, "SCAN a") || strings.Contains(text, "TEMP B-TREE") {
				t.Errorf("%q %s: %s", q, name, text)
			}
			if !strings.Contains(text, "USING INDEX") && !strings.Contains(text, "USING COVERING INDEX") {
				t.Errorf("%q %s uses no index: %s", q, name, text)
			}
		}
	}
}
