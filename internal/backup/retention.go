package backup

import (
	"sort"
	"time"
)

// Retention is how many snapshots are kept per bucket (STORAGE.md 10; settings
// backup.retention). The zero value keeps only protected snapshots; DefaultRetention is the
// contract's default.
type Retention struct {
	Daily   int `json:"daily"`
	Weekly  int `json:"weekly"`
	Monthly int `json:"monthly"`
}

// DefaultRetention keeps 7 daily, 4 weekly and 12 monthly snapshots.
var DefaultRetention = Retention{Daily: 7, Weekly: 4, Monthly: 12}

// Prune decides which snapshot names to keep. A snapshot is kept when it is the newest of its
// UTC day for one of the r.Daily most recent days that have a snapshot, or the newest of its
// ISO week for one of the r.Weekly most recent such weeks, or the newest of its UTC month for
// one of the r.Monthly most recent such months, or when it is named in protect (the snapshot
// latest.json names, the newest verified one). Names that are not snapshot names are ignored
// (neither kept nor dropped). keep and drop are sorted newest first.
func Prune(names []string, r Retention, protect ...string) (keep, drop []string) {
	type snap struct {
		name string
		t    time.Time
	}
	var snaps []snap
	seen := map[string]bool{}
	for _, n := range names {
		t, ok := ParseSnapshotName(n)
		if !ok || seen[n] {
			continue
		}
		seen[n] = true
		snaps = append(snaps, snap{n, t})
	}
	sort.Slice(snaps, func(i, j int) bool { return snaps[i].t.After(snaps[j].t) })

	kept := map[string]bool{}
	for _, p := range protect {
		kept[p] = true
	}
	bucket := func(limit int, key func(t time.Time) [2]int) {
		if limit <= 0 {
			return
		}
		got := map[[2]int]bool{}
		for _, s := range snaps { // newest first: the first of each key is its newest
			k := key(s.t)
			if got[k] {
				continue
			}
			if len(got) == limit {
				return
			}
			got[k] = true
			kept[s.name] = true
		}
	}
	bucket(r.Daily, func(t time.Time) [2]int { y, d := t.Year(), t.YearDay(); return [2]int{y, d} })
	bucket(r.Weekly, func(t time.Time) [2]int { y, w := t.ISOWeek(); return [2]int{y, w} })
	bucket(r.Monthly, func(t time.Time) [2]int { return [2]int{t.Year(), int(t.Month())} })

	for _, s := range snaps {
		if kept[s.name] {
			keep = append(keep, s.name)
		} else {
			drop = append(drop, s.name)
		}
	}
	return keep, drop
}
