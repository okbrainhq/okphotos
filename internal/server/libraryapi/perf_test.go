package libraryapi_test

import (
	"fmt"
	"net/url"
	"os"
	"sort"
	"testing"
	"time"
)

// BenchmarkLatency100k reports the latency of the library API through real HTTP (guards, JSON)
// on the standard 100,000-asset fixture: first, filtered and deep asset pages, the id list,
// facets, marks writes, status and folders. It is a benchmark, run by `make bench`, rather than
// a test with budgets: run beside the other packages of `go test ./...` it would load the
// machine while internal/catalog asserts its own budgets (10 ms per page, 50 ms for facets,
// PLAN 11 B1), and the numbers depend on the machine. The catalog file lives in $TMPDIR:
// point TMPDIR at the SSD for realistic write latencies (tmpfs makes fsync free).
//
//	go test -run '^$' -bench Latency100k -benchtime 1x ./internal/server/libraryapi
func BenchmarkLatency100k(b *testing.B) {
	start := time.Now()
	e := newEnv(b, envOpt{fixture: 100_000})
	b.Logf("fixture: %d assets in %v (TMPDIR %s)", e.info.Assets, time.Since(start).Round(time.Millisecond), os.TempDir())
	b.ResetTimer()
	measure := func(metric, name string, n int, fn func(i int)) {
		fn(0) // warm
		d := make([]time.Duration, n)
		for i := range d {
			t0 := time.Now()
			fn(i + 1)
			d[i] = time.Since(t0)
		}
		sort.Slice(d, func(i, j int) bool { return d[i] < d[j] })
		p50, p95 := d[n/2], d[n*95/100]
		b.Logf("%-52s p50 %8v  p95 %8v", name, p50.Round(10*time.Microsecond), p95.Round(10*time.Microsecond))
		if metric != "" {
			b.ReportMetric(float64(p50.Microseconds())/1000, metric+"-p50-ms")
		}
	}
	get := func(path string) map[string]any { return e.ok("GET", path, nil) }

	measure("page", "GET /api/assets (first page, 200, captured_at)", 30, func(int) { get("/api/assets") })
	measure("", "GET /api/assets?rating=ge:3&sort=name:desc", 30, func(int) { get("/api/assets?rating=ge:3&sort=name:desc") })
	// A deep page: the cursor after 50,000 assets.
	ids := get("/api/assets/ids?sort=name")["ids"].([]any)
	p := get("/api/assets?sort=name&limit=1000")
	for i := 0; i < 49; i++ {
		p = get("/api/assets?sort=name&limit=1000&after=" + url.QueryEscape(p["next"].(string)))
	}
	cursor := p["next"].(string)
	measure("deep-page", "GET /api/assets?sort=name&after=<50,000th>", 30, func(int) { get("/api/assets?sort=name&after=" + url.QueryEscape(cursor)) })
	measure("ids", fmt.Sprintf("GET /api/assets/ids?sort=name (%d ids)", len(ids)), 10, func(int) { get("/api/assets/ids?sort=name") })
	measure("facets", "GET /api/assets/facets (all 12)", 20, func(int) { get("/api/assets/facets") })
	measure("", "GET /api/assets/facets?flag=pick&rating=ge:1&from=…", 20, func(int) {
		get("/api/assets/facets?flag=pick&rating=ge:1&from=2020-01-01")
	})
	measure("marks", "POST /api/assets/marks (1 asset, with_stack)", 50, func(i int) {
		id := int64(ids[i*97%len(ids)].(float64))
		e.ok("POST", "/api/assets/marks", map[string]any{"ids": []int64{id}, "rating": i % 6})
	})
	batch := make([]int64, 1000)
	for i := range batch {
		batch[i] = int64(ids[i*37%len(ids)].(float64))
	}
	measure("marks-1000", "POST /api/assets/marks (1,000 assets, with_stack)", 5, func(i int) {
		e.ok("POST", "/api/assets/marks", map[string]any{"ids": batch, "label": []string{"red", "none"}[i%2]})
	})
	measure("status", "GET /api/status", 20, func(int) { get("/api/status") })
	measure("", "GET /api/folders", 20, func(int) { get("/api/folders") })
}
