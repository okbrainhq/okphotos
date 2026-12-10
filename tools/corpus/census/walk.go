package census

import (
	"io/fs"
	"path/filepath"
	"sort"
	"strings"
	"sync"
)

// SkipDir reports whether a directory is left out of the census. The
// Lightroom folder at the top of the drive is never used (PLAN.md 10.1 rule 5);
// file-system metadata folders carry no photos.
func SkipDir(rel string) bool {
	base := filepath.Base(rel)
	if !strings.Contains(rel, "/") && strings.EqualFold(base, "Lightroom") {
		return true
	}
	switch base {
	case ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems", ".DocumentRevisions-V100",
		"$RECYCLE.BIN", "System Volume Information":
		return true
	}
	return false
}

// WalkOptions controls Walk.
type WalkOptions struct {
	Workers int
	Thumbs  bool
	// Check is called before the walk, every CheckEvery files and at the end.
	// An error stops the walk (used to re-check the read-only mount).
	Check      func() error
	CheckEvery int
	Progress   func(done int)
}

// Walk scans every regular file below root (not following symlinks) and
// returns the records sorted by path.
func Walk(root string, o WalkOptions) ([]Record, error) {
	if o.Workers <= 0 {
		o.Workers = 4
	}
	if o.CheckEvery <= 0 {
		o.CheckEvery = 200
	}
	if o.Check != nil {
		if err := o.Check(); err != nil {
			return nil, err
		}
	}
	type job struct{ abs, rel string }
	jobs := make(chan job, 64)
	var mu sync.Mutex
	var out []Record
	var wg sync.WaitGroup
	for i := 0; i < o.Workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := range jobs {
				r := ScanFile(j.abs, j.rel, o.Thumbs)
				mu.Lock()
				out = append(out, r)
				n := len(out)
				mu.Unlock()
				if o.Progress != nil && n%500 == 0 {
					o.Progress(n)
				}
			}
		}()
	}
	count := 0
	walkErr := filepath.WalkDir(root, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(root, p)
		rel = filepath.ToSlash(rel)
		if d.IsDir() {
			if rel != "." && SkipDir(rel) {
				return filepath.SkipDir
			}
			return nil
		}
		if !d.Type().IsRegular() {
			return nil
		}
		count++
		if o.Check != nil && count%o.CheckEvery == 0 {
			if err := o.Check(); err != nil {
				return err
			}
		}
		jobs <- job{p, rel}
		return nil
	})
	close(jobs)
	wg.Wait()
	if walkErr != nil {
		return nil, walkErr
	}
	if o.Check != nil {
		if err := o.Check(); err != nil {
			return nil, err
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Path < out[j].Path })
	return out, nil
}
