// Package pick chooses the local sample set from a census (PLAN.md 10.1,
// WP-S0). It is a pure function of the census records, so a re-run on the
// same census picks the same files.
package pick

import (
	"fmt"
	"hash/fnv"
	"math"
	"sort"
	"strings"

	"okphotos/tools/corpus/census"
)

// Bodies maps the model string of the four supported cameras to a short key.
var Bodies = map[string]string{
	"LEICA Q2":    "q2",
	"ILCE-7CM2":   "a7c2",
	"DSC-RX100M7": "rx100m7",
	"ILCE-7M4":    "a7m4",
}

// BodyOf returns the body key of a record, or "".
func BodyOf(r *census.Record) string { return Bodies[r.Model] }

// Choice is one file to copy into the sample set.
type Choice struct {
	ID     string   // sample id; also the file name stem
	Group  string   // sub-directory under set/: body key, "damaged", "pairs", "tiff"
	Roles  []string // why it was picked
	Record *census.Record
	PairOf string // for pair members: the id of the other file
}

// Plan sets how many files each rule takes.
type Plan struct {
	ISO         map[string]int // per body
	Focal       map[string]int // per body
	Overexposed map[string]int // per body
	LensData    map[string]int // per body: Sony files with usable lens parameters
	UserCrop    int            // Q2 files that record a crop mode
	Truncated   int            // all of them by default (-1)
	Empty       int
	Pairs       int
	TIFF        int
	// OverThreshold is the minimum clipped fraction of the thumbnail for a
	// frame to count as overexposed.
	OverThreshold float64
}

// DefaultPlan is the WP-S0 sample set: about 50 files and 2.5 GB on top of the
// probe files.
func DefaultPlan() Plan {
	return Plan{
		ISO:           map[string]int{"q2": 7, "a7c2": 6, "rx100m7": 5, "a7m4": 3},
		Focal:         map[string]int{"rx100m7": 5},
		Overexposed:   map[string]int{"q2": 2, "a7c2": 2, "rx100m7": 2, "a7m4": 1},
		LensData:      map[string]int{"a7c2": 2},
		UserCrop:      1,
		Truncated:     -1,
		Empty:         2,
		Pairs:         3,
		TIFF:          2,
		OverThreshold: 0.05,
	}
}

func stable(s string) uint64 {
	h := fnv.New64a()
	h.Write([]byte(s))
	return h.Sum64()
}

// picker keeps the state shared by the rules: files already taken and the
// directories already used, so the set spreads across shoots.
type picker struct {
	taken   map[string]*Choice
	dirs    map[string]int
	out     []*Choice
	usedIDs map[string]bool
}

func (p *picker) id(base string) string {
	id := base
	for i := 2; p.usedIDs[id]; i++ {
		id = fmt.Sprintf("%s-%d", base, i)
	}
	p.usedIDs[id] = true
	return id
}

// take adds r, or adds a role to it if it is already in the set.
func (p *picker) take(r *census.Record, idBase, group, role string) *Choice {
	if c, ok := p.taken[r.Path]; ok {
		c.Roles = append(c.Roles, role)
		return c
	}
	c := &Choice{ID: p.id(idBase), Group: group, Roles: []string{role}, Record: r}
	p.taken[r.Path] = c
	p.dirs[r.Dir]++
	p.out = append(p.out, c)
	return c
}

// best returns the candidate with the fewest picks from its directory,
// breaking ties with a stable hash of the path.
func (p *picker) best(cands []*census.Record) *census.Record {
	var b *census.Record
	for _, r := range cands {
		if _, ok := p.taken[r.Path]; ok {
			continue
		}
		if b == nil || p.dirs[r.Dir] < p.dirs[b.Dir] ||
			(p.dirs[r.Dir] == p.dirs[b.Dir] && stable(r.Path) < stable(b.Path)) {
			b = r
		}
	}
	return b
}

