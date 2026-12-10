package catalog_test

import (
	"context"
	"encoding/json"
	"errors"
	"reflect"
	"strconv"
	"strings"
	"testing"

	"okphotos/internal/catalog"
)

func TestFolders(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	y, err := c.CreateFolder(ctx, 0, "2026")
	if err != nil {
		t.Fatal(err)
	}
	k, err := c.CreateFolder(ctx, y.ID, "2026-12 Kyoto")
	if err != nil {
		t.Fatal(err)
	}
	d1, err := c.CreateFolder(ctx, k.ID, "day1")
	if err != nil {
		t.Fatal(err)
	}
	if d1.Path != "2026/2026-12 Kyoto/day1" || d1.ParentID != k.ID {
		t.Fatalf("day1 %+v", d1)
	}
	a1 := insertAsset(t, c, k.ID, "L1000123.DNG")
	insertAsset(t, c, d1.ID, "L1000124.DNG")
	tr := insertAsset(t, c, d1.ID, "L1000125.DNG")
	if _, err := c.SetTrashed(ctx, []int64{tr}, true, true); err != nil {
		t.Fatal(err)
	}
	fs, total, err := c.Folders(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if total != 2 || len(fs) != 3 {
		t.Fatalf("total %d folders %+v", total, fs)
	}
	got := map[string][2]int64{}
	for _, f := range fs {
		got[f.Path] = [2]int64{f.Count, f.CountRecursive}
	}
	want := map[string][2]int64{"2026": {0, 2}, "2026/2026-12 Kyoto": {1, 2}, "2026/2026-12 Kyoto/day1": {1, 1}}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("counts %v", got)
	}
	// names: case-insensitive siblings, rules of API.md 4.2
	if _, err := c.CreateFolder(ctx, y.ID, "2026-12 KYOTO"); !isConflict(err, "folder_exists") {
		t.Errorf("sibling case clash: %v", err)
	}
	if _, err := c.CreateFolder(ctx, 0, "2026"); !isConflict(err, "folder_exists") {
		t.Errorf("top-level clash: %v", err)
	}
	for _, bad := range []string{"", ".", "..", ".hidden", "a/b", " lead", "trail ", "tab\tname", strings.Repeat("x", 256)} {
		if _, err := c.CreateFolder(ctx, 0, bad); !isParam(err, "name") {
			t.Errorf("name %q: %v", bad, err)
		}
	}
	if _, err := c.CreateFolder(ctx, 999, "x"); !errors.Is(err, catalog.ErrNotFound) {
		t.Errorf("unknown parent: %v", err)
	}
	// rename rewrites the paths below and every want_path
	k2, n, err := c.RenameFolder(ctx, k.ID, "2026-12 Kyoto trip")
	if err != nil {
		t.Fatal(err)
	}
	if n != 3 || k2.Path != "2026/2026-12 Kyoto trip" || k2.CountRecursive != 2 {
		t.Fatalf("rename: %+v affected %d", k2, n)
	}
	if f, _ := c.Folder(ctx, d1.ID); f.Path != "2026/2026-12 Kyoto trip/day1" {
		t.Fatalf("child path %q", f.Path)
	}
	a := asset(t, c, a1)
	if a.WantPath != "2026/2026-12 Kyoto trip/L1000123.DNG" || a.PlanKind() != "move" || a.StoredPath != "2026/2026-12 Kyoto/L1000123.DNG" {
		t.Fatalf("asset after rename: want %q stored %q plan %q", a.WantPath, a.StoredPath, a.PlanKind())
	}
	// case-only rename of itself is allowed
	if _, _, err := c.RenameFolder(ctx, k.ID, "2026-12 KYOTO TRIP"); err != nil {
		t.Fatalf("case-only rename: %v", err)
	}
	// move: not into itself or below it
	if _, _, err := c.MoveFolder(ctx, k.ID, d1.ID); !isParam(err, "parent_id") {
		t.Errorf("move into child: %v", err)
	}
	if _, _, err := c.MoveFolder(ctx, k.ID, k.ID); !isParam(err, "parent_id") {
		t.Errorf("move into itself: %v", err)
	}
	m, n, err := c.MoveFolder(ctx, d1.ID, 0)
	if err != nil {
		t.Fatal(err)
	}
	if m.Path != "day1" || m.ParentID != 0 || n != 2 {
		t.Fatalf("move to top: %+v %d", m, n)
	}
	if _, _, err := c.MoveFolder(ctx, y.ID, 0); err != nil {
		t.Fatalf("move to own parent is a no-op: %v", err)
	}
	other, _ := c.CreateFolder(ctx, y.ID, "day1")
	if _, _, err := c.MoveFolder(ctx, d1.ID, y.ID); !isConflict(err, "folder_exists") {
		t.Errorf("move onto a sibling name: %v", err)
	}
	// delete: only empty folders (trashed assets count)
	if _, err := c.DeleteFolder(ctx, d1.ID); !isConflict(err, "folder_not_empty") {
		t.Errorf("delete with assets: %v", err)
	}
	if _, err := c.DeleteFolder(ctx, y.ID); !isConflict(err, "folder_not_empty") {
		t.Errorf("delete with subfolders: %v", err)
	}
	if f, err := c.DeleteFolder(ctx, other.ID); err != nil || f.ID != other.ID {
		t.Errorf("delete empty: %+v %v", f, err)
	}
	if _, err := c.DeleteFolder(ctx, other.ID); !errors.Is(err, catalog.ErrNotFound) {
		t.Errorf("delete twice: %v", err)
	}
	// EnsureFolderPath matches existing segments case-insensitively
	var e catalog.Folder
	if err := c.Update(ctx, func(tx *catalog.Tx) error {
		var err error
		e, err = tx.EnsureFolderPath("2026/2026-12 kyoto TRIP/new/deeper")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if e.Path != "2026/2026-12 KYOTO TRIP/new/deeper" {
		t.Fatalf("ensure %q", e.Path)
	}
	if byPath, err := c.FolderByPath(ctx, e.Path); err != nil || byPath.ID != e.ID {
		t.Fatalf("by path %+v %v", byPath, err)
	}
}

func isConflict(err error, code string) bool {
	var ce *catalog.ConflictError
	return errors.As(err, &ce) && ce.Code == code && errors.Is(err, catalog.ErrConflict)
}

func isParam(err error, param string) bool {
	var pe *catalog.ParamError
	return errors.As(err, &pe) && pe.Param == param
}

func TestInsertAndGetAsset(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "2026/import")
	sha := uniqueSHA()
	id, err := c.InsertAsset(ctx, catalog.NewAsset{
		SHA256: sha, Size: 85012480, Kind: "raw", FolderID: f.ID, Name: "L1000123.DNG",
		CapturedAt: "2026-12-03T09:14:22", CapturedOffset: "+09:00", Make: " LEICA ", Model: "Q-TEST ",
		Lens: "----", ISO: 200, Shutter: 0.004, Aperture: 1.7, Focal: 28, Width: 8368, Height: 5584,
		EmbeddedWidth: 1616, EmbeddedHeight: 1080, SourcePath: "/media/card/L1000123.DNG", ImportID: "i_00007",
	})
	if err != nil {
		t.Fatal(err)
	}
	a := asset(t, c, id)
	if a.SHA256 != sha || a.Tier != "" || a.LocalState != "inbox" || a.WantTier != "working" || a.WantPath != "2026/import/L1000123.DNG" ||
		a.Model != "Q-TEST" || a.Make != "LEICA" || a.Lens != "" || a.Orientation != 1 || a.MetaRev != 0 || a.ImportedAt != "2026-12-10T08:00:00Z" ||
		a.CapturedOffset != "+09:00" || a.EmbeddedWidth != 1616 || a.DevelopReason != "" || a.ImportID != "i_00007" {
		t.Fatalf("asset %+v", a)
	}
	if a.Pending == nil || a.Pending.Kind != "store" {
		t.Fatalf("an asset in the inbox waits for its store: %+v", a.Pending)
	}
	if b, err := c.AssetBySHA(ctx, sha); err != nil || b.ID != id {
		t.Fatalf("by sha %v", err)
	}
	if _, err := c.AssetBySHA(ctx, uniqueSHA()); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown sha %v", err)
	}
	// duplicates and name clashes
	_, err = c.InsertAsset(ctx, catalog.NewAsset{SHA256: sha, Kind: "raw", FolderID: f.ID, Name: "other.dng"})
	if !isConflict(err, "duplicate") {
		t.Fatalf("duplicate sha: %v", err)
	}
	_, err = c.InsertAsset(ctx, catalog.NewAsset{SHA256: uniqueSHA(), Kind: "jpeg", FolderID: f.ID, Name: "l1000123.dng"})
	if !isConflict(err, "conflict") {
		t.Fatalf("case-folded name clash: %v", err)
	}
	for _, bad := range []catalog.NewAsset{
		{SHA256: uniqueSHA(), Kind: "tiff", FolderID: f.ID, Name: "x.tif"},
		{SHA256: uniqueSHA(), Kind: "raw", FolderID: f.ID, Name: "a/b.dng"},
		{SHA256: uniqueSHA(), Kind: "raw", FolderID: f.ID, Name: "x.dng", CapturedAt: "2026-12-03 09:14"},
		{SHA256: uniqueSHA(), Kind: "raw", FolderID: f.ID, Name: "y.dng", Tier: "working"},
		{SHA256: uniqueSHA(), Kind: "raw", FolderID: f.ID, Name: "z.dng", Rating: 9},
	} {
		if _, err := c.InsertAsset(ctx, bad); !errors.Is(err, catalog.ErrInvalid) {
			t.Errorf("%+v: %v", bad, err)
		}
	}
	if _, err := c.InsertAsset(ctx, catalog.NewAsset{SHA256: uniqueSHA(), Kind: "raw", FolderID: 999, Name: "x.dng"}); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown folder: %v", err)
	}
	// batch get keeps order and skips unknown ids
	id2 := insertAsset(t, c, f.ID, "b.jpg")
	got, err := c.AssetsByIDs(ctx, []int64{id2, 777, id, id2})
	if err != nil || len(got) != 3 || got[0].ID != id2 || got[1].ID != id || got[2].ID != id2 {
		t.Fatalf("batch %v %v", got, err)
	}
	if _, err := c.Asset(ctx, 777); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown id %v", err)
	}
}

