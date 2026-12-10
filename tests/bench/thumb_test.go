// Package bench holds the benchmarks of `make bench-gate` (WP-E1) that no package owns, and
// budgets.txt, the one file that records every performance budget of PLAN 7.7 and of the work
// packages' "done when" lines.
package bench_test

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"math/rand/v2"
	"os"
	"sort"
	"testing"
	"time"

	"okphotos/internal/cache"
)

// BenchmarkThumbFromCache measures the SSD half of PLAN 7.7 "grid thumbnail served from SSD
// ≤ 5 ms": a Get (index lookup, pin, LRU touch), open and whole read of one 384 px thumbnail
// among 2,000 in the cache, at random. The cache lives in $TMPDIR, which `make bench-gate`
// points at its scratch directory under ~/data (an SSD; /tmp is tmpfs here). The files were
// just written, so the reads are mostly served by the page cache, as they are for a grid the
// owner scrolls through. HTTP adds its own small share (see api.status_p50 in budgets.txt).
//
//	go test -run '^$' -bench ThumbFromCache -benchtime 1x ./tests/bench
func BenchmarkThumbFromCache(b *testing.B) {
	c, err := cache.Open(cache.Config{Dir: b.TempDir()})
	if err != nil {
		b.Fatal(err)
	}
	const n = 2000
	r := rand.New(rand.NewPCG(1, 2))
	keys := make([]cache.Key, n)
	buf := make([]byte, 28<<10) // a typical 384 px JPEG
	for i := range keys {
		for j := range buf {
			buf[j] = byte(r.Uint32())
		}
		s := sha256.Sum256([]byte(fmt.Sprint("thumb", i)))
		keys[i] = cache.Key{SHA: hex.EncodeToString(s[:]), Rev: 1}
		w, err := c.Create(cache.Thumbs, keys[i])
		if err != nil {
			b.Fatal(err)
		}
		w.Write(buf)
		if _, err := w.Commit(); err != nil {
			b.Fatal(err)
		}
	}
	read := func(k cache.Key) {
		h, err := c.Get(cache.Thumbs, k)
		if err != nil {
			b.Fatal(err)
		}
		f, err := h.Open()
		if err != nil {
			b.Fatal(err)
		}
		if _, err := io.Copy(io.Discard, f); err != nil {
			b.Fatal(err)
		}
		f.Close()
		h.Release()
	}
	b.ResetTimer()
	for it := 0; it < b.N; it++ {
		d := make([]time.Duration, 0, 4*n)
		for i := 0; i < 4*n; i++ {
			k := keys[r.IntN(n)]
			t0 := time.Now()
			read(k)
			d = append(d, time.Since(t0))
		}
		sort.Slice(d, func(i, j int) bool { return d[i] < d[j] })
		p50, p95, p99 := d[len(d)/2], d[len(d)*95/100], d[len(d)*99/100]
		b.ReportMetric(float64(p50.Nanoseconds())/1e6, "p50-ms")
		b.ReportMetric(float64(p95.Nanoseconds())/1e6, "p95-ms")
		b.ReportMetric(float64(p99.Nanoseconds())/1e6, "p99-ms")
		b.Logf("%d reads of %d KB thumbnails (TMPDIR %s): p50 %v, p95 %v, p99 %v", len(d), len(buf)>>10, os.TempDir(), p50, p95, p99)
	}
}
