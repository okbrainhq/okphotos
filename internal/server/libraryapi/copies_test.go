package libraryapi_test

import (
	"context"
	"errors"
	"fmt"
	"testing"
	"time"

	"okphotos/internal/catalog"
)

func TestVirtualCopyAPI(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{name: "VC01.DNG"})
	masterID := ids[0]
	beforeTotal := num(e.ok("GET", "/api/folders", nil)["total"])

	// Regular asset keeps exact v1 32-field shape (omitempty virtual-copy fields absent).
	rawList := objs(e.ok("POST", "/api/assets/batch", map[string]any{"ids": []int64{masterID}})["items"])
	if len(rawList) != 1 || len(rawList[0]) != 32 {
		t.Fatalf("regular asset fields = %d, want 32", len(rawList[0]))
	}

	s := e.events()
	out := e.ok("POST", "/api/assets/virtual-copy", map[string]any{"ids": []int64{masterID}})
	created := objs(out["assets"])
	if len(created) != 1 {
		t.Fatalf("virtual-copy response: %v", out)
	}
	vc := created[0]
	vcID := num(vc["id"])
	if num(vc["copy_of"]) != masterID || vc["copy_name"] != "Copy 1" || vc["name"] != "VC01 (Copy 1).DNG" {
		t.Fatalf("unexpected vc payload: %v", vc)
	}
	if vc["sha"] == rawList[0]["sha"] {
		t.Fatal("virtual copy sha must differ from master sha")
	}

	ev := s.next("assets", 5*time.Second)
	if ev.data["reason"] != "copy" {
		t.Fatalf("assets event = %v, want reason=copy", ev.data)
	}
	if fev := s.next("folders", 5*time.Second); fev.data["reason"] != "counts" {
		t.Fatalf("folders event = %v, want reason=counts", fev.data)
	}
	if gotTotal := num(e.ok("GET", "/api/folders", nil)["total"]); gotTotal != beforeTotal+1 {
		t.Fatalf("folder total = %d, want %d", gotTotal, beforeTotal+1)
	}

	// Master summary exposes virtual_copy_count; detail exposes virtual_copies & copy_master_name.
	masterDetail := e.ok("GET", fmt.Sprintf("/api/assets/%d", masterID), nil)["asset"].(map[string]any)
	if num(masterDetail["virtual_copy_count"]) != 1 {
		t.Fatalf("master virtual_copy_count: %v", masterDetail)
	}
	if vcs := ints(masterDetail["virtual_copies"]); len(vcs) != 1 || vcs[0] != vcID {
		t.Fatalf("master detail virtual_copies: %v", masterDetail["virtual_copies"])
	}
	vcDetail := e.ok("GET", fmt.Sprintf("/api/assets/%d", vcID), nil)["asset"].(map[string]any)
	if vcDetail["copy_master_name"] != "VC01.DNG" {
		t.Fatalf("vc detail copy_master_name = %v, want VC01.DNG", vcDetail["copy_master_name"])
	}

	// Moving virtual copy directly returns 409 virtual_copy.
	dst := e.ok("POST", "/api/folders", map[string]any{"op": "create", "parent_id": nil, "name": "Other"})["folder"].(map[string]any)
	dstID := num(dst["id"])
	wantErr(t, e.do("POST", "/api/assets/move", map[string]any{"ids": []int64{vcID}, "folder_id": dstID}), 409, "virtual_copy", "")

	// Trashing master without with_copies returns 409 has_virtual_copies listing vcID.
	errObj := wantErr(t, e.do("POST", "/api/assets/trash", map[string]any{"ids": []int64{masterID}, "trashed": true}), 409, "has_virtual_copies", "")
	if fmt.Sprint(ints(errObj["ids"])) != fmt.Sprint([]int64{vcID}) {
		t.Fatalf("has_virtual_copies ids = %v, want [%d]", errObj["ids"], vcID)
	}

	// Trashing master with with_copies=true moves both to trash; restoring master restores both.
	tr := e.ok("POST", "/api/assets/trash", map[string]any{"ids": []int64{masterID}, "trashed": true, "with_copies": true})
	if len(objs(tr["assets"])) != 2 {
		t.Fatalf("trash with_copies = %v", tr)
	}
	rs := e.ok("POST", "/api/assets/trash", map[string]any{"ids": []int64{masterID}, "trashed": false})
	if len(objs(rs["assets"])) != 2 {
		t.Fatalf("restore master = %v", rs)
	}

	// Deleting standalone virtual copy returns deleted: true and leaves master untouched.
	del := e.ok("POST", "/api/assets/trash", map[string]any{"ids": []int64{vcID}, "trashed": true})
	delList := objs(del["assets"])
	if len(delList) != 1 || num(delList[0]["id"]) != vcID || delList[0]["deleted"] != true {
		t.Fatalf("standalone vc delete = %v", del)
	}
	wantErr(t, e.get(fmt.Sprintf("/api/assets/%d", vcID)), 404, "asset_not_found", "")
	masterAfter := e.ok("GET", fmt.Sprintf("/api/assets/%d", masterID), nil)["asset"].(map[string]any)
	if masterAfter["trashed_at"] != nil {
		t.Fatal("deleting virtual copy must not trash master")
	}
	if _, hasVC := masterAfter["virtual_copy_count"]; hasVC {
		t.Fatalf("master should have no virtual_copy_count after vc deleted: %v", masterAfter)
	}
}

type partialDuplicator struct {
	cat *catalog.Catalog
}

func (p partialDuplicator) DuplicateAssets(ctx context.Context, ids []int64) ([]catalog.Asset, error) {
	a, err := p.cat.InsertDuplicateAsset(ctx, ids[0], "d_partial")
	if err != nil {
		return nil, err
	}
	return []catalog.Asset{a}, errors.New("simulated StoreInbox failure after commit")
}

func TestDuplicateAPI(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{name: "DUP01.DNG"})
	// Without a storage duplicator wired, POST /api/assets/duplicate returns 501 not_implemented.
	wantErr(t, e.do("POST", "/api/assets/duplicate", map[string]any{"ids": ids}), 501, "not_implemented", "")
	wantErr(t, e.do("POST", "/api/assets/duplicate", map[string]any{}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/duplicate", map[string]any{"ids": []int64{}}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/duplicate", map[string]any{"ids": []int64{ids[0], ids[0]}}), 400, "bad_request", "ids")

	// When a duplicator returns committed assets alongside an error (e.g. StoreInbox failure
	// after DB commit), postDuplicate must still publish duplicate + folder events and report created_ids.
	var cat *catalog.Catalog
	e.catalog(func(c *catalogT) error { cat = c; return nil })
	e.api.SetDuplicator(partialDuplicator{cat: cat})
	s := e.events()
	errBody := wantErr(t, e.do("POST", "/api/assets/duplicate", map[string]any{"ids": ids}), 500, "internal_error", "")
	createdIDs := ints(errBody["created_ids"])
	if len(createdIDs) != 1 {
		t.Fatalf("expected created_ids in partial-error response, got %v", errBody)
	}
	ev := s.next("assets", 5*time.Second)
	if ev.data["reason"] != "duplicate" || fmt.Sprint(ints(ev.data["ids"])) != fmt.Sprint(createdIDs) {
		t.Fatalf("expected duplicate assets event for committed row, got %v", ev.data)
	}
	if fev := s.next("folders", 5*time.Second); fev.data["reason"] != "counts" {
		t.Fatalf("expected folders counts event, got %v", fev.data)
	}
}
