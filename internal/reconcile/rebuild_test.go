package reconcile_test

import (
	"context"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/reconcile"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage/storagetest"
)

// assetState is what a rebuild must bring back of an asset.
type assetState struct {
	Folder, Name, Tier, Stored string
	Rating                     int
	Flag, Label                string
	WantTier                   string
	Edit                       string
	EditRev, MetaRev           int64
	Keywords                   string
	StackTop                   string // name of the top of its stack, "" when not stacked
	Damaged                    bool
}

func libraryState(t *testing.T, cat *catalog.Catalog) map[string]assetState {
	t.Helper()
	out := map[string]assetState{}
	err := cat.View(context.Background(), func(conn *sqlite.Conn) error {
		rows := conn.Query(`SELECT f.path, a.name, a.tier, a.stored_path, a.rating, a.flag, a.label, a.want_tier,
			ifnull(a.edit_json, ''), a.edit_rev, a.meta_rev,
			ifnull((SELECT group_concat(k.name, ',') FROM (SELECT k.name FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id
			        WHERE ak.asset_id = a.id ORDER BY k.name) k), ''),
			ifnull((SELECT t.name FROM assets t WHERE t.stack_id = a.stack_id AND t.stack_top = 1), ''), a.damaged
			FROM assets a JOIN folders f ON f.id = a.folder_id`)
		defer rows.Close()
		for rows.Next() {
			s := assetState{Folder: rows.Text(0), Name: rows.Text(1), Tier: rows.Text(2), Stored: rows.Text(3), Rating: rows.Int(4),
				Flag: rows.Text(5), Label: rows.Text(6), WantTier: rows.Text(7), Edit: rows.Text(8), EditRev: rows.Int64(9),
				MetaRev: rows.Int64(10), Keywords: rows.Text(11), StackTop: rows.Text(12), Damaged: rows.Int64(13) != 0}
			out[s.Folder+"/"+s.Name] = s
		}
		return rows.Err()
	})
	must(t, err)
	return out
}

// TestRebuildCatalog is the done-when of PLAN 11 (B7): with the catalog deleted, a scan of the
// roots and their sidecars rebuilds every photo with its marks and edits, including a starred
// photo that was unpicked on purpose (the sidecar, not R1, is the truth), keywords, folders and
// a RAW+JPEG stack; the rebuilt library has nothing to do, its files untouched.
func TestRebuildCatalog(t *testing.T) {
	layout := clone(t)
	e := openEnv(t, layout, envOpts{})
	ctx := ctxT(t)
	ids, err := e.ImportStored(ctx,
		storagetest.Photo{Folder: osaka, Name: "G.DNG", Data: content("G.DNG")},
		storagetest.Photo{Folder: osaka, Name: "G.JPG", Data: content("G.JPG")})
	must(t, err)
	must(t, e.Cat.Update(ctx, func(tx *catalog.Tx) error { return tx.SetStack(ids[0], ids[1]) }))
	must(t, e.Rate(ctx, ids[0], 2))
	must(t, e.Edit(ctx, ids[0], -0.25))
	must(t, e.Edit(ctx, ids[0], -0.5)) // edit history: two revisions
	e.converge(t, storagetest.FileRules{})
	want := libraryState(t, e.Cat)
	if d := want[kyoto+"/D.DNG"]; d.Rating != 4 || d.Flag != "none" || d.Tier != "working" {
		t.Fatalf("D is not a starred photo unpicked on purpose: %+v", d)
	}
	before, err := layout.Snapshots()
	must(t, err)
	must(t, e.Close())

	// The catalog is lost.
	for _, suf := range []string{"", "-wal", "-shm"} {
		os.Remove(layout.CatalogPath() + suf)
	}

	roots := map[fsx.Role]*fsx.Faulty{}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		cfg, err := layout.RootConfig(role)
		must(t, err)
		cfg.MarkerTTL = 20 * time.Millisecond
		roots[role], err = fsx.NewFaulty(cfg, fsx.FaultPlan{})
		must(t, err)
	}
	c, err := cache.Open(cache.Config{Dir: layout.CacheDir(), Caps: map[cache.Kind]int64{cache.Originals: cache.Unlimited}})
	must(t, err)
	candidate := layout.CatalogPath() + ".rebuild"
	rep, err := reconcile.Rebuild(ctx, reconcile.RebuildConfig{Candidate: candidate, Working: roots[fsx.RoleWorking],
		Picked: roots[fsx.RolePicked], Cache: c, Settings: map[string]string{"library_id": layout.LibraryID}}, nil)
	must(t, err)
	if rep.Assets != len(want) || rep.SidecarsUsed != 6 || len(rep.NoSidecar) != 2 || len(rep.Failed) != 0 ||
		len(rep.Duplicates) != 0 || rep.Stacks != 1 || len(rep.NotRecovered) == 0 {
		t.Errorf("report %s", asJSON(rep))
	}
	replaced, err := reconcile.InstallCandidate(layout.CatalogPath(), candidate, time.Now())
	must(t, err)
	if replaced != "" {
		t.Errorf("replaced %q with no catalog there", replaced)
	}

	e2 := openEnv(t, layout, envOpts{})
	got := libraryState(t, e2.Cat)
	for k, w := range want {
		g, ok := got[k]
		if !ok {
			t.Errorf("%s was not rebuilt", k)
			continue
		}
		if w.Edit != "" {
			// The history is gone (only the current edit comes back), the revision is kept.
			if g.EditRev != w.EditRev {
				t.Errorf("%s edit rev %d, want %d", k, g.EditRev, w.EditRev)
			}
		}
		if g != w {
			t.Errorf("%s\n rebuilt %+v\n    want %+v", k, g, w)
		}
	}
	if len(got) != len(want) {
		t.Errorf("rebuilt %d assets, want %d", len(got), len(want))
	}
	// Nothing to do: the roots reflect the rebuilt catalog, and nothing was written.
	p, err := e2.Eng.Plan(ctx)
	must(t, err)
	if p.Totals.Count != 0 {
		t.Errorf("plan after rebuild: %s", asJSON(p.Groups))
	}
	noViolations(t, "converged", e2.CheckConverged(ctx, before))
	after, err := layout.Snapshots()
	must(t, err)
	for role := range before {
		if g := storagetest.Gained(before[role], after[role]); len(g) > 0 {
			t.Errorf("%s gained %v", role, g)
		}
	}
	if res := e2.verify(t, reconcile.DepthDeep); res.Findings.Total() != 0 {
		t.Errorf("deep verify after rebuild: %+v", res.Findings)
	}
	// The history has the current edit as its one entry.
	g := e2.asset(t, "G.DNG")
	hist, err := e2.Cat.EditHistory(ctx, g.ID, 10)
	must(t, err)
	if len(hist) != 1 || hist[0].Rev != g.EditRev {
		t.Errorf("history %+v", hist)
	}
}