// spread picks n files whose value spans the distinct values of key: the
// lowest, the highest and evenly spaced quantiles between them.
func (p *picker) spread(cands []*census.Record, n int, key func(*census.Record) float64,
	idBase func(v float64) string, group, role string) {
	if n <= 0 || len(cands) == 0 {
		return
	}
	byVal := map[float64][]*census.Record{}
	for _, r := range cands {
		v := key(r)
		if v <= 0 || math.IsNaN(v) {
			continue
		}
		byVal[v] = append(byVal[v], r)
	}
	vals := make([]float64, 0, len(byVal))
	for v := range byVal {
		vals = append(vals, v)
	}
	sort.Float64s(vals)
	if len(vals) == 0 {
		return
	}
	if n > len(vals) {
		n = len(vals)
	}
	seen := map[int]bool{}
	for i := 0; i < n; i++ {
		k := 0
		if n > 1 {
			k = int(math.Round(float64(i) * float64(len(vals)-1) / float64(n-1)))
		}
		if seen[k] {
			continue
		}
		seen[k] = true
		v := vals[k]
		if r := p.best(byVal[v]); r != nil {
			p.take(r, idBase(v), group, role)
		}
	}
}

func intact(r *census.Record) bool { return r.Damaged == "" && r.Size > 0 }

