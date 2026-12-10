package backup

import (
	"context"
	"fmt"
	"math/rand/v2"
	"sort"
	"strings"
	"testing"
	"time"
)

// oracleKeep is an independent statement of the rule of STORAGE.md 10: a snapshot is kept when
// it is the newest of its UTC day and fewer than r.Daily days with a snapshot are newer than its
// day; likewise for ISO weeks and months; or when it is protected.
func oracleKeep(names []string, r Retention, protect ...string) map[string]bool {
	type key struct{ kind, a, b int }
	ts := map[string]time.Time{}
	for _, n := range names {
		t, ok := ParseSnapshotName(n)
		if ok {
			ts[n] = t
		}
	}
	keyOf := func(kind int, t time.Time) key {
		switch kind {
		case 0:
			return key{0, t.Year(), t.YearDay()}
		case 1:
			y, w := t.ISOWeek()
			return key{1, y, w}
		}
		return key{2, t.Year(), int(t.Month())}
	}
	limits := []int{r.Daily, r.Weekly, r.Monthly}
	keep := map[string]bool{}
	for _, p := range protect {
		if _, ok := ts[p]; ok {
			keep[p] = true
		}
	}
	for n, t := range ts {
		for kind := 0; kind < 3; kind++ {
			k := keyOf(kind, t)
			newest := true
			newerKeys := map[key]bool{}
			for n2, t2 := range ts {
				k2 := keyOf(kind, t2)
				if k2 == k && (t2.After(t) || (t2.Equal(t) && n2 > n)) {
					newest = false
				}
				if t2.After(t) && k2 != k {
					newerKeys[k2] = true
				}
			}
			if newest && len(newerKeys) < limits[kind] {
				keep[n] = true
			}
		}
	}
	return keep
}

func TestPruneMatchesOracleOnRandomSets(t *testing.T) {
	rng := rand.New(rand.NewPCG(7, 9))
	base := time.Date(2024, 1, 1, 0, 0, 0, 0, time.UTC)
	for iter := 0; iter < 300; iter++ {
		var names []string
		n := rng.IntN(120)
		for i := 0; i < n; i++ {
			names = append(names, SnapshotName(base.Add(time.Duration(rng.Int64N(int64(900*24*time.Hour))))))
		}
		names = append(names, "latest.json", ".okphotos-x.db.gz.part-x00000000")
		r := Retention{Daily: rng.IntN(10), Weekly: rng.IntN(6), Monthly: rng.IntN(14)}
		var protect []string
		if len(names) > 2 && rng.IntN(2) == 0 {
			protect = []string{names[rng.IntN(len(names)-2)]}
		}
		keep, drop := Prune(names, r, protect...)
		want := oracleKeep(names, r, protect...)
		if len(keep) != len(want) {
			t.Fatalf("iter %d: kept %d, oracle %d (%+v)", iter, len(keep), len(want), r)
		}
		for _, k := range keep {
			if !want[k] {
				t.Fatalf("iter %d: kept %s, the oracle drops it", iter, k)
			}
		}
		if len(keep)+len(drop) != len(uniq(names))-2 {
			t.Fatalf("iter %d: %d+%d of %d", iter, len(keep), len(drop), len(names)-2)
		}
	}
}

func uniq(s []string) []string {
	m := map[string]bool{}
	var out []string
	for _, x := range s {
		if !m[x] {
			m[x] = true
			out = append(out, x)
		}
	}
	return out
}