func TestTrashAndMove(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	src := folder(t, c, "a")
	dst := folder(t, c, "b")
	raw := insertAsset(t, c, src.ID, "P1.ARW")
	jpg := insertAsset(t, c, src.ID, "P1.JPG")
	solo := insertAsset(t, c, src.ID, "P2.JPG")
	clash := insertAsset(t, c, dst.ID, "p2.jpg")
	if err := c.Update(ctx, func(tx *catalog.Tx) error { return tx.SetStack(raw, jpg) }); err != nil {
		t.Fatal(err)
	}
	res, err := c.SetTrashed(ctx, []int64{raw}, true, true)
	if err != nil || len(res) != 2 || res[0].TrashedAt == "" || res[1].ID != jpg || res[1].Pending == nil || res[1].Pending.Kind != "trash" {
		t.Fatalf("trash %+v %v", res, err)
	}
	p, err := c.ListAssets(ctx, mustParse(t, "folder="+itoa(src.ID)), "", 10)
	if err != nil || len(p.Items) != 1 || p.Items[0].ID != solo {
		t.Fatalf("trashed assets left the list: %+v %v", p.Items, err)
	}
	p, err = c.ListAssets(ctx, mustParse(t, "trashed=1&stacks=expand"), "", 10)
	if err != nil || len(p.Items) != 2 {
		t.Fatalf("trash view: %+v %v", p.Items, err)
	}
	// trash committed on the root: nothing pending; restore → a move back
	if err := c.Update(ctx, func(tx *catalog.Tx) error {
		return tx.Conn().Exec("UPDATE assets SET stored_path = '.okphotos/trash/2026-12-10/' || stored_path WHERE id = ?", raw)
	}); err != nil {
		t.Fatal(err)
	}
	if a := asset(t, c, raw); a.Pending != nil {
		t.Fatalf("trashed and moved to the trash: %+v", a.Pending)
	}
	if _, err := c.SetTrashed(ctx, []int64{raw}, false, false); err != nil {
		t.Fatal(err)
	}
	if a := asset(t, c, raw); a.TrashedAt != "" || a.Pending == nil || a.Pending.Kind != "move" {
		t.Fatalf("restore: %+v", a)
	}
	// move: collisions are refused as a whole, with the colliding ids
	_, err = c.MoveAssets(ctx, []int64{solo, raw}, dst.ID, true)
	var ce *catalog.ConflictError
	if !errors.As(err, &ce) || !reflect.DeepEqual(ce.IDs, []int64{solo}) {
		t.Fatalf("move collision: %v", err)
	}
	if a := asset(t, c, raw); a.FolderID != src.ID {
		t.Fatal("failed move changed something")
	}
	mv, err := c.MoveAssets(ctx, []int64{raw}, dst.ID, true)
	if err != nil || len(mv) != 2 || mv[1].ID != jpg || mv[0].WantPath != "b/P1.ARW" || mv[0].FolderID != dst.ID {
		t.Fatalf("move %+v %v", mv, err)
	}
	if _, err := c.MoveAssets(ctx, []int64{raw}, 999, true); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown folder %v", err)
	}
	_ = clash
}

