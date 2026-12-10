package storage_test

import (
	"errors"
	"testing"

	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// The gate scenario builds, and one clean pass over it converges to the planned state.
func TestScenarioCleanRun(t *testing.T) {
	ctx := ctxT(t)
	layout, err := storagetest.BuildScenario(ctx, t.TempDir())
	must(t, err)
	lib := openLib(t, layout, storagetest.Options{})
	before, err := layout.Snapshots()
	must(t, err)
	for _, a := range mustAssets(t, lib) {
		if a.Tier == "" {
			if _, err := lib.Eng.Store(ctx, a.ID); err != nil && !errors.Is(err, storage.ErrConflict) {
				t.Fatal(err) // (the startup recovery makes the same store operations)
			}
		}
	}
	must(t, lib.Eng.WaitIdle(ctx))
	wantPlan(t, lib, "promote=2 demote=1(held) move=3 sidecar_put=5 trash=2")
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	noViolations(t, "converged", lib.CheckConverged(ctx, before))
	noViolations(t, "planned state", lib.CheckExpected(ctx, storagetest.Expected(false)))
	converged(t, lib)
}

func mustAssets(t *testing.T, lib *storagetest.Lib) []storagetest.AssetRow {
	t.Helper()
	as, err := lib.Assets(ctxT(t))
	must(t, err)
	return as
}
