package catalog_test

import (
	"context"
	"encoding/json"
	"errors"
	"testing"

	"okphotos/internal/catalog"
)

func TestVirtualCopyLifecycleAndEdits(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "Kyoto")
	masterID := insertAsset(t, c, f.ID, "L1000123.DNG")

	// Set marks, keywords, and an edit on the master before creating a virtual copy.
	rating := 4
	flag := "pick"
	label := "green"
	if _, err := c.SetMarks(ctx, []int64{masterID}, catalog.MarksChange{
		Rating: &rating,
		Flag:   &flag,
		Label:  &label,
	}, false); err != nil {
		t.Fatal(err)
	}
	if _, _, err := c.UpdateAssetKeywords(ctx, []int64{masterID}, []string{"temple", "dawn"}, nil); err != nil {
		t.Fatal(err)
	}
	masterEdit := json.RawMessage(`{"exposure":0.75,"contrast":12}`)
	if _, _, err := c.PutEdit(ctx, masterID, catalog.EditWrite{Params: masterEdit, Label: "Master look"}); err != nil {
		t.Fatal(err)
	}
	master := asset(t, c, masterID)

	// Create first virtual copy from master.
	vcs, err := c.CreateVirtualCopies(ctx, []int64{masterID})
	if err != nil {
		t.Fatal(err)
	}
	if len(vcs) != 1 {
		t.Fatalf("got %d virtual copies, want 1", len(vcs))
	}
	vc1 := vcs[0]
	if !vc1.IsVirtualCopy() || vc1.CopyOf != masterID {
		t.Fatalf("vc1 copy_of = %d, want %d", vc1.CopyOf, masterID)
	}
	if vc1.CopyName != "Copy 1" || vc1.Name != "L1000123 (Copy 1).DNG" {
		t.Fatalf("vc1 name = %q copy_name = %q", vc1.Name, vc1.CopyName)
	}
	if vc1.SHA256 == master.SHA256 {
		t.Fatal("virtual copy rendition sha256 must differ from master")
	}
	if vc1.FileSHA256() != master.FileSHA256() {
		t.Fatal("virtual copy must share underlying FileSHA256 with master")
	}
	if vc1.FileTier() != master.Tier || vc1.FileStoredPath() != master.StoredPath || vc1.FileName() != master.Name {
		t.Fatalf("virtual copy underlying file mismatch: tier=%q path=%q name=%q", vc1.FileTier(), vc1.FileStoredPath(), vc1.FileName())
	}
	if vc1.Rating != 4 || vc1.Flag != "pick" || vc1.Label != "green" {
		t.Fatalf("vc1 marks = (%d,%s,%s), want (4,pick,green)", vc1.Rating, vc1.Flag, vc1.Label)
	}
	vc1StoredEdit, err := c.GetEdit(ctx, vc1.ID)
	if err != nil {
		t.Fatal(err)
	}
	if string(vc1StoredEdit.Params) != string(masterEdit) {
		t.Fatalf("vc1 edit = %s, want %s", vc1StoredEdit.Params, masterEdit)
	}
	if vc1.PlanKind() != "" || vc1.Pending != nil {
		t.Fatalf("virtual copy must never have storage plan/pending: kind=%q pending=%+v", vc1.PlanKind(), vc1.Pending)
	}
	detail1, err := c.AssetDetail(ctx, vc1.ID)
	if err != nil {
		t.Fatal(err)
	}
	if detail1.CopyMasterName != master.Name {
		t.Fatalf("vc1 detail copy_master_name = %q, want %q", detail1.CopyMasterName, master.Name)
	}
	if len(detail1.Keywords) != 2 {
		t.Fatalf("vc1 keywords = %+v, want 2 copied keywords", detail1.Keywords)
	}

	// Edit vc1 independently; master's edit must not change.
	vc1Edit := json.RawMessage(`{"exposure":-1.25,"saturation":-100}`)
	if _, _, err := c.PutEdit(ctx, vc1.ID, catalog.EditWrite{Params: vc1Edit, Label: "B&W look"}); err != nil {
		t.Fatal(err)
	}
	masterEditAfter, err := c.GetEdit(ctx, masterID)
	if err != nil {
		t.Fatal(err)
	}
	if string(masterEditAfter.Params) != string(masterEdit) {
		t.Fatalf("master edit changed after editing vc1: %s", masterEditAfter.Params)
	}
	masterAfter := asset(t, c, masterID)
	if masterAfter.VirtualCopyCount != 1 {
		t.Fatalf("master virtual_copy_count = %d, want 1", masterAfter.VirtualCopyCount)
	}

	// Create a virtual copy OF vc1: copy_of must resolve directly to root master, while
	// snapshotting vc1's current edits!
	vcs2, err := c.CreateVirtualCopies(ctx, []int64{vc1.ID})
	if err != nil {
		t.Fatal(err)
	}
	vc2 := vcs2[0]
	if vc2.CopyOf != masterID {
		t.Fatalf("vc-of-vc copy_of = %d, want root master %d", vc2.CopyOf, masterID)
	}
	if vc2.CopyName != "Copy 2" || vc2.Name != "L1000123 (Copy 2).DNG" {
		t.Fatalf("vc2 name = %q copy_name = %q", vc2.Name, vc2.CopyName)
	}
	vc2StoredEdit, err := c.GetEdit(ctx, vc2.ID)
	if err != nil {
		t.Fatal(err)
	}
	if string(vc2StoredEdit.Params) != string(vc1Edit) {
		t.Fatalf("vc2 should snapshot vc1's edits, got %s", vc2StoredEdit.Params)
	}
	if vc2.SHA256 == vc1.SHA256 || vc2.SHA256 == master.SHA256 {
		t.Fatal("vc2 rendition sha256 must be unique")
	}
	if vc2.FileSHA256() != master.FileSHA256() {
		t.Fatal("vc2 must share root master's FileSHA256")
	}

	masterDetail, err := c.AssetDetail(ctx, masterID)
	if err != nil {
		t.Fatal(err)
	}
	if len(masterDetail.VirtualCopies) != 2 {
		t.Fatalf("master detail virtual_copies = %+v, want 2", masterDetail.VirtualCopies)
	}
}