// Two years of daily backups through the real backup path, with retention applied after each
// one as in production. After every run the root holds exactly the oracle's set over every
// snapshot ever made, and at the end the hand-derived set.
func TestRetentionOverTwoYearsOfDailyBackups(t *testing.T) {
	if testing.Short() {
		t.Skip("730 backups: not in -short")
	}
	e := newEnv(t, envOpts{retention: &DefaultRetention})
	e.svc.opt.SkipIntegrityCheck = true
	start := time.Date(2025, 1, 1, 3, 0, 0, 0, time.UTC)
	e.clock.Set(start)
	var all []string
	ctx := context.Background()
	t0 := time.Now()
	for d := 0; d < 730; d++ {
		res := e.run()
		all = append(all, res.Snapshot.Name)
		if len(res.Pruned) > 0 && d < 7 {
			t.Fatalf("day %d pruned %v", d, res.Pruned)
		}
		e.clock.Add(24 * time.Hour)
		// The oracle is quadratic: compare on every 10th day and on the last 10 days.
		if d%10 != 0 && d < 720 {
			continue
		}
		want := oracleKeep(all, DefaultRetention, res.Snapshot.Name)
		got := rootFiles(t, e.rootDir)
		var snaps []string
		for _, g := range got {
			if _, ok := ParseSnapshotName(g); ok {
				snaps = append(snaps, g)
				if !want[g] {
					t.Fatalf("day %d: %s kept, the rule drops it", d, g)
				}
			}
		}
		if len(snaps) != len(want) {
			t.Fatalf("day %d: %d snapshots on the root, the rule keeps %d", d, len(snaps), len(want))
		}
	}
	t.Logf("730 daily backups in %v", time.Since(t0).Round(time.Millisecond))
	if all[len(all)-1] != "okphotos-20261231T030000Z.db.gz" {
		t.Fatalf("last %s", all[len(all)-1])
	}
	// 7 days (Dec 25-31), the newest of the 4 most recent ISO weeks (Dec 31, 27, 20, 13: Dec 31
	// 2026 is a Thursday), the newest of the 12 most recent months (the last day of Jan-Dec 2026).
	var want []string
	for d := 25; d <= 31; d++ {
		want = append(want, fmt.Sprintf("okphotos-202612%02dT030000Z.db.gz", d))
	}
	want = append(want, "okphotos-20261220T030000Z.db.gz", "okphotos-20261213T030000Z.db.gz")
	for m := time.January; m <= time.November; m++ {
		last := time.Date(2026, m+1, 0, 3, 0, 0, 0, time.UTC)
		want = append(want, SnapshotName(last))
	}
	sort.Strings(want)
	var got []string
	for _, g := range rootFiles(t, e.rootDir) {
		if _, ok := ParseSnapshotName(g); ok {
			got = append(got, g)
		}
	}
	if strings.Join(got, "\n") != strings.Join(want, "\n") {
		t.Fatalf("after two years the root holds\n%s\nwant\n%s", strings.Join(got, "\n"), strings.Join(want, "\n"))
	}
	if len(got) != 20 {
		t.Fatalf("%d kept", len(got))
	}
	// The catalog's rows follow the root.
	rows, err := catalogRows(ctx, e.cat)
	if err != nil {
		t.Fatal(err)
	}
	if len(rows) != 20 {
		t.Fatalf("%d rows", len(rows))
	}
	for _, r := range rows {
		if r.State != StateOK {
			t.Fatalf("row %+v", r)
		}
	}
	checkI6(t, e.rootDir)
	e.checkClean()
}

// Retention never removes the snapshot the manifest names, even when a newer unverified file
// of the same day is on the root, and removes a damaged unverified file instead of keeping it.
func TestRetentionChecksUnverifiedFiles(t *testing.T) {
	e := newEnv(t, envOpts{retention: &Retention{Daily: 2}})
	a := e.run().Snapshot.Name // day 1
	e.clock.Add(24 * time.Hour)
	b := e.run().Snapshot.Name // day 2
	// An interrupted run on day 2 left a newer, damaged file (it is not recorded as verified).
	e.clock.Add(time.Hour)
	bad := SnapshotName(e.clock.Now())
	writeRootFile(t, e.rootDir, bad, []byte("not gzip"))
	e.clock.Add(23 * time.Hour)
	c := e.run() // day 3: keep the newest of days 3 and 2; the damaged file must not stand for day 2
	if strings.Join(c.Pruned, ",") != strings.Join([]string{bad, a}, ",") {
		t.Fatalf("pruned %v, want %s and %s", c.Pruned, bad, a)
	}
	got := rootFiles(t, e.rootDir)
	if strings.Join(got, ",") != strings.Join([]string{"latest.json", b, c.Snapshot.Name}, ",") {
		t.Fatalf("root %v", got)
	}
}
