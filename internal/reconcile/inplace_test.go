package reconcile_test

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"os"
	"strings"
	"testing"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// sidecarFor writes the JSON of a sidecar for bytes b (the format of STORAGE.md 9).
func sidecarFor(name string, b []byte, metaRev int, rating int, flag, label string, keywords []string, edit string) []byte {
	sum := sha256.Sum256(b)
	kw := `[]`
	if len(keywords) > 0 {
		kw = `["` + strings.Join(keywords, `","`) + `"]`
	}
	if edit == "" {
		edit = "null"
	}
	return []byte(fmt.Sprintf(`{"format":"okphotos-sidecar","version":1,"sha256":%q,"size":%d,"name":%q,"meta_rev":%d,
"marks":{"rating":%d,"flag":%q,"label":%q},"keywords":%s,"edit_rev":1,"edit":%s,"captured_at":null,"captured_offset":null,
"imported_at":"2026-11-01T10:00:00Z","written_at":"2026-11-02T10:00:00Z","unknown_field":true}`,
		hex.EncodeToString(sum[:]), len(b), name, metaRev, rating, flag, label, kw, edit))
}

// TestAddInPlace: files dropped into the tier roots by hand are catalogued where they are,
// without being copied (same inode and mtime, no second file, nothing written to a root but
// the sidecars the design calls for), with their sidecars' marks as stored (R5), duplicate and
// damaged-file detection, the tier rule (R4) for a picked file without a sidecar, and RAW+JPEG
// stacks.
func TestAddInPlace(t *testing.T) {
	e := openEnv(t, clone(t), envOpts{})
	ctx := ctxT(t)
	s := content("S.DNG")
	u := content("U.DNG")
	drop := map[string][]byte{
		"working:2026/new/X.DNG":          content("X.DNG"),
		"working:2026/new/X.JPG":          content("X.JPG"),
		"picked:2026/new/P.DNG":           content("P.DNG"),
		"picked:2026/new/S.DNG":           s,
		"picked:2026/new/S.DNG.okp":       sidecarFor("S.DNG", s, 5, 4, "pick", "green", []string{"pier"}, `{"v":1,"exposure":0.5}`),
		"working:2026/new/U.DNG":          u,
		"working:2026/new/U.DNG.okp":      sidecarFor("U.DNG", u, 3, 4, "none", "none", nil, ""),
		"working:2026/kyoto/DUP.DNG":      content("C.DNG"),
		"working:2026/new/EMPTY.DNG":      {},
		"working:2026/new/._X.DNG":        []byte("apple double"),
		"working:2026/new/.X.DNG.part-77": []byte("half"),
		"working:TOP.DNG":                 content("TOP.DNG"),
	}
	for k, b := range drop {
		role, rel, _ := strings.Cut(k, ":")
		writeFile(t, e.abs(role, rel), b)
	}
	before, err := e.Snapshots()
	must(t, err)

	res, err := e.R.AddInPlace(ctx, reconcile.InPlaceRequest{}, nil)
	must(t, err)
	if res.Added != 5 || res.Known != 7 || len(res.Damaged) != 1 || res.Damaged[0].Damaged != "empty" || len(res.Failed) != 1 {
		t.Fatalf("result %s", asJSON(res))
	}
	if res.Failed[0].Rel != "TOP.DNG" {
		t.Errorf("failed %v", res.Failed)
	}

	// Not copied: every file is where it was, the same file (inode, mtime), and nothing new.
	after, err := e.Snapshots()
	must(t, err)
	for role := range before {
		if g := storagetest.Gained(before[role], after[role]); len(g) > 0 {
			t.Errorf("%s gained %v", role, g)
		}
		for rel, fi := range before[role] {
			if after[role][rel] != fi {
				t.Errorf("%s:%s changed: %+v → %+v", role, rel, fi, after[role][rel])
			}
		}
	}

	check := func(name, tier, stored string, rating int, flag, label string) {
		t.Helper()
		a := e.asset(t, name)
		if a.Tier != tier || a.StoredPath != stored || a.Rating != rating || a.Flag != flag || a.Label != label || a.StoredVerifiedAt == "" {
			t.Errorf("%s: %s:%s rating %d flag %s label %s verified %q", name, a.Tier, a.StoredPath, a.Rating, a.Flag, a.Label, a.StoredVerifiedAt)
		}
	}
	check("X.DNG", "working", "2026/new/X.DNG", 0, "none", "none")
	check("P.DNG", "picked", "2026/new/P.DNG", 0, "pick", "none") // R4: the picked root holds picks
	check("S.DNG", "picked", "2026/new/S.DNG", 4, "pick", "green")
	check("U.DNG", "working", "2026/new/U.DNG", 4, "none", "none") // starred, unpicked on purpose (R5)
	if a := e.asset(t, "S.DNG"); a.MetaRev != 5 || a.SidecarRevStored != 5 || !a.Edited {
		t.Errorf("S.DNG meta_rev %d sidecar rev %d edited %v", a.MetaRev, a.SidecarRevStored, a.Edited)
	}
	x, xj := e.asset(t, "X.DNG"), e.asset(t, "X.JPG")
	if x.StackID == 0 || x.StackID != xj.StackID || !x.StackTop || xj.StackTop {
		t.Errorf("X pair not stacked RAW on top: %d/%v %d/%v", x.StackID, x.StackTop, xj.StackID, xj.StackTop)
	}
	if e.hasAsset(t, "DUP.DNG") || e.hasAsset(t, "EMPTY.DNG") || e.hasAsset(t, "._X.DNG") {
		t.Error("a duplicate, an empty file or an ignored name was catalogued")
	}

	// The plan: a sidecar for P (its pick is not on the root yet), nothing else.
	p, err := e.Eng.Plan(ctx)
	must(t, err)
	if p.Totals.Count != 1 || p.Group(storage.KindSidecarPut).Count != 1 {
		t.Errorf("plan after add in place: %s", asJSON(p.Groups))
	}

	// Again: everything is known, nothing is read twice.
	res2, err := e.R.AddInPlace(ctx, reconcile.InPlaceRequest{}, nil)
	must(t, err)
	if res2.Added != 0 || res2.Known != 12 {
		t.Errorf("second run %s", asJSON(res2))
	}

	// Apply: only the sidecar the design calls for is written.
	for _, rel := range []string{"2026/kyoto/DUP.DNG", "2026/new/EMPTY.DNG", "2026/new/._X.DNG", "2026/new/.X.DNG.part-77", "TOP.DNG"} {
		must(t, os.Remove(e.abs("working", rel)))
		delete(before["working"], rel)
	}
	e.converge(t, storagetest.FileRules{Before: before})
	final, err := e.Snapshots()
	must(t, err)
	if g := storagetest.Gained(before["picked"], final["picked"]); len(g) != 1 || g[0] != "2026/new/P.DNG.okp" {
		t.Errorf("picked gained %v, want only P's sidecar", g)
	}
	if g := storagetest.Gained(before["working"], final["working"]); len(g) != 0 {
		t.Errorf("working gained %v", g)
	}
}