func TestVirtualCopyDeleteProtectionAndCascade(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "DeleteTest")
	masterID := insertAsset(t, c, f.ID, "IMG_100.DNG")

	vcs, err := c.CreateVirtualCopies(ctx, []int64{masterID})
	if err != nil {
		t.Fatal(err)
	}
	vc1 := vcs[0].ID
	vcs2, err := c.CreateVirtualCopies(ctx, []int64{masterID})
	if err != nil {
		t.Fatal(err)
	}
	vc2 := vcs2[0].ID

	// 1. Deleting a single virtual copy is catalog-only (hard-deleted) and leaves master + vc2 untouched.
	res, err := c.SetTrashedWithCopies(ctx, []int64{vc1}, true, true, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(res) != 1 || res[0].ID != vc1 || !res[0].Deleted {
		t.Fatalf("standalone vc delete result = %+v", res)
	}
	if _, err := c.Asset(ctx, vc1); !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("deleted vc1 should be gone, got err=%v", err)
	}
	master := asset(t, c, masterID)
	if master.TrashedAt != "" || master.VirtualCopyCount != 1 {
		t.Fatalf("master after deleting vc1: trashed=%q vc_count=%d", master.TrashedAt, master.VirtualCopyCount)
	}

	// 2. Deleting master while vc2 survives MUST fail with has_virtual_copies when withCopies=false.
	_, err = c.SetTrashedWithCopies(ctx, []int64{masterID}, true, true, false)
	var vcErr *catalog.ConflictError
	if !errors.As(err, &vcErr) || vcErr.Code != "has_virtual_copies" {
		t.Fatalf("expected ConflictError(has_virtual_copies), got %v", err)
	}
	if len(vcErr.IDs) != 1 || vcErr.IDs[0] != vc2 {
		t.Fatalf("unexpected has_virtual_copies IDs: %+v, want [%d]", vcErr.IDs, vc2)
	}

	// 3. Deleting master with withCopies=true moves master + vc2 to trash together.
	res, err = c.SetTrashedWithCopies(ctx, []int64{masterID}, true, true, true)
	if err != nil {
		t.Fatal(err)
	}
	if len(res) != 2 {
		t.Fatalf("trash master with_copies result len = %d (%+v), want 2", len(res), res)
	}
	if a := asset(t, c, masterID); a.TrashedAt == "" {
		t.Fatal("master should be trashed")
	}
	if a := asset(t, c, vc2); a.TrashedAt == "" {
		t.Fatal("vc2 should be trashed with master")
	}

	// 4. Restoring vc2 alone while master is still trashed is refused.
	_, err = c.SetTrashedWithCopies(ctx, []int64{vc2}, false, true, false)
	if !isConflict(err, "conflict") {
		t.Fatalf("restoring vc while master trashed: got %v, want conflict", err)
	}

	// 5. Restoring master restores its trashed virtual copy too.
	res, err = c.SetTrashedWithCopies(ctx, []int64{masterID}, false, true, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(res) != 2 {
		t.Fatalf("restore master result len = %d, want 2", len(res))
	}
	if a := asset(t, c, masterID); a.TrashedAt != "" {
		t.Fatal("master should be restored")
	}
	if a := asset(t, c, vc2); a.TrashedAt != "" {
		t.Fatal("vc2 should be restored with master")
	}
}

