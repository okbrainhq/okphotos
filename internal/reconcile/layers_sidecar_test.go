package reconcile_test

import (
	"bytes"
	"encoding/json"
	"os"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/imaging"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// TestLayersSidecarRebuild verifies that an edit containing Develop brush layers is written to
// the .okp sidecar, parsed cleanly by storage.ParseSidecar, and restored byte-for-byte into a
// rebuilt catalog with valid parseable layer params.
func TestLayersSidecarRebuild(t *testing.T) {
	layout := clone(t)
	e := openEnv(t, layout, envOpts{})
	ctx := ctxT(t)

	a := e.asset(t, "A.DNG")
	rawEdit := `{"v":1,"exposure":0.75,"layers":[{"name":"Sky ☀️","visible":true,"adjustments":{"exposure":-0.5,"wb":{"mode":"custom","temp":6200,"tint":4}},"strokes":[{"erase":false,"size":0.25,"feather":0.6,"points":[[0.1,0.1],[0.9,0.2]]},{"erase":true,"size":0.1,"feather":0.2,"points":[[0.5,0.15]]}]}]}`
	canon, err := imaging.CanonicalParams([]byte(rawEdit), false)
	must(t, err)

	_, _, err = e.Cat.PutEdit(ctx, a.ID, catalog.EditWrite{Params: json.RawMessage(canon), Label: "Brush"})
	must(t, err)
	e.converge(t, storagetest.FileRules{})

	// Verify the .okp sidecar on disk carries the exact layers edit and parses cleanly.
	var scBuf bytes.Buffer
	_, _, err = e.Working.Fetch(storage.SidecarName(a.StoredPath), &scBuf)
	must(t, err)
	sc, err := storage.ParseSidecar(scBuf.Bytes())
	must(t, err)
	if sc.Edit == nil {
		t.Fatal("sidecar has nil edit")
	}
	scCanon, err := imaging.CanonicalParams(*sc.Edit, false)
	must(t, err)
	if !bytes.Equal(scCanon, canon) {
		t.Fatalf("sidecar edit mismatch:\ngot:  %s\nwant: %s", scCanon, canon)
	}
	must(t, e.Close())

	// Delete the catalog and rebuild purely from roots + sidecars.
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
	rep, err := reconcile.Rebuild(ctx, reconcile.RebuildConfig{
		Candidate: candidate,
		Working:   roots[fsx.RoleWorking],
		Picked:    roots[fsx.RolePicked],
		Cache:     c,
		Settings:  map[string]string{"library_id": layout.LibraryID},
	}, nil)
	must(t, err)
	if len(rep.Failed) != 0 {
		t.Fatalf("rebuild failed: %+v", rep.Failed)
	}

	rebuilt, err := catalog.Open(candidate, nil)
	must(t, err)
	defer rebuilt.Close()
	gotState := libraryState(t, rebuilt)
	gotA, ok := gotState[kyoto+"/A.DNG"]
	if !ok {
		t.Fatal("A.DNG missing from rebuilt catalog")
	}
	gotCanon, err := imaging.CanonicalParams([]byte(gotA.Edit), false)
	must(t, err)
	if !bytes.Equal(gotCanon, canon) {
		t.Fatalf("rebuilt catalog edit mismatch:\ngot:  %s\nwant: %s", gotCanon, canon)
	}
	if _, err := imaging.ParseParams([]byte(gotA.Edit)); err != nil {
		t.Fatalf("rebuilt edit failed ParseParams: %v", err)
	}
}