func itoa(v int64) string { return strconv.FormatInt(v, 10) }

func fmtInt(v int64) string { return strconv.FormatInt(v, 10) }

func TestEdits(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "e")
	id := insertAsset(t, c, f.ID, "a.jpg")
	e, err := c.GetEdit(ctx, id)
	if err != nil || e.Params != nil || e.EditRev != 0 || e.UpdatedAt != "" {
		t.Fatalf("no edit: %+v %v", e, err)
	}
	e, changed, err := c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(`{"v": 1, "exposure": 0.35}`), Label: "Exposure"})
	if err != nil || !changed || e.EditRev != 1 || e.MetaRev != 1 || string(e.Params) != `{"v":1,"exposure":0.35}` || e.UpdatedAt == "" {
		t.Fatalf("first put %+v %v %v", e, changed, err)
	}
	// identical params: nothing changes
	e2, changed, err := c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(`{"v":1,"exposure":0.35}`)})
	if err != nil || changed || e2.EditRev != 1 {
		t.Fatalf("same put %+v %v %v", e2, changed, err)
	}
	// stale base_rev
	_, _, err = c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(`{"v":1}`), BaseRev: i64p(0)})
	var ec *catalog.EditConflictError
	if !errors.As(err, &ec) || ec.Current.EditRev != 1 || !errors.Is(err, catalog.ErrConflict) {
		t.Fatalf("conflict %v", err)
	}
	if _, _, err := c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(`[1]`)}); !isParam(err, "params") {
		t.Fatalf("non-object %v", err)
	}
	if _, _, err := c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(`{`)}); !isParam(err, "params") {
		t.Fatalf("bad json %v", err)
	}
	if _, _, err := c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(`{"v":1}`), Label: strings.Repeat("x", 61)}); !isParam(err, "label") {
		t.Fatalf("long label %v", err)
	}
	// reset
	e3, changed, err := c.PutEdit(ctx, id, catalog.EditWrite{Params: nil, BaseRev: i64p(1), Label: "Reset"})
	if err != nil || !changed || e3.Params != nil || e3.EditRev != 2 || e3.MetaRev != 2 {
		t.Fatalf("reset %+v %v %v", e3, changed, err)
	}
	if a := asset(t, c, id); a.Edited || a.EditRev != 2 {
		t.Fatalf("edited flag after reset: %+v", a)
	}
	if _, changed, _ := c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage("null")}); changed {
		t.Fatal("second reset changed something")
	}
	h, err := c.EditHistory(ctx, id, 10)
	if err != nil || len(h) != 2 || h[0].Rev != 2 || h[0].Params != nil || h[0].Label != "Reset" || h[1].Label != "Exposure" {
		t.Fatalf("history %+v %v", h, err)
	}
	if _, err := c.EditHistory(ctx, id, 0); !isParam(err, "limit") {
		t.Fatalf("limit %v", err)
	}
	if _, err := c.EditHistory(ctx, 999, 10); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown asset %v", err)
	}
	if _, _, err := c.PutEdit(ctx, 999, catalog.EditWrite{Params: json.RawMessage(`{"v":1}`)}); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown asset put %v", err)
	}
	// edited filter: a stored {"v":1} counts as edited
	c.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(`{"v":1}`)})
	p, _ := c.ListAssets(ctx, mustParse(t, "edited=1"), "", 10)
	if len(p.Items) != 1 || !p.Items[0].Edited {
		t.Fatalf("edited filter %+v", p.Items)
	}
}

