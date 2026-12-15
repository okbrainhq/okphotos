// tests/ui/folders.test.mjs - unit tests for Library Folders pure logic (modules/library/folders.js)
// and mock API folder/import integration (empty nested folders, rename, move, collision/cycle guards).
import {test} from "node:test";
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const F = await import(join(STATIC, "modules", "library", "folders.js"));
const IM = await import(join(STATIC, "modules", "import", "model.js"));
const {createMock} = await import(join(STATIC, "mock", "index.js"));

const H = {"X-OKPhotos": "1", "Content-Type": "application/json"};
async function call(mock, method, path, body) {
  const res = await mock.fetch(path, {method, headers: H, body: body === undefined ? undefined : JSON.stringify(body)});
  return {status: res.status, body: await res.json()};
}
async function until(fn, ms = 8000) {
  const end = Date.now() + ms;
  for (;;) {
    const v = await fn();
    if (v) return v;
    if (Date.now() > end) throw new Error("timed out");
    await new Promise((r) => setTimeout(r, 10));
  }
}

test("folderNameError enforces API.md 4.2 folder naming rules", () => {
  assert.equal(F.folderNameError("2026-12 Kyoto"), null);
  assert.equal(F.folderNameError("日本語フォルダ"), null);
  assert.equal(F.folderNameError("a".repeat(255)), null);
  for (const bad of ["", "a/b", ".", "..", ".hidden", " lead", "trail ", "bad\tname", "bad\x00name", "bad\u0085name", "a".repeat(256), "é".repeat(128)]) {
    assert.ok(F.folderNameError(bad), `expected error for ${JSON.stringify(bad)}`);
  }
});

test("siblingCollision, descendants, ancestors, canMoveFolderTo, and validMoveTargets", () => {
  const folders = [
    {id: 1, parent_id: null, name: "2026", path: "2026"},
    {id: 2, parent_id: 1, name: "Kyoto", path: "2026/Kyoto"},
    {id: 3, parent_id: 2, name: "Day 1", path: "2026/Kyoto/Day 1"},
    {id: 4, parent_id: null, name: "Archive", path: "Archive"},
    {id: 5, parent_id: 4, name: "kyoto", path: "Archive/kyoto"},
    {id: 6, parent_id: null, name: "Trips", path: "Trips"},
  ];

  assert.equal(F.siblingCollision(folders, 4, "KYOTO")?.id, 5);
  assert.equal(F.siblingCollision(folders, 4, "KYOTO", 5), null);
  assert.equal(F.siblingCollision(folders, null, "trips")?.id, 6);
  assert.deepEqual([...F.folderDescendantIds(folders, 1)].sort(), [1, 2, 3]);
  assert.deepEqual(F.ancestorIds(folders, 3), [2, 1]);
  assert.deepEqual(F.ancestorIds(folders, 1), []);

  // Cycles refused.
  assert.equal(F.canMoveFolderTo(folders, 1, 1).ok, false);
  assert.equal(F.canMoveFolderTo(folders, 1, 2).ok, false);
  assert.equal(F.canMoveFolderTo(folders, 1, 3).ok, false);

  // Sibling collision refused (moving 2026/Kyoto into Archive where Archive/kyoto exists).
  const clash = F.canMoveFolderTo(folders, 2, 4);
  assert.equal(clash.ok, false);
  assert.match(clash.error, /already exists/);

  // No-op move to current parent.
  assert.deepEqual(F.canMoveFolderTo(folders, 2, 1), {ok: true, noop: true, error: null});
  assert.deepEqual(F.canMoveFolderTo(folders, 1, null), {ok: true, noop: true, error: null});

  // Valid moves: under another folder or root.
  assert.deepEqual(F.canMoveFolderTo(folders, 2, 6), {ok: true, noop: false, error: null});
  assert.deepEqual(F.canMoveFolderTo(folders, 2, null), {ok: true, noop: false, error: null});

  // validMoveTargets excludes self and descendants and flags current/collision.
  const targets = F.validMoveTargets(folders, 2);
  assert.deepEqual(targets.map((t) => t.id), [null, 1, 4, 5, 6]);
  assert.equal(targets.find((t) => t.id === 1).current, true);
  assert.equal(targets.find((t) => t.id === 4).collision, true);
  assert.equal(targets.find((t) => t.id === 6).collision, false);

  assert.equal(F.previewFolderPath(folders, 6, "Kyoto"), "Trips/Kyoto");
  assert.equal(F.previewFolderPath(folders, null, "Kyoto"), "Kyoto");
});

