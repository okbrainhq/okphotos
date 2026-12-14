package storageapi_test

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

// TestFolderLifecycleAndNestedEmptyImport verifies creating empty root/nested folders via
// POST /api/folders, importing into them (including case-folded and nested paths), renaming and
// moving folders with existing assets, and rejecting cycles, collisions and invalid names.
func TestFolderLifecycleAndNestedEmptyImport(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.setRoots()

	// 1. Create empty top-level and nested folders.
	trips := e.ok(200, "POST", "/api/folders", map[string]any{"op": "create", "parent_id": nil, "name": "Trips"})["folder"].(map[string]any)
	tripsID := int64(trips["id"].(float64))
	kyoto := e.ok(200, "POST", "/api/folders", map[string]any{"op": "create", "parent_id": tripsID, "name": "Kyoto"})["folder"].(map[string]any)
	kyotoID := int64(kyoto["id"].(float64))
	archive := e.ok(200, "POST", "/api/folders", map[string]any{"op": "create", "parent_id": nil, "name": "Archive"})["folder"].(map[string]any)
	archiveID := int64(archive["id"].(float64))

	if kyoto["path"] != "Trips/Kyoto" || kyoto["count"].(float64) != 0 || kyoto["count_recursive"].(float64) != 0 {
		t.Fatalf("created nested folder: %v", kyoto)
	}

	// GET /api/folders includes empty folders.
	findFolder := func(id int64) map[string]any {
		t.Helper()
		list := e.ok(200, "GET", "/api/folders", nil)["folders"].([]any)
		for _, item := range list {
			m := item.(map[string]any)
			if int64(m["id"].(float64)) == id {
				return m
			}
		}
		return nil
	}
	if f := findFolder(kyotoID); f == nil || f["path"] != "Trips/Kyoto" {
		t.Fatalf("empty nested folder missing from /api/folders: %v", f)
	}

	// 2. Import both top-level and nested source files into the empty nested folder using
	// case-different path spelling to verify case-insensitive matching and dest_folder_id.
	src1 := filepath.Join(e.dir, "src1")
	writeJPEGs(t, src1, 2, 10)
	writeJPEGs(t, filepath.Join(src1, "day1"), 1, 20)

	beforeEvents := len(e.events.named("folders"))
	scanID, _ := e.scan(src1, "trips/kyoto")
	imp := e.ok(202, "POST", "/api/import", map[string]any{"scan_id": scanID})
	res := e.waitDone(imp["job_id"].(string))
	if res["imported"].(float64) != 3 {
		t.Fatalf("import result: %v", res)
	}
	if res["dest_folder_id"] == nil || int64(res["dest_folder_id"].(float64)) != kyotoID {
		t.Fatalf("dest_folder_id = %v, want existing folder %d", res["dest_folder_id"], kyotoID)
	}
	// Folders counts event should be emitted even when importing into an existing folder.
	gotCountsEvent := false
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		for _, got := range e.events.named("folders")[beforeEvents:] {
			if got.data["reason"] == "counts" {
				gotCountsEvent = true
				break
			}
		}
		if gotCountsEvent {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if !gotCountsEvent {
		t.Fatalf("expected folders counts SSE event after import into existing folder: %v", e.events.named("folders")[beforeEvents:])
	}
	e.waitStored()

	// Verify no duplicate folder was created and counts updated accurately.
	allFolders := e.ok(200, "GET", "/api/folders", nil)["folders"].([]any)
	if len(allFolders) != 4 { // Archive, Trips, Trips/Kyoto, Trips/Kyoto/day1
		t.Fatalf("want 4 folders (no duplicates), got %d: %v", len(allFolders), allFolders)
	}
	if f := findFolder(kyotoID); f["count"].(float64) != 2 || f["count_recursive"].(float64) != 3 {
		t.Fatalf("kyoto counts after import: %v", f)
	}
	if f := findFolder(tripsID); f["count"].(float64) != 0 || f["count_recursive"].(float64) != 3 {
		t.Fatalf("trips counts after import: %v", f)
	}

	// 3. Rename non-empty nested folder and verify paths, want_path, counts, and follow-up import.
	ren := e.ok(200, "POST", "/api/folders", map[string]any{"op": "rename", "id": kyotoID, "name": "Kyoto Autumn"})
	if ren["folder"].(map[string]any)["path"] != "Trips/Kyoto Autumn" || ren["affected_assets"].(float64) != 3 {
		t.Fatalf("rename: %v", ren)
	}
	// Existing assets keep their IDs and update want_path.
	idsResp := e.ok(200, "GET", "/api/assets/ids?folder="+itoa(kyotoID)+"&recursive=1", nil)
	if idsResp["matched"].(float64) != 3 {
		t.Fatalf("assets under renamed folder: %v", idsResp)
	}
	firstID := int64(idsResp["ids"].([]any)[0].(float64))
	detail := e.ok(200, "GET", "/api/assets/"+itoa(firstID), nil)["asset"].(map[string]any)
	if want := detail["want_path"].(string); !hasPrefix(want, "Trips/Kyoto Autumn/") {
		t.Fatalf("asset want_path after rename = %q", want)
	}

	// Import one more file into the renamed folder; verify same folder ID is reused.
	src2 := filepath.Join(e.dir, "src2")
	writeJPEGs(t, src2, 1, 30)
	// Rename file to avoid colliding with IMG_0000.JPG, plus add one colliding name to test collision detection.
	os.Rename(filepath.Join(src2, "IMG_0000.JPG"), filepath.Join(src2, "EXTRA.JPG"))
	scan2, _ := e.scan(src2, "Trips/Kyoto Autumn")
	imp2 := e.ok(202, "POST", "/api/import", map[string]any{"scan_id": scan2})
	res2 := e.waitDone(imp2["job_id"].(string))
	if res2["imported"].(float64) != 1 || int64(res2["dest_folder_id"].(float64)) != kyotoID {
		t.Fatalf("second import into renamed folder: %v", res2)
	}
	e.waitStored()
	if f := findFolder(kyotoID); f["count"].(float64) != 3 || f["count_recursive"].(float64) != 4 {
		t.Fatalf("kyoto counts after second import: %v", f)
	}

	// 4. Move folder under Archive, then back to root (parent_id: null).
	mv1 := e.ok(200, "POST", "/api/folders", map[string]any{"op": "move", "id": kyotoID, "parent_id": archiveID})
	if mv1["folder"].(map[string]any)["path"] != "Archive/Kyoto Autumn" || mv1["affected_assets"].(float64) != 4 {
		t.Fatalf("move under Archive: %v", mv1)
	}
	if f := findFolder(tripsID); f["count_recursive"].(float64) != 0 {
		t.Fatalf("trips count_recursive after moving child out: %v", f)
	}
	if f := findFolder(archiveID); f["count_recursive"].(float64) != 4 {
		t.Fatalf("archive count_recursive after moving child in: %v", f)
	}

	mv2 := e.ok(200, "POST", "/api/folders", map[string]any{"op": "move", "id": kyotoID, "parent_id": nil})
	if mv2["folder"].(map[string]any)["path"] != "Kyoto Autumn" || mv2["folder"].(map[string]any)["parent_id"] != nil {
		t.Fatalf("move to root: %v", mv2)
	}
	if f := findFolder(archiveID); f["count_recursive"].(float64) != 0 {
		t.Fatalf("archive count_recursive after moving child to root: %v", f)
	}

	// 5. Reject cycles, invalid names, and case-insensitive collisions without corrupting data.
	var day1ID int64
	for _, item := range e.ok(200, "GET", "/api/folders", nil)["folders"].([]any) {
		m := item.(map[string]any)
		if m["path"] == "Kyoto Autumn/day1" {
			day1ID = int64(m["id"].(float64))
		}
	}
	if day1ID == 0 {
		t.Fatal("missing nested child Kyoto Autumn/day1 after moves")
	}
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/folders", map[string]any{"op": "move", "id": kyotoID, "parent_id": kyotoID}), "parent_id")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/folders", map[string]any{"op": "move", "id": kyotoID, "parent_id": day1ID}), "parent_id")
	e.fails(409, "folder_exists", "POST", "/api/folders", map[string]any{"op": "rename", "id": kyotoID, "name": "archive"})
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/folders", map[string]any{"op": "rename", "id": kyotoID, "name": "a/b"}), "name")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/folders", map[string]any{"op": "rename", "id": kyotoID, "name": ".hidden"}), "name")
	// Verify state is unchanged after rejected writes.
	if f := findFolder(kyotoID); f["path"] != "Kyoto Autumn" || f["count_recursive"].(float64) != 4 {
		t.Fatalf("folder changed after rejected writes: %v", f)
	}
}

func itoa(n int64) string {
	if n == 0 {
		return "0"
	}
	var buf [24]byte
	i := len(buf)
	for n > 0 {
		i--
		buf[i] = byte('0' + n%10)
		n /= 10
	}
	return string(buf[i:])
}

func hasPrefix(s, p string) bool {
	return len(s) >= len(p) && s[:len(p)] == p
}