func TestKeywordsAndCollections(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "k")
	a := insertAsset(t, c, f.ID, "a.jpg")
	b := insertAsset(t, c, f.ID, "b.jpg")
	kws, revs, err := c.UpdateAssetKeywords(ctx, []int64{a, b}, []string{"Temple", " night ", "temple"}, nil)
	if err != nil || len(kws) != 2 || kws[0].Name != "Temple" || kws[0].Count != 2 || kws[1].Name != "night" {
		t.Fatalf("add %+v %v", kws, err)
	}
	if !reflect.DeepEqual(revs, []catalog.AssetRev{{a, 1}, {b, 1}}) {
		t.Fatalf("revs %+v", revs)
	}
	// adding again changes nothing and bumps nothing
	_, revs, _ = c.UpdateAssetKeywords(ctx, []int64{a}, []string{"TEMPLE"}, nil)
	if revs[0].MetaRev != 1 {
		t.Fatalf("no-op bumped meta_rev: %+v", revs)
	}
	night := kws[1].ID
	kws, revs, err = c.UpdateAssetKeywords(ctx, []int64{a, b}, nil, []int64{night})
	if err != nil || kws[0].Count != 0 || revs[0].MetaRev != 2 {
		t.Fatalf("remove %+v %+v %v", kws, revs, err)
	}
	all, _ := c.Keywords(ctx)
	if len(all) != 1 || all[0].Name != "Temple" {
		t.Fatalf("a keyword with no assets left is deleted: %+v", all)
	}
	if _, _, err := c.UpdateAssetKeywords(ctx, []int64{a}, nil, []int64{night}); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("removed keyword id: %v", err)
	}
	if _, _, err := c.UpdateAssetKeywords(ctx, []int64{a, 999}, []string{"x"}, nil); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown asset %v", err)
	}
	if _, _, err := c.UpdateAssetKeywords(ctx, []int64{a}, []string{""}, nil); !isParam(err, "add") {
		t.Fatalf("empty name %v", err)
	}
	d, _ := c.AssetDetail(ctx, a)
	if len(d.Keywords) != 1 || d.Keywords[0].Name != "Temple" || d.Folder != "k" {
		t.Fatalf("detail %+v", d)
	}
	// keyword filter
	p, _ := c.ListAssets(ctx, mustParse(t, "keyword="+fmtInt(all[0].ID)), "", 10)
	if len(p.Items) != 2 {
		t.Fatalf("keyword filter %d", len(p.Items))
	}
	// collections
	col, err := c.SaveCollection(ctx, 0, "Portfolio")
	if err != nil || col.Count != 0 {
		t.Fatal(err)
	}
	if _, err := c.SaveCollection(ctx, 0, "portfolio"); !isConflict(err, "conflict") {
		t.Fatalf("dup name %v", err)
	}
	col, added, removed, err := c.UpdateCollectionAssets(ctx, col.ID, []int64{a, b, a}, nil)
	if err != nil || added != 2 || removed != 0 || col.Count != 2 {
		t.Fatalf("add %+v %d %d %v", col, added, removed, err)
	}
	col, added, removed, err = c.UpdateCollectionAssets(ctx, col.ID, []int64{a}, []int64{b})
	if err != nil || added != 0 || removed != 1 || col.Count != 1 {
		t.Fatalf("add/remove %+v %d %d %v", col, added, removed, err)
	}
	if asset(t, c, a).MetaRev != 2 {
		t.Fatal("collection membership bumped meta_rev")
	}
	if _, _, _, err := c.UpdateCollectionAssets(ctx, 999, []int64{a}, nil); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown collection %v", err)
	}
	col, err = c.SaveCollection(ctx, col.ID, "Best")
	if err != nil || col.Name != "Best" {
		t.Fatalf("rename %v", err)
	}
	p, _ = c.ListAssets(ctx, mustParse(t, "collection="+fmtInt(col.ID)), "", 10)
	if len(p.Items) != 1 || p.Items[0].ID != a {
		t.Fatalf("collection filter %+v", p.Items)
	}
	if err := c.DeleteCollection(ctx, col.ID); err != nil {
		t.Fatal(err)
	}
	if err := c.DeleteCollection(ctx, col.ID); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("delete twice %v", err)
	}
	if cs, _ := c.Collections(ctx); len(cs) != 0 {
		t.Fatalf("collections %+v", cs)
	}
}