test("mock: create empty nested folder, rename, move, and import into it without duplicates", async () => {
  const mock = await createMock({assets: 200, seed: 7, speed: 100});
  try {
    const parent = await call(mock, "POST", "/api/folders", {op: "create", parent_id: null, name: "Projects"});
    assert.equal(parent.status, 200);
    const child = await call(mock, "POST", "/api/folders", {op: "create", parent_id: parent.body.folder.id, name: "Empty Target"});
    assert.equal(child.status, 200);
    assert.equal(child.body.folder.path, "Projects/Empty Target");
    assert.equal(child.body.folder.count_recursive, 0);

    // Import destination helpers find and recognize the empty nested folder.
    const list1 = (await call(mock, "GET", "/api/folders")).body.folders;
    assert.ok(IM.matchFolders(list1, "", list1.length).some((f) => f.id === child.body.folder.id));
    const info = IM.destInfo(list1, "projects/empty target");
    assert.equal(info.exists, true);
    assert.equal(info.folder.id, child.body.folder.id);

    // Import into the empty nested folder using case-different path.
    const sc = await call(mock, "POST", "/api/import/scan", {source: "/media/mock/CARD/DCIM/101MOCK", dest_folder: "projects/empty target"});
    assert.equal(sc.status, 202);
    await until(async () => (await call(mock, "GET", `/api/import/scan/${sc.body.scan_id}`)).body.state === "done");
    const imp = await call(mock, "POST", "/api/import", {scan_id: sc.body.scan_id, exclude: []});
    assert.equal(imp.status, 202);
    const job = await until(async () => {
      const r = await call(mock, "GET", `/api/jobs/${imp.body.job_id}`);
      return r.body.job.state === "done" && r.body.job;
    });
    assert.equal(job.result.dest_folder_id, child.body.folder.id);
    assert.equal(job.result.imported, 48);

    const list2 = (await call(mock, "GET", "/api/folders")).body.folders;
    const sameMatches = list2.filter((f) => f.path.toLowerCase() === "projects/empty target");
    assert.equal(sameMatches.length, 1, "no duplicate folder created");
    assert.equal(sameMatches[0].count_recursive, 48);

    // Rename & move the populated folder and verify counts/paths stay intact.
    const ren = await call(mock, "POST", "/api/folders", {op: "rename", id: child.body.folder.id, name: "Imported Target"});
    assert.equal(ren.status, 200);
    assert.equal(ren.body.folder.path, "Projects/Imported Target");
    assert.equal(ren.body.affected_assets, 48);

    const mvRoot = await call(mock, "POST", "/api/folders", {op: "move", id: child.body.folder.id, parent_id: null});
    assert.equal(mvRoot.status, 200);
    assert.equal(mvRoot.body.folder.path, "Imported Target");
    assert.equal(mvRoot.body.folder.parent_id, null);
    assert.equal(mvRoot.body.folder.count_recursive, 48);

    // Move selected assets from Imported Target into Projects.
    const idsRes = await call(mock, "GET", `/api/assets/ids?folder=${child.body.folder.id}`);
    assert.equal(idsRes.status, 200);
    const toMove = idsRes.body.ids.slice(0, 3);
    const mvAssets = await call(mock, "POST", "/api/assets/move", {ids: toMove, folder_id: parent.body.folder.id});
    assert.equal(mvAssets.status, 200);
    assert.ok(mvAssets.body.assets.length >= 3);
    assert.ok(mvAssets.body.assets.every((a) => a.folder_id === parent.body.folder.id));
    const list3 = (await call(mock, "GET", "/api/folders")).body.folders;
    assert.equal(list3.find((f) => f.id === parent.body.folder.id).count, mvAssets.body.assets.length);
  } finally {
    mock.control.dispose();
  }
});

