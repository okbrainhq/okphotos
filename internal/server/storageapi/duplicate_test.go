package storageapi_test

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/reconcile"
	"okphotos/internal/server/storageapi"
)

type testVerifier struct {
	sessions *reconcile.Sessions
}

func (v *testVerifier) Verify(ctx context.Context, env storageapi.Env, req storageapi.VerifyRequest, t *jobs.Task) (any, error) {
	r, err := v.sessions.For(reconcile.Config{
		Catalog: env.Catalog, Cache: env.Cache, Engine: env.Engine,
		Working: env.Roots[fsx.RoleWorking], Picked: env.Roots[fsx.RolePicked],
		StateDir: env.StateDir, Events: env.Events, Describe: env.Describe,
	})
	if err != nil {
		return nil, err
	}
	roles := make([]string, len(req.Roles))
	for i, role := range req.Roles {
		roles[i] = string(role)
	}
	return r.Verify(ctx, reconcile.VerifyRequest{Depth: req.Depth, Roles: roles}, t)
}

func TestDuplicateAndVirtualCopyWithStorageVerifyAndTrash(t *testing.T) {
	tv := &testVerifier{sessions: reconcile.NewSessions(reconcile.Config{})}
	e := newEnv(t, envOpt{reconcile: storageapi.Reconcile{Verify: tv}})
	ids := e.libraryWith(1)
	masterID := int64(ids[0])
	ctx := context.Background()

	getAsset := func(id int64) catalog.Asset {
		t.Helper()
		var a catalog.Asset
		if err := e.lib.Use(func(c *catalog.Catalog) error {
			var err error
			a, err = c.Asset(ctx, id)
			return err
		}); err != nil {
			t.Fatal(err)
		}
		return a
	}
	getEdit := func(id int64) catalog.Edit {
		t.Helper()
		var ed catalog.Edit
		if err := e.lib.Use(func(c *catalog.Catalog) error {
			var err error
			ed, err = c.GetEdit(ctx, id)
			return err
		}); err != nil {
			t.Fatal(err)
		}
		return ed
	}
	putEdit := func(id int64, params json.RawMessage, label string) {
		t.Helper()
		if err := e.lib.Use(func(c *catalog.Catalog) error {
			_, _, err := c.PutEdit(ctx, id, catalog.EditWrite{Params: params, Label: label})
			return err
		}); err != nil {
			t.Fatal(err)
		}
	}

	waitStored := func(id int64) catalog.Asset {
		t.Helper()
		deadline := time.Now().Add(10 * time.Second)
		for {
			a := getAsset(id)
			if a.StoredPath != "" && a.Tier != "" && (a.Pending == nil || a.Pending.Kind != "store") {
				return a
			}
			if time.Now().After(deadline) {
				t.Fatalf("timed out waiting for asset %d to finish store (tier=%q stored_path=%q pending=%+v)", id, a.Tier, a.StoredPath, a.Pending)
			}
			time.Sleep(15 * time.Millisecond)
		}
	}

	// Add marks, keywords, and an edit on the master.
	e.marks(map[string]any{"ids": []any{masterID}, "rating": 4, "flag": "pick", "label": "blue"})
	e.ok(200, "POST", "/api/assets/keywords", map[string]any{"ids": []any{masterID}, "add": []string{"sunset"}})
	edit := json.RawMessage(`{"exposure":0.8}`)
	putEdit(masterID, edit, "Bright")

	// Apply storage plan so master is synced on picked with its sidecar.
	p, _ := e.plan()
	e.waitDone(e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})["job_id"].(string))

	// Create a virtual copy of the master and tweak the VC's edit so we can also duplicate a VC.
	vcRes := e.ok(200, "POST", "/api/assets/virtual-copy", map[string]any{"ids": []any{masterID}})
	vcList := vcRes["assets"].([]any)
	if len(vcList) != 1 {
		t.Fatalf("virtual-copy = %v", vcRes)
	}
	vcID := int64(vcList[0].(map[string]any)["id"].(float64))
	vcEdit := json.RawMessage(`{"exposure":-0.9}`)
	putEdit(vcID, vcEdit, "Moody")

	// 1. Duplicate the master -> real standalone file stored on disk.
	dupRes := e.ok(200, "POST", "/api/assets/duplicate", map[string]any{"ids": []any{masterID}})
	dupList := dupRes["assets"].([]any)
	if len(dupList) != 1 {
		t.Fatalf("duplicate master = %v", dupRes)
	}
	dup1Map := dupList[0].(map[string]any)
	dup1ID := int64(dup1Map["id"].(float64))
	if dup1Map["copy_of"] != nil {
		t.Fatalf("physical duplicate must not have copy_of: %v", dup1Map)
	}
	dup1 := waitStored(dup1ID)
	master := getAsset(masterID)
	if dup1.IsVirtualCopy() {
		t.Fatal("dup1 should not be a virtual copy")
	}
	if dup1.SHA() == master.SHA() {
		t.Fatal("dup1 rendition SHA must be distinct from master")
	}
	if dup1.FileSHA() != master.FileSHA() {
		t.Fatalf("dup1 FileSHA=%s != master FileSHA=%s", dup1.FileSHA(), master.FileSHA())
	}
	if dup1.StoredPath == "" || dup1.StoredPath == master.StoredPath {
		t.Fatalf("dup1 stored_path=%q master stored_path=%q", dup1.StoredPath, master.StoredPath)
	}
	if got := getEdit(dup1ID); string(got.Params) != string(edit) {
		t.Fatalf("dup1 edit = %s, want %s", got.Params, edit)
	}
	if dup1.Rating != 4 || dup1.Flag != "pick" || dup1.Label != "blue" {
		t.Fatalf("dup1 marks = (%d,%s,%s), want (4,pick,blue)", dup1.Rating, dup1.Flag, dup1.Label)
	}
	// Confirm physical file exists on disk at its stored root + path.
	dup1Disk := filepath.Join(e.roots[dup1.Tier], filepath.FromSlash(dup1.StoredPath))
	if _, err := os.Stat(dup1Disk); err != nil {
		t.Fatalf("dup1 file missing on disk %s: %v", dup1Disk, err)
	}

	// 2. Duplicate the virtual copy -> real standalone file inheriting the VC's edit!
	dup2Res := e.ok(200, "POST", "/api/assets/duplicate", map[string]any{"ids": []any{vcID}})
	dup2ID := int64(dup2Res["assets"].([]any)[0].(map[string]any)["id"].(float64))
	dup2 := waitStored(dup2ID)
	if dup2.IsVirtualCopy() || dup2.StoredPath == "" || dup2.StoredPath == dup1.StoredPath {
		t.Fatalf("dup2 unexpected state: %+v", dup2)
	}
	if got := getEdit(dup2ID); string(got.Params) != string(vcEdit) {
		t.Fatalf("dup2 edit = %s, want %s", got.Params, vcEdit)
	}

	planTotal := func(counts map[string]float64) float64 {
		var sum float64
		for _, n := range counts {
			sum += n
		}
		return sum
	}
	assertNoFindings := func(label string, vRes map[string]any) {
		t.Helper()
		fm, ok := vRes["findings"].(map[string]any)
		if !ok {
			t.Fatalf("%s: unexpected findings shape %v", label, vRes)
		}
		for k, v := range fm {
			if n, _ := v.(float64); n != 0 {
				t.Fatalf("%s: expected 0 findings, got %s=%v (%v)", label, k, v, fm)
			}
		}
	}

	// Apply any pending promote/sidecar ops for the new duplicates so the library is fully synced.
	p, counts := e.plan()
	if planTotal(counts) > 0 {
		e.waitDone(e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})["job_id"].(string))
	}
	// After sync, storage plan must be completely empty (virtual copies must not create ops!).
	p, counts = e.plan()
	if planTotal(counts) != 0 {
		t.Fatalf("expected empty plan after syncing duplicates + vc, got %v (%v)", counts, p)
	}

	// 3. Quick & deep storage verify must report ZERO findings (duplicates are legitimate files, VCs excluded).
	for _, depth := range []string{"quick", "deep"} {
		vJob := e.ok(202, "POST", "/api/storage/verify", map[string]any{"depth": depth})
		vRes := e.waitDone(vJob["job_id"].(string))
		assertNoFindings(depth+" verify", vRes)
	}

	// 4. Prime SSD original cache with master's FileSHA+Ext, then trash master + VC, apply the
	//    trash storage op so master moves to .okphotos/trash/, and empty trash.
	//    Because dup1 & dup2 still share that content SHA, EmptyTrash must NOT evict the cached original
	//    and must leave dup1 & dup2 completely intact on disk!
	origKey := cache.Key{SHA: master.FileSHA(), Ext: filepath.Ext(master.Name)}
	if err := e.cache.SetCap(cache.Originals, 100<<20); err != nil {
		t.Fatal(err)
	}
	fBytes, err := os.ReadFile(filepath.Join(e.roots[master.Tier], filepath.FromSlash(master.StoredPath)))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := e.cache.Put(cache.Originals, origKey, bytes.NewReader(fBytes)); err != nil {
		t.Fatal(err)
	}
	if !e.cache.Contains(cache.Originals, origKey) {
		t.Fatalf("cache missing entry right after Put (cap=%d)", e.cache.Cap(cache.Originals))
	}
	e.ok(200, "POST", "/api/assets/trash", map[string]any{"ids": []any{masterID}, "trashed": true, "with_copies": true})
	p, counts = e.plan()
	if counts["trash"] != 1 {
		t.Fatalf("expected 1 trash op (master only, not vc), got %v", counts)
	}
	e.waitDone(e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})["job_id"].(string))
	emptyJob := e.ok(202, "POST", "/api/storage/trash/empty", map[string]any{"confirm": true})
	emptyRes := e.waitDone(emptyJob["job_id"].(string))
	if emptyRes["assets"].(float64) != 1 {
		t.Fatalf("EmptyTrash assets = %v, want 1", emptyRes)
	}

	if !e.cache.Contains(cache.Originals, origKey) {
		t.Fatal("EmptyTrash evicted cached original that is still referenced by surviving duplicates")
	}
	dup1After := getAsset(dup1ID)
	dup1DiskAfter := filepath.Join(e.roots[dup1After.Tier], filepath.FromSlash(dup1After.StoredPath))
	if _, err := os.Stat(dup1DiskAfter); err != nil {
		t.Fatalf("dup1 file gone after trashing original: %v", err)
	}
	// Deep verify after emptying trash still reports 0 findings.
	vJob := e.ok(202, "POST", "/api/storage/verify", map[string]any{"depth": "deep"})
	assertNoFindings("deep verify after empty trash", e.waitDone(vJob["job_id"].(string)))

	// 5. Duplicate fails with 503 root_offline when the storage root holding the original is offline
	//    and the original is not in cache/inbox, leaving no orphan catalog row.
	if err := e.cache.Remove(cache.Originals, origKey); err != nil {
		t.Fatal(err)
	}
	pickedPath := e.roots["picked"]
	aside := pickedPath + ".offline"
	if err := os.Rename(pickedPath, aside); err != nil {
		t.Fatal(err)
	}
	defer os.Rename(aside, pickedPath)
	time.Sleep(40 * time.Millisecond)
	beforeCount := len(e.assets())
	m := e.fails(503, "root_offline", "POST", "/api/assets/duplicate", map[string]any{"ids": []any{dup1ID}})
	if m["root"] != "picked" && m["root"] != "working" {
		t.Fatalf("root_offline payload: %v", m)
	}
	if afterCount := len(e.assets()); afterCount != beforeCount {
		t.Fatalf("failed duplicate changed asset count: %d -> %d (dup1=%d)", beforeCount, afterCount, dup1ID)
	}

	// 6. Atomic multi-asset failure: corrupting the second asset's file on disk causes phase 1
	//    staging checksum verification to fail on item #2, leaving ZERO new catalog rows and
	//    ZERO leftover d_* directories in STATE/inbox for item #1!
	if err := os.Rename(aside, pickedPath); err != nil {
		t.Fatal(err)
	}
	time.Sleep(40 * time.Millisecond)
	dup2After := getAsset(dup2ID)
	dup2Disk := filepath.Join(e.roots[dup2After.Tier], filepath.FromSlash(dup2After.StoredPath))
	origDup2Bytes, err := os.ReadFile(dup2Disk)
	if err != nil {
		t.Fatal(err)
	}
	// Flip a byte in dup2 on disk so staging fails its SHA-256 verification after dup1 staged cleanly.
	corrupt := append([]byte(nil), origDup2Bytes...)
	corrupt[0] ^= 0xff
	if err := os.WriteFile(dup2Disk, corrupt, 0o600); err != nil {
		t.Fatal(err)
	}
	defer os.WriteFile(dup2Disk, origDup2Bytes, 0o600)

	beforeBatchCount := len(e.assets())
	resp := e.do("POST", "/api/assets/duplicate", map[string]any{"ids": []any{dup1ID, dup2ID}})
	if resp.status == 200 {
		t.Fatal("expected batch duplicate with corrupt second source to fail")
	}
	if afterBatchCount := len(e.assets()); afterBatchCount != beforeBatchCount {
		t.Fatalf("atomic batch duplicate failure leaked catalog rows: %d -> %d", beforeBatchCount, afterBatchCount)
	}
	inboxEntries, _ := os.ReadDir(filepath.Join(e.state, "inbox"))
	for _, en := range inboxEntries {
		if len(en.Name()) >= 2 && en.Name()[:2] == "d_" {
			t.Fatalf("atomic batch duplicate failure left behind staged inbox dir %s", en.Name())
		}
	}
	// Restore picked aside rename guard: pickedPath is already restored, make sure defer is harmless.
	_ = fmt.Sprintf("verified %d", dup2ID)
}