func TestSettingsAndSavedFilters(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	if _, ok, err := c.Setting(ctx, catalog.SettingLibraryID); ok || err != nil {
		t.Fatalf("unset setting %v %v", ok, err)
	}
	if err := c.SetSettings(ctx, map[string]string{catalog.SettingLibraryID: "5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3", catalog.SettingRootWorking: "/mnt/w"}); err != nil {
		t.Fatal(err)
	}
	if err := c.SetSetting(ctx, catalog.SettingRootWorking, "/mnt/w2"); err != nil {
		t.Fatal(err)
	}
	all, _ := c.Settings(ctx)
	if all[catalog.SettingRootWorking] != "/mnt/w2" || len(all) != 2 {
		t.Fatalf("settings %v", all)
	}
	if err := c.SetSetting(ctx, "", "x"); !isParam(err, "key") {
		t.Fatalf("empty key %v", err)
	}
	c.DeleteSetting(ctx, catalog.SettingRootWorking)
	if _, ok, _ := c.Setting(ctx, catalog.SettingRootWorking); ok {
		t.Fatal("deleted setting still there")
	}
	// auto_demote in the config setting makes demotions planned instead of held
	f := folder(t, c, "s")
	id := insertAsset(t, c, f.ID, "a.jpg")
	setRaw(t, c, id, 0, "pick")
	c.SetMarks(ctx, []int64{id}, catalog.MarksChange{Flag: sp("none")}, false)
	if a := asset(t, c, id); a.Pending.Kind != "demote" || a.Pending.State != "held" {
		t.Fatalf("held demote %+v", a.Pending)
	}
	c.SetSetting(ctx, catalog.SettingConfig, `{"auto_demote": true, "apply": {"policy": "manual"}}`)
	if a := asset(t, c, id); a.Pending.State != "planned" {
		t.Fatalf("auto_demote %+v", a.Pending)
	}

	// saved filters: canonical query, unique names, CRUD
	s, err := c.SaveFilter(ctx, 0, "Keepers", "sort=captured_at&rating=ge:3&flag=none,pick")
	if err != nil || s.Query != "rating=ge%3A3&flag=pick%2Cnone" || s.CreatedAt == "" {
		t.Fatalf("save %+v %v", s, err)
	}
	if _, err := c.SaveFilter(ctx, 0, "KEEPERS", "rating=ge:1"); !isConflict(err, "conflict") {
		t.Fatalf("dup %v", err)
	}
	if _, err := c.SaveFilter(ctx, 0, "Bad", "rating=ge:9"); !errors.Is(err, catalog.ErrBadFilter) {
		t.Fatalf("bad query %v", err)
	}
	if _, err := c.SaveFilter(ctx, 0, "", "rating=ge:1"); !isParam(err, "name") {
		t.Fatalf("empty name %v", err)
	}
	if _, err := c.SaveFilter(ctx, 0, strings.Repeat("n", 101), "rating=ge:1"); !isParam(err, "name") {
		t.Fatalf("long name %v", err)
	}
	s2, err := c.SaveFilter(ctx, s.ID, "Best", "flag=pick&rating=eq:0")
	if err != nil || s2.ID != s.ID || s2.Name != "Best" || s2.Query != "rating=eq%3A0&flag=pick" {
		t.Fatalf("replace %+v %v", s2, err)
	}
	if _, err := c.SaveFilter(ctx, 999, "x", "flag=pick"); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown id %v", err)
	}
	c.SaveFilter(ctx, 0, "aardvark", "")
	list, _ := c.SavedFilters(ctx)
	if len(list) != 2 || list[0].Name != "aardvark" || list[1].Name != "Best" {
		t.Fatalf("list %+v", list)
	}
	if err := c.DeleteSavedFilter(ctx, s.ID); err != nil {
		t.Fatal(err)
	}
	if err := c.DeleteSavedFilter(ctx, s.ID); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("delete twice %v", err)
	}
}