func TestVirtualCopyFollowsMasterMoveAndHandlesNameCollision(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	src := folder(t, c, "Source")
	dst := folder(t, c, "Dest")

	masterID := insertAsset(t, c, src.ID, "SHOT.DNG")
	// Pre-occupy the virtual copy's display name in destination folder (case-insensitive).
	insertAsset(t, c, dst.ID, "shot (copy 1).dng")

	vcs, err := c.CreateVirtualCopies(ctx, []int64{masterID})
	if err != nil {
		t.Fatal(err)
	}
	vcID := vcs[0].ID

	// Moving a virtual copy alone must be refused.
	if _, err := c.MoveAssets(ctx, []int64{vcID}, dst.ID, true); !isConflict(err, "virtual_copy") {
		t.Fatalf("moving virtual copy alone: got %v, want virtual_copy", err)
	}

	// Moving the master relocates its virtual copy too, resolving destination display name collision.
	moved, err := c.MoveAssets(ctx, []int64{masterID}, dst.ID, true)
	if err != nil {
		t.Fatal(err)
	}
	if len(moved) != 2 {
		t.Fatalf("moved=%+v", moved)
	}
	vcAfter := asset(t, c, vcID)
	if vcAfter.FolderID != dst.ID {
		t.Fatalf("vc folder_id = %d, want %d", vcAfter.FolderID, dst.ID)
	}
	if vcAfter.Name == "SHOT (Copy 1).DNG" {
		t.Fatalf("vc name should have been auto-adjusted on collision, stayed %q", vcAfter.Name)
	}
	if vcAfter.PlanKind() != "" {
		t.Fatalf("moved virtual copy should still have no storage plan kind, got %q", vcAfter.PlanKind())
	}
}

func TestVirtualCopyDeleteNeverReusesAssetID(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "NoReuse")
	masterID := insertAsset(t, c, f.ID, "IMG_01.DNG")

	vcs1, err := c.CreateVirtualCopies(ctx, []int64{masterID})
	if err != nil {
		t.Fatal(err)
	}
	deletedID := vcs1[0].ID

	// Hard-delete the highest-ID row (standalone virtual copy).
	res, err := c.SetTrashedWithCopies(ctx, []int64{deletedID}, true, true, false)
	if err != nil || len(res) != 1 || !res[0].Deleted {
		t.Fatalf("delete vc: res=%+v err=%v", res, err)
	}

	// Creating another virtual copy must allocate a strictly higher ID (AUTOINCREMENT),
	// preventing stale undo entries, routes, or queued saves from hitting the new asset.
	vcs2, err := c.CreateVirtualCopies(ctx, []int64{masterID})
	if err != nil {
		t.Fatal(err)
	}
	if vcs2[0].ID <= deletedID {
		t.Fatalf("new virtual copy reused/regressed id: got %d after deleting %d", vcs2[0].ID, deletedID)
	}
	nextInserted := insertAsset(t, c, f.ID, "IMG_02.DNG")
	if nextInserted <= vcs2[0].ID {
		t.Fatalf("new asset id %d <= previous %d", nextInserted, vcs2[0].ID)
	}
}