// Choose applies the plan to the census records.
func Choose(recs []census.Record, plan Plan) []*Choice {
	p := &picker{taken: map[string]*Choice{}, dirs: map[string]int{}, usedIDs: map[string]bool{}}

	byBody := map[string][]*census.Record{}
	var truncated, empty, tiffs []*census.Record
	jpegByKey := map[string]*census.Record{}
	for i := range recs {
		r := &recs[i]
		switch {
		case r.Kind == "raw" && r.Damaged == "truncated":
			truncated = append(truncated, r)
		case r.Kind == "raw" && r.Damaged == "empty":
			empty = append(empty, r)
		case r.Kind == "raw" && intact(r) && BodyOf(r) != "":
			byBody[BodyOf(r)] = append(byBody[BodyOf(r)], r)
		case r.Kind == "tiff" && intact(r):
			tiffs = append(tiffs, r)
		case r.Kind == "jpeg" && intact(r):
			jpegByKey[census.PairKey(r.Path)] = r
		}
	}

	bodies := []string{"q2", "a7c2", "rx100m7", "a7m4"}
	for _, b := range bodies {
		cands := byBody[b]
		p.spread(cands, plan.ISO[b], func(r *census.Record) float64 { return float64(r.Exif.ISO) },
			func(v float64) string { return fmt.Sprintf("%s-iso%d", b, int(v)) }, b, "iso-spread")
		p.spread(cands, plan.Focal[b], func(r *census.Record) float64 { return r.Exif.Focal },
			func(v float64) string { return fmt.Sprintf("%s-f%gmm", b, v) }, b, "focal-spread")

		// Overexposed: the most clipped thumbnails, one per directory.
		over := []*census.Record{}
		for _, r := range cands {
			if r.Thumb != nil && r.Thumb.Clipped >= plan.OverThreshold {
				over = append(over, r)
			}
		}
		sort.Slice(over, func(i, j int) bool {
			if over[i].Thumb.Clipped != over[j].Thumb.Clipped {
				return over[i].Thumb.Clipped > over[j].Thumb.Clipped
			}
			return over[i].Path < over[j].Path
		})
		usedDir := map[string]bool{}
		got := 0
		for _, r := range over {
			if got >= plan.Overexposed[b] {
				break
			}
			if usedDir[r.Dir] {
				continue
			}
			usedDir[r.Dir] = true
			p.take(r, b+"-over", b, "overexposed")
			got++
		}

		// Sony files whose embedded lens parameters are usable.
		lens := []*census.Record{}
		for _, r := range cands {
			if s := r.Sony; s != nil && usable(s.Distortion) {
				lens = append(lens, r)
			}
		}
		p.spread(lens, plan.LensData[b], func(r *census.Record) float64 { return float64(r.Exif.ISO) },
			func(float64) string { return b + "-lensdata" }, b, "sony-lens-params")

		// Q2 crop modes recorded as DefaultUserCrop.
		if b == "q2" {
			n := 0
			for _, r := range cands {
				if n >= plan.UserCrop {
					break
				}
				if r.Raw != nil && userCropped(r.Raw.UserCrop) {
					p.take(r, "q2-usercrop", b, "crop-mode")
					n++
				}
			}
		}
	}

	// Damaged files.
	sort.Slice(truncated, func(i, j int) bool { return truncated[i].Path < truncated[j].Path })
	for i, r := range truncated {
		if plan.Truncated >= 0 && i >= plan.Truncated {
			break
		}
		b := BodyOf(r)
		if b == "" {
			b = "raw"
		}
		p.take(r, b+"-truncated", "damaged", "truncated")
	}
	// Empty: prefer one per extension.
	sort.Slice(empty, func(i, j int) bool { return stable(empty[i].Path) < stable(empty[j].Path) })
	byExt := map[string]bool{}
	n := 0
	for pass := 0; pass < 2 && n < plan.Empty; pass++ {
		for _, r := range empty {
			if n >= plan.Empty {
				break
			}
			if _, ok := p.taken[r.Path]; ok || (pass == 0 && byExt[r.Ext]) {
				continue
			}
			byExt[r.Ext] = true
			p.take(r, "empty"+strings.ReplaceAll(r.Ext, ".", "-"), "damaged", "zero-length")
			n++
		}
	}

	// RAW+JPEG pairs: spread over bodies, then directories.
	type pair struct{ raw, jpg *census.Record }
	pairsByBody := map[string][]pair{}
	for _, b := range bodies {
		for _, r := range byBody[b] {
			if j, ok := jpegByKey[census.PairKey(r.Path)]; ok {
				pairsByBody[b] = append(pairsByBody[b], pair{r, j})
			}
		}
	}
	got := 0
	for round := 0; got < plan.Pairs && round < plan.Pairs; round++ {
		for _, b := range bodies {
			if got >= plan.Pairs {
				break
			}
			ps := pairsByBody[b]
			var best *pair
			for i := range ps {
				q := &ps[i]
				if _, ok := p.taken[q.raw.Path]; ok {
					continue
				}
				if best == nil || p.dirs[q.raw.Dir] < p.dirs[best.raw.Dir] ||
					(p.dirs[q.raw.Dir] == p.dirs[best.raw.Dir] && stable(q.raw.Path) < stable(best.raw.Path)) {
					best = q
				}
			}
			if best == nil {
				continue
			}
			id := p.id(fmt.Sprintf("pair-%s", b))
			p.usedIDs[id] = true
			rc := &Choice{ID: id, Group: "pairs", Roles: []string{"raw+jpeg"}, Record: best.raw}
			jc := &Choice{ID: id, Group: "pairs", Roles: []string{"raw+jpeg"}, Record: best.jpg}
			rc.PairOf, jc.PairOf = id, id
			p.taken[best.raw.Path], p.taken[best.jpg.Path] = rc, jc
			p.dirs[best.raw.Dir]++
			p.out = append(p.out, rc, jc)
			got++
		}
	}

	// TIFF scans: the smallest files from different directories.
	sort.Slice(tiffs, func(i, j int) bool {
		if tiffs[i].Size != tiffs[j].Size {
			return tiffs[i].Size < tiffs[j].Size
		}
		return tiffs[i].Path < tiffs[j].Path
	})
	usedDir := map[string]bool{}
	n = 0
	for _, r := range tiffs {
		if n >= plan.TIFF {
			break
		}
		if usedDir[r.Dir] {
			continue
		}
		usedDir[r.Dir] = true
		p.take(r, "scan", "tiff", "tiff-scan")
		n++
	}
	return p.out
}

// usable reports whether a Sony parameter set (count first, then values)
// carries any non-zero value.
func usable(v []int64) bool {
	if len(v) < 2 || v[0] == 0 {
		return false
	}
	for _, x := range v[1:] {
		if x != 0 {
			return true
		}
	}
	return false
}

func userCropped(c []float64) bool {
	return len(c) == 4 && (c[0] != 0 || c[1] != 0 || c[2] != 1 || c[3] != 1)
}