// TestAddInPlaceScope: a folder and a tier limit the walk; an offline root is refused; a bad
// folder is a 400.
func TestAddInPlaceScope(t *testing.T) {
	e := openEnv(t, clone(t), envOpts{})
	ctx := ctxT(t)
	writeFile(t, e.abs("working", "2026/a/A1.DNG"), content("A1"))
	writeFile(t, e.abs("working", "2026/b/B1.DNG"), content("B1"))
	writeFile(t, e.abs("picked", "2026/a/A2.DNG"), content("A2"))
	working := "working"
	res, err := e.R.AddInPlace(ctx, reconcile.InPlaceRequest{Folder: "2026/a", Tier: &working}, nil)
	must(t, err)
	if res.Added != 1 || !e.hasAsset(t, "A1.DNG") || e.hasAsset(t, "B1.DNG") || e.hasAsset(t, "A2.DNG") {
		t.Errorf("scoped add: %s", asJSON(res))
	}
	res, err = e.R.AddInPlace(ctx, reconcile.InPlaceRequest{Folder: "2026/nothing-here"}, nil)
	must(t, err)
	if res.Added != 0 {
		t.Errorf("missing folder: %s", asJSON(res))
	}
	for _, f := range []string{"/abs", "a/../b", ".okphotos/trash", "x/"} {
		_, err := e.R.AddInPlace(ctx, reconcile.InPlaceRequest{Folder: f}, nil)
		if st, code, extra, _ := reconcile.ErrorCode(err); st != 400 || code != "bad_request" || extra["param"] != "folder" {
			t.Errorf("folder %q: %v", f, err)
		}
	}
	bad := "backup"
	if _, err := e.R.AddInPlace(ctx, reconcile.InPlaceRequest{Tier: &bad}, nil); err == nil {
		t.Error("tier backup accepted")
	}
	must(t, e.FPicked.Add(fsx.Fault{Kind: fsx.FaultForeignMarker, Step: "marker"}))
	time.Sleep(50 * time.Millisecond) // past the cached marker check
	res, err = e.R.AddInPlace(ctx, reconcile.InPlaceRequest{}, nil)
	if st, code, extra, _ := reconcile.ErrorCode(err); st != 503 || code != "root_offline" || extra["root"] != "picked" {
		t.Errorf("foreign picked root: %v %v", res, err)
	}
	if e.hasAsset(t, "A2.DNG") || e.hasAsset(t, "B1.DNG") {
		t.Error("something was added while a root was refused")
	}
}

func TestAddInPlaceAfterTrash(t *testing.T) {
	e := openEnv(t, clone(t), envOpts{})
	ctx := ctxT(t)
	data := content("reimport.dng")
	add := func(name string) *reconcile.InPlaceResult {
		t.Helper()
		writeFile(t, e.abs("working", "reimport/"+name), data)
		res, err := e.R.AddInPlace(ctx, reconcile.InPlaceRequest{Folder: "reimport"}, nil)
		must(t, err)
		return res
	}
	if res := add("first.dng"); res.Added != 1 {
		t.Fatalf("first add: %s", asJSON(res))
	}
	old := e.asset(t, "first.dng")
	must(t, e.Trash(ctx, true, old.ID))
	if res := add("second.dng"); res.Added != 1 || len(res.Failed) != 0 {
		t.Fatalf("add after trash: %s", asJSON(res))
	}
	fresh := e.asset(t, "second.dng")
	if fresh.FileSHA256() != old.FileSHA256() || fresh.SHA256 == old.SHA256 || fresh.TrashedAt != "" {
		t.Fatalf("unexpected re-import: %+v", fresh)
	}
	if res := add("third.dng"); res.Added != 0 || res.Known != 3 {
		t.Fatalf("did not recognize live copy: %s", asJSON(res))
	}
}
