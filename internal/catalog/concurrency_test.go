package catalog_test

import (
	"context"
	"sync"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
)

// Readers (pages, ids, facets) and writers (marks) at the same time: no error, and every
// result is internally consistent (matched equals the number of ids, facets sum to matched).
func TestConcurrentReadersAndMarks(t *testing.T) {
	c, _ := catalogtest.New(t, catalogtest.Options{Assets: 2000, Seed: 13})
	ctx := context.Background()
	ids, err := c.AssetIDs(ctx, mustParse(t, "stacks=expand"))
	if err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	errs := make(chan error, 16)
	stop := make(chan struct{})
	for w := 0; w < 2; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; ; i++ {
				select {
				case <-stop:
					return
				default:
				}
				id := ids.IDs[(i*7+w*13)%len(ids.IDs)]
				ch := catalog.MarksChange{Rating: ip(i % 6)}
				if i%3 == 0 {
					ch = catalog.MarksChange{Flag: sp([]string{"pick", "none", "reject"}[i%3])}
				}
				if _, err := c.SetMarks(ctx, []int64{id}, ch, true); err != nil {
					errs <- err
					return
				}
			}
		}(w)
	}
	queries := []string{"rating=ge:2", "flag=pick", "pending=1", "sort=rating:desc", "flag=pick&rating=eq:0"}
	var rwg sync.WaitGroup
	for r := 0; r < 4; r++ {
		rwg.Add(1)
		go func(r int) {
			defer rwg.Done()
			for i := 0; i < 25; i++ {
				f := mustParse(t, queries[(i+r)%len(queries)])
				p, err := c.ListAssets(ctx, f, "", 50)
				if err != nil {
					errs <- err
					return
				}
				if p.Matched < int64(len(p.Items)) {
					t.Errorf("page has %d items but matched %d", len(p.Items), p.Matched)
				}
				fc, err := c.Facets(ctx, f, nil)
				if err != nil {
					errs <- err
					return
				}
				var sum int64
				for _, n := range fc.Counts["kind"] {
					sum += n
				}
				if f.Kind == nil && sum != fc.Matched {
					t.Errorf("kind facet sums to %d, matched %d", sum, fc.Matched)
				}
				l, err := c.AssetIDs(ctx, f)
				if err != nil {
					errs <- err
					return
				}
				if int64(len(l.IDs)) != l.Matched {
					t.Errorf("ids %d, matched %d", len(l.IDs), l.Matched)
				}
			}
		}(r)
	}
	rwg.Wait()
	close(stop)
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Error(err)
	}
	if err := c.DB().IntegrityCheck(ctx); err != nil {
		t.Fatal(err)
	}
}
