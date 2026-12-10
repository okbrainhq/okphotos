package storagetest

import (
	"context"
	"fmt"
	"time"

	"okphotos/internal/storage"
)

// GateFolder and the names below are the photos of the gate scenario. All names are invented.
const (
	GateFolder = "2026/2026-12 Kyoto"
	MoveFolder = "2026/2026-12 Osaka"
)

// BuildScenario builds the library the crash matrix starts from, under dir, and closes it. It
// has every operation kind waiting, each in the variants that have their own steps:
//
//	store        new1.DNG, new2.DNG (damaged and flagged pick: it must stay in the working tier)
//	promote      promo1.DNG (2.5 MiB, three write blocks; has a sidecar on the working root that
//	             the release must remove; keywords and an edit), promo2.DNG (no sidecar before)
//	demote       demo1.DNG (in the picked tier with a sidecar, unpicked, still starred)
//	move         move1.DNG (working, with a sidecar, and an edit: move then sidecar_put),
//	             move2.DNG (picked, with a sidecar), restore1.DNG (out of the trash, with sidecar)
//	sidecar_put  side1.DNG (first sidecar), side2.DNG (metadata back to default: the sidecar
//	             goes), side3.DNG (sidecar replaced), move1.DNG and, once stored, new2.DNG
//	trash        trash1.DNG (working, with sidecar), trash2.DNG (picked, with sidecar)
//
// keep1.DNG (working) and keep2.DNG (picked) have nothing to do and must not be touched.
// The stores are not in ops yet: the worker's script creates them, as an import would.
func BuildScenario(ctx context.Context, dir string) (Layout, error) {
	layout, err := Create(dir)
	if err != nil {
		return layout, err
	}
	return layout, BuildScenarioIn(ctx, layout, Options{})
}

// BuildScenarioIn builds the scenario of BuildScenario in a new, empty scratch library made
// by Create or CreateWithRoots, opened with o, and closes it. `make test-roots` builds it on
// the real mounts (with the production watchdog time in o).
func BuildScenarioIn(ctx context.Context, layout Layout, o Options) error {
	lib, err := layout.Open(o)
	if err != nil {
		return err
	}
	defer lib.Close()
	if err := lib.Eng.Start(ctx); err != nil {
		return err
	}
	names := []string{"promo1", "promo2", "demo1", "move1", "move2", "side1", "side2", "side3", "trash1", "trash2", "restore1", "keep1", "keep2"}
	var photos []Photo
	for i, n := range names {
		size := 3000 + 7919*i
		if n == "promo1" {
			size = 2*fsxBlock + fsxBlock/2 + 17
		}
		photos = append(photos, Photo{Folder: GateFolder, Name: n + ".DNG", Data: Content(uint64(100+i), size)})
	}
	ids, err := lib.ImportStored(ctx, photos...)
	if err != nil {
		return err
	}
	id := map[string]int64{}
	for i, n := range names {
		id[n] = ids[i]
	}
	step := func(errs ...error) error {
		for _, err := range errs {
			if err != nil {
				return err
			}
		}
		return nil
	}
	// The base state: some photos picked and promoted, some with sidecars, one in the trash.
	if err := step(
		lib.Label(ctx, id["promo1"], "red"),
		lib.Rate(ctx, id["demo1"], 3),
		lib.Flag(ctx, id["keep2"], "pick"),
		lib.Label(ctx, id["move1"], "blue"),
		lib.Flag(ctx, id["move2"], "pick"),
		lib.Label(ctx, id["side2"], "green"),
		lib.Label(ctx, id["side3"], "yellow"),
		lib.Label(ctx, id["trash1"], "purple"),
		lib.Flag(ctx, id["trash2"], "pick"),
		lib.Label(ctx, id["restore1"], "red"),
	); err != nil {
		return err
	}
	if _, err := lib.ApplyAll(ctx); err != nil {
		return err
	}
	if err := lib.Trash(ctx, true, id["restore1"]); err != nil {
		return err
	}
	if _, err := lib.ApplyAll(ctx); err != nil {
		return err
	}
	if bad := lib.CheckConverged(ctx, nil); len(bad) > 0 {
		return fmt.Errorf("the base state of the scenario did not converge: %v", bad)
	}
	// What the owner did since: the desired state the gate's batch has to reach.
	if _, _, err := lib.Cat.UpdateAssetKeywords(ctx, []int64{id["promo1"]}, []string{"kyoto", "temple"}, nil); err != nil {
		return err
	}
	if err := step(
		lib.Rate(ctx, id["promo1"], 4),
		lib.Edit(ctx, id["promo1"], 0.35),
		lib.Flag(ctx, id["promo2"], "pick"),
		lib.Flag(ctx, id["demo1"], "none"),
		lib.MoveTo(ctx, MoveFolder, id["move1"], id["move2"]),
		lib.Edit(ctx, id["move1"], -0.5),
		lib.Edit(ctx, id["side1"], 1.0),
		lib.Label(ctx, id["side2"], "none"),
		lib.Label(ctx, id["side3"], "purple"),
		lib.Trash(ctx, true, id["trash1"], id["trash2"]),
		lib.Trash(ctx, false, id["restore1"]),
	); err != nil {
		return err
	}
	// Two files fresh from an import, in the inbox.
	if _, err := lib.Import(ctx, Photo{Folder: GateFolder, Name: "new1.DNG", Data: Content(201, 50000)}); err != nil {
		return err
	}
	n2, err := lib.Import(ctx, Photo{Folder: GateFolder, Name: "new2.DNG", Data: Content(202, 12345), Damaged: true})
	if err != nil {
		return err
	}
	if err := lib.Flag(ctx, n2, "pick"); err != nil {
		return err
	}
	return lib.Close()
}