test("photo drag helpers: draggedAssetIds, parseAssetDragData, and canMoveAssetsToFolder", () => {
  const order = [10, 20, 30, 40];
  const indexOf = (id) => order.indexOf(id);
  const sel = {ids: new Set([30, 10]), has(id) { return this.ids.has(id); }};

  // Dragging a selected photo drags the entire selection ordered by view order.
  assert.deepEqual(F.draggedAssetIds(sel, 30, indexOf), [10, 30]);
  // Dragging an unselected photo drags only that photo.
  assert.deepEqual(F.draggedAssetIds(sel, 20, indexOf), [20]);
  assert.deepEqual(F.draggedAssetIds(sel, 0, indexOf), []);
  assert.deepEqual(F.draggedAssetIds(sel, null, indexOf), []);

  assert.deepEqual(F.parseAssetDragData("[30, 10, 30, -1, \"bad\", 20]"), [30, 10, 20]);
  assert.deepEqual(F.parseAssetDragData("not-json"), []);
  assert.deepEqual(F.parseAssetDragData(""), []);

  const folders = [
    {id: 1, parent_id: null, name: "Trips", path: "Trips"},
    {id: 2, parent_id: 1, name: "Kyoto", path: "Trips/Kyoto"},
    {id: 3, parent_id: null, name: "Archive", path: "Archive"},
  ];
  const folderByAsset = new Map([[10, 2], [20, 2], [30, 1]]);
  const getFolderId = (id) => folderByAsset.get(id) ?? null;

  assert.equal(F.canMoveAssetsToFolder(folders, [], 3, {getFolderId}).ok, false);
  assert.equal(F.canMoveAssetsToFolder(folders, [10], null, {getFolderId}).ok, false);
  assert.equal(F.canMoveAssetsToFolder(folders, [10], 999, {getFolderId}).ok, false);

  // All selected photos already in target folder -> noop.
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [10, 20], 2, {getFolderId}), {ok: true, noop: true, moveIds: [], error: null});

  // Mixed folders -> only photos not yet in target are included in moveIds.
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [10, 30], 1, {getFolderId}), {ok: true, noop: false, moveIds: [10], error: null});

  // Uncached asset ids in non-recursive current folder -> noop; recursive -> allowed.
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [99], 2, {getFolderId, currentFolderId: 2, recursive: false}), {ok: true, noop: true, moveIds: [], error: null});
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [99], 2, {getFolderId, currentFolderId: 2, recursive: true}), {ok: true, noop: false, moveIds: [99], error: null});

  // Virtual copies cannot be moved independently of their master, unless their master moves too
  // (directly or via stack expansion).
  const assets = new Map([
    [10, {folder_id: 2, copy_of: null, stack: null}],
    [11, {folder_id: 2, copy_of: 10, stack: null}],             // VC of 10
    [20, {folder_id: 2, copy_of: null, stack: {id: 20, count: 2}}], // RAW top of stack 20
    [21, {folder_id: 2, copy_of: null, stack: {id: 20, count: 2}}], // JPEG sibling in stack 20
    [22, {folder_id: 2, copy_of: 21, stack: null}],             // VC of cached stack sibling 21
    [23, {folder_id: 2, copy_of: 29, stack: null}],             // VC of uncached hidden member 29
  ]);
  const vcOpts = {
    getFolderId: (id) => assets.get(id)?.folder_id ?? null,
    getCopyOf: (id) => assets.get(id)?.copy_of ?? null,
    getStack: (id) => (assets.has(id) ? assets.get(id).stack : undefined),
  };
  // Standalone VC onto another folder -> rejected.
  const vcAlone = F.canMoveAssetsToFolder(folders, [11], 3, vcOpts);
  assert.equal(vcAlone.ok, false);
  assert.match(vcAlone.error, /virtual copies/i);
  // Standalone VC onto its own folder -> noop.
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [11], 2, vcOpts), {ok: true, noop: true, moveIds: [], error: null});
  // Master + its VC together -> allowed.
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [10, 11], 3, vcOpts), {ok: true, noop: false, moveIds: [10, 11], error: null});
  // Stack top + VC of cached stack sibling -> allowed (stack expansion moves sibling).
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [20, 22], 3, vcOpts), {ok: true, noop: false, moveIds: [20, 22], error: null});
  // Stack top + VC of uncached master -> deferred to server when a multi-member stack is dragged.
  assert.deepEqual(F.canMoveAssetsToFolder(folders, [20, 23], 3, vcOpts), {ok: true, noop: false, moveIds: [20, 23], error: null});
  // Non-stacked photo + VC of uncached master -> rejected (no stack expansion possible).
  assert.equal(F.canMoveAssetsToFolder(folders, [10, 23], 3, vcOpts).ok, false);
});

test("defaultNewFolderParentId picks the right parent folder in Import Destination", () => {
  const folders = [
    {id: 1, parent_id: null, name: "Trips", path: "Trips"},
    {id: 2, parent_id: 1, name: "Kyoto", path: "Trips/Kyoto"},
  ];
  assert.equal(IM.defaultNewFolderParentId(folders, ""), null);
  assert.equal(IM.defaultNewFolderParentId(folders, "trips"), 1);
  assert.equal(IM.defaultNewFolderParentId(folders, "Trips/Kyoto"), 2);
  assert.equal(IM.defaultNewFolderParentId(folders, "Trips/New Sub"), 1);
  assert.equal(IM.defaultNewFolderParentId(folders, "Brand New"), null);
});