// TestRebuildEdgeCases: a sidecar for other bytes, a newer sidecar version, the same photo in
// both tiers, a name clash across tiers, an empty file, a picked file without a sidecar.
func TestRebuildEdgeCases(t *testing.T) {
	dir := t.TempDir()
	layout, err := storagetest.Create(filepath.Join(dir, "lib"))
	must(t, err)
	put := func(role, rel string, b []byte) { writeFile(t, filepath.Join(layout.RootDir(role), rel), b) }
	h := content("H.DNG")
	put("working", "x/H.DNG", h)
	put("working", "x/H.DNG.okp", sidecarFor("H.DNG", content("other"), 4, 5, "pick", "red", nil, "")) // other bytes
	k := content("K.DNG")
	put("working", "x/K.DNG", k)
	put("working", "x/K.DNG.okp", []byte(strings.Replace(string(sidecarFor("K.DNG", k, 2, 1, "pick", "none", nil, "")), `"version":1`, `"version":9`, 1)))
	dup := content("DUP.DNG")
	put("working", "x/DUP.DNG", dup)
	put("picked", "x/DUP.DNG", dup)
	put("picked", "x/DUP.DNG.okp", sidecarFor("DUP.DNG", dup, 3, 2, "pick", "none", nil, ""))
	put("working", "y/SAME.DNG", content("same-w"))
	put("picked", "y/same.dng", content("same-p"))
	put("picked", "y/PIK.DNG", content("PIK.DNG"))
	put("working", "y/EMPTY.DNG", nil)

	roots := map[fsx.Role]*fsx.Faulty{}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		cfg, err := layout.RootConfig(role)
		must(t, err)
		roots[role], err = fsx.NewFaulty(cfg, fsx.FaultPlan{})
		must(t, err)
	}
	c, err := cache.Open(cache.Config{Dir: layout.CacheDir()})
	must(t, err)
	rep, err := reconcile.Rebuild(ctxT(t), reconcile.RebuildConfig{Candidate: layout.CatalogPath(), Working: roots[fsx.RoleWorking],
		Picked: roots[fsx.RolePicked], Cache: c}, nil)
	must(t, err)
	if rep.Assets != 6 || len(rep.Duplicates) != 1 || len(rep.Renamed) != 1 || len(rep.Damaged) != 1 || rep.SidecarsUsed != 1 {
		t.Errorf("report %s", asJSON(rep))
	}
	if rep.LibraryID != layout.LibraryID {
		t.Errorf("library id %q", rep.LibraryID)
	}
	var reasons []string
	for _, f := range rep.NoSidecar {
		reasons = append(reasons, f.Path+": "+f.Reason)
	}
	sort.Strings(reasons)
	if asJSON(reasons) != asJSON([]string{"x/H.DNG: the sidecar is other_file", "x/K.DNG: the sidecar is newer_version",
		"y/PIK.DNG: no sidecar", "y/SAME.DNG: no sidecar"}) && !strings.Contains(asJSON(reasons), "same.dng") {
		t.Errorf("no sidecar: %v", reasons)
	}
	e := openEnv(t, layout, envOpts{})
	st := libraryState(t, e.Cat)
	if d := st["x/DUP.DNG"]; d.Tier != "picked" || d.Rating != 2 || d.Flag != "pick" {
		t.Errorf("DUP: %+v (the copy in the tier its flag asks for is kept)", d)
	}
	if p := st["y/PIK.DNG"]; p.Flag != "pick" || p.WantTier != "picked" || p.MetaRev != 1 {
		t.Errorf("PIK: %+v", p)
	}
	if h := st["x/H.DNG"]; h.Rating != 0 || h.Flag != "none" {
		t.Errorf("H took the marks of another file's sidecar: %+v", h)
	}
	// The sidecar of a newer version is left as it is.
	b, err := os.ReadFile(filepath.Join(layout.RootDir("working"), "x/K.DNG.okp"))
	must(t, err)
	if !strings.Contains(string(b), `"version":9`) {
		t.Error("the newer sidecar was rewritten")
	}
	// The second copy of DUP is a both_tiers finding for verify.
	res := e.verify(t, reconcile.DepthQuick)
	if res.Findings.BothTiers != 1 {
		t.Errorf("verify after rebuild: %+v", res.Findings)
	}
}