const fsxBlock = 1 << 20

// Final is the state an asset must reach.
type Final struct {
	Tier    string
	Path    string // "" for a trashed asset (its trash path carries a date)
	Trashed bool
	Gone    bool // deleted from the catalog (after Empty trash)
}

// Expected is where every photo of the scenario must end, by name: the planned state. With
// emptied, the trash was emptied afterwards.
func Expected(emptied bool) map[string]Final {
	w, p := storage.RootWorking, storage.RootPicked
	at := func(tier, folder, name string) Final { return Final{Tier: tier, Path: folder + "/" + name} }
	m := map[string]Final{
		"promo1.DNG":   at(p, GateFolder, "promo1.DNG"),
		"promo2.DNG":   at(p, GateFolder, "promo2.DNG"),
		"demo1.DNG":    at(w, GateFolder, "demo1.DNG"),
		"move1.DNG":    at(w, MoveFolder, "move1.DNG"),
		"move2.DNG":    at(p, MoveFolder, "move2.DNG"),
		"side1.DNG":    at(w, GateFolder, "side1.DNG"),
		"side2.DNG":    at(w, GateFolder, "side2.DNG"),
		"side3.DNG":    at(w, GateFolder, "side3.DNG"),
		"restore1.DNG": at(w, GateFolder, "restore1.DNG"),
		"keep1.DNG":    at(w, GateFolder, "keep1.DNG"),
		"keep2.DNG":    at(p, GateFolder, "keep2.DNG"),
		"new1.DNG":     at(w, GateFolder, "new1.DNG"),
		"new2.DNG":     at(w, GateFolder, "new2.DNG"), // damaged: never promoted
		"trash1.DNG":   {Tier: w, Trashed: true},
		"trash2.DNG":   {Tier: p, Trashed: true},
	}
	if emptied {
		m["trash1.DNG"] = Final{Gone: true}
		m["trash2.DNG"] = Final{Gone: true}
	}
	return m
}

// CheckExpected compares the catalog with the planned state.
func (l *Lib) CheckExpected(ctx context.Context, want map[string]Final) []string {
	assets, err := l.Assets(ctx)
	if err != nil {
		return []string{"planned state: " + err.Error()}
	}
	var bad []string
	seen := map[string]bool{}
	for _, a := range assets {
		seen[a.Name] = true
		f, ok := want[a.Name]
		switch {
		case !ok:
			bad = append(bad, fmt.Sprintf("planned state: unexpected asset %s", a.Name))
		case f.Gone:
			bad = append(bad, fmt.Sprintf("planned state: %s should be gone from the catalog", a.Name))
		case f.Trashed:
			if !a.Trashed || a.Tier != f.Tier || !isTrash(a.StoredPath) {
				bad = append(bad, fmt.Sprintf("planned state: %s should be in the trash of %s, is at %s:%s", a.Name, f.Tier, a.Tier, a.StoredPath))
			}
		case a.Trashed || a.Tier != f.Tier || a.StoredPath != f.Path:
			bad = append(bad, fmt.Sprintf("planned state: %s should be at %s:%s, is at %s:%s (trashed %v)", a.Name, f.Tier, f.Path, a.Tier, a.StoredPath, a.Trashed))
		}
	}
	for name, f := range want {
		if !seen[name] && !f.Gone {
			bad = append(bad, fmt.Sprintf("planned state: %s is missing from the catalog", name))
		}
	}
	return bad
}

// Deadline is a context for one harness step.
func Deadline(d time.Duration) (context.Context, context.CancelFunc) {
	return context.WithTimeout(context.Background(), d)
}
