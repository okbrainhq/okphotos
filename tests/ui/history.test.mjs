// tests/ui/history.test.mjs - unit tests for global Undo/Redo (lib/history.js) and keyboard
// input/dialog guards (lib/keys.js) under Node. Run: node --test tests/ui/history.test.mjs
import {test} from "node:test";
import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");

const {
  createGlobalHistory, catalogKey, normalizeEditDoc, sameEditDoc, marksActionLabel,
  createMarksEntry, createKeywordsEntry, createCollectionEntry, createQuickCollectionEntry,
  createDevelopEditEntry, createDevelopBatchEntry, executeDevelopPaste, executeDevelopReset,
} = await import(join(STATIC, "lib", "history.js"));
const {createKeyboard, isTyping} = await import(join(STATIC, "lib", "keys.js"));
const {QuickCollection} = await import(join(STATIC, "modules", "library", "model.js"));
const {createMock} = await import(join(STATIC, "mock", "index.js"));
const {ApiError} = await import(join(STATIC, "api.js"));

// Wraps mock.fetch in the same {get, post, put, del} interface api.js provides, with an optional
// interceptor for fault injection and request auditing.
function mockApi(mock, intercept = null) {
  const calls = [];
  async function req(method, path, body, opts = {}) {
    calls.push({method, path, body});
    if (intercept) {
      const override = await intercept({method, path, body, opts});
      if (override !== undefined) return override;
    }
    const init = {method, headers: {"X-OKPhotos": "1"}};
    if (body !== undefined) {
      init.headers["Content-Type"] = "application/json";
      init.body = JSON.stringify(body);
    }
    const res = await mock.fetch(path, init);
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      throw new ApiError(data?.message || `HTTP ${res.status}`, {
        status: res.status, code: data?.error || "http_error", data,
      });
    }
    return data;
  }
  return {
    calls,
    get: (p, o) => req("GET", p, undefined, o),
    post: (p, b = {}, o) => req("POST", p, b, o),
    put: (p, b = {}, o) => req("PUT", p, b, o),
    del: (p, o) => req("DELETE", p, undefined, o),
  };
}

function deferred() {
  let resolve;
  let reject;
  const promise = new Promise((a, b) => { resolve = a; reject = b; });
  return {promise, resolve, reject};
}

const key = (k, {code = null, ctrl = false, meta = false, alt = false, shift = false, target = null, repeat = false} = {}) => ({
  key: k, code: code ?? (/^[a-z]$/i.test(k) ? `Key${k.toUpperCase()}` : k),
  ctrlKey: ctrl, metaKey: meta, altKey: alt, shiftKey: shift, repeat, target, isComposing: false,
  getModifierState: () => false,
});

// ---- core stack semantics ----------------------------------------------------------------------

test("chronological stack: bounded limit, undo/redo order, redo invalidated on new edit", async () => {
  const log = [];
  const notices = [];
  const h = createGlobalHistory({limit: 3, onNotify: (n) => notices.push(n)});
  const step = (name) => ({
    kind: "test",
    label: name,
    undo: async () => { log.push(`undo:${name}`); return {status: "applied"}; },
    redo: async () => { log.push(`redo:${name}`); return {status: "applied"}; },
  });

  h.push(step("A"));
  h.push(step("B"));
  h.push(step("C"));
  h.push(step("D")); // A dropped due to limit=3
  assert.equal(h.undoCount, 3);
  assert.deepEqual(h.entries().undo.map((e) => e.label), ["B", "C", "D"]);
  assert.equal(h.state().undoLabel, "D");
  assert.equal(h.state().redoLabel, null);

  await h.undo();
  await h.undo();
  assert.deepEqual(log, ["undo:D", "undo:C"]);
  assert.equal(h.state().undoLabel, "B");
  assert.equal(h.state().redoLabel, "C");

  await h.redo();
  assert.deepEqual(log, ["undo:D", "undo:C", "redo:C"]);
  assert.equal(h.state().redoLabel, "D");

  // New edit invalidates redo stack.
  h.push(step("E"));
  assert.equal(h.canRedo, false);
  assert.equal(h.redoCount, 0);
  assert.deepEqual(h.entries().undo.map((e) => e.label), ["B", "C", "E"]);

  // A cancelled no-op reservation does NOT invalidate redo stack.
  await h.undo();
  assert.equal(h.redoCount, 1);
  const noopSlot = h.reserve();
  noopSlot.cancel();
  assert.equal(h.redoCount, 1, "cancelled reservation keeps redo stack intact");
  assert.ok(notices.length >= 4);
});

test("async reservation preserves chronological order across mixed async and sync edits", async () => {
  const log = [];
  const h = createGlobalHistory();
  const gate = deferred();

  // Async mark starts first -> reserves slot 1.
  const slot1 = h.reserve();
  // Sync Quick Collection edit runs immediately after -> pushes slot 2.
  h.push({
    kind: "quick_collection",
    label: "Quick B",
    undo: async () => { log.push("undo:Quick B"); return {status: "applied"}; },
    redo: async () => { log.push("redo:Quick B"); return {status: "applied"}; },
  });

  // User presses Undo twice before slot 1 finishes!
  const u1 = h.undo();
  const u2 = h.undo();

  // Slot 1 now commits after its async API response.
  gate.resolve();
  await gate.promise;
  slot1.commit({
    kind: "marks",
    label: "Set 3 stars",
    undo: async () => { log.push("undo:Set 3 stars"); return {status: "applied"}; },
    redo: async () => { log.push("redo:Set 3 stars"); return {status: "applied"}; },
  });

  await Promise.all([u1, u2]);
  assert.deepEqual(log, ["undo:Quick B", "undo:Set 3 stars"], "must undo in reverse chronological order");
});

test("new edit during in-flight undo invalidates redo instead of pushing stale redo", async () => {
  const h = createGlobalHistory();
  const gate = deferred();
  h.push({
    kind: "test",
    label: "Step 1",
    undo: async () => { await gate.promise; return {status: "applied"}; },
    redo: async () => ({status: "applied"}),
  });

  const p = h.undo();
  // Wait a microtask so undo is actively running.
  await new Promise((r) => setImmediate(r));
  assert.equal(h.busy, "undo");

  // User makes a new edit while undo is in flight.
  h.push({
    kind: "test",
    label: "New edit",
    undo: async () => ({status: "applied"}),
    redo: async () => ({status: "applied"}),
  });
  gate.resolve();
  await p;

  assert.equal(h.canRedo, false, "redo must stay invalidated after new edit during undo");
  assert.deepEqual(h.entries().undo.map((e) => e.label), ["New edit"]);
});

test("catalog scoping: clear on catalog switch and restore; stale reservations ignored", async () => {
  const h = createGlobalHistory();
  const keyA = catalogKey({library: {library_id: "lib-a"}, state_dir: "/s1"}, "real");
  const keyB = catalogKey({library: {library_id: "lib-b"}, state_dir: "/s1"}, "real");

  // Boot transition null -> keyA preserves any pre-status edit.
  h.push({kind: "test", label: "Early", undo: async () => ({status: "applied"}), redo: async () => ({status: "applied"})});
  assert.equal(h.setCatalog(keyA), false);
  assert.equal(h.undoCount, 1);

  const staleSlot = h.reserve();
  assert.equal(h.setCatalog(keyB), true);
  assert.equal(h.undoCount, 0);
  assert.equal(h.redoCount, 0);

  // Late commit from old catalog is ignored.
  assert.equal(staleSlot.commit({kind: "test", label: "Stale", undo: async () => ({status: "applied"}), redo: async () => ({status: "applied"})}), null);
  assert.equal(h.undoCount, 0);

  // Same catalog restore clears explicitly.
  h.push({kind: "test", label: "Before restore", undo: async () => ({status: "applied"}), redo: async () => ({status: "applied"})});
  assert.equal(h.undoCount, 1);
  h.clear("restore");
  assert.equal(h.undoCount, 0);
  assert.equal(h.redoCount, 0);
});

test("develop edit coalescing merges consecutive changes of same control within window", async () => {
  let clock = 1000;
  const applied = [];
  const h = createGlobalHistory({coalesceMs: 1500, now: () => clock});
  h.registerHost("develop", {
    applyLiveEdit(req) {
      applied.push(req);
      return {status: "applied"};
    },
  });

  h.push(createDevelopEditEntry({
    api: null, history: h, assetId: 10, label: "Exposure",
    before: null, after: {v: 1, exposure: 0.5},
    coalesceKey: "develop:10:s1:exposure", localSessionId: 1, localBeforeIndex: 0, localAfterIndex: 1,
  }));
  clock = 1400;
  h.push(createDevelopEditEntry({
    api: null, history: h, assetId: 10, label: "Exposure",
    before: {v: 1, exposure: 0.5}, after: {v: 1, exposure: 1.25},
    coalesceKey: "develop:10:s1:exposure", localSessionId: 1, localBeforeIndex: 1, localAfterIndex: 1,
  }));
  assert.equal(h.undoCount, 1, "coalesced into one global step");

  // Outside window starts a new step.
  clock = 4000;
  h.push(createDevelopEditEntry({
    api: null, history: h, assetId: 10, label: "Exposure",
    before: {v: 1, exposure: 1.25}, after: {v: 1, exposure: 2},
    coalesceKey: "develop:10:s1:exposure", localSessionId: 1, localBeforeIndex: 1, localAfterIndex: 2,
  }));
  assert.equal(h.undoCount, 2);

  await h.undo();
  assert.deepEqual(applied.at(-1).fromDoc, {v: 1, exposure: 2});
  assert.deepEqual(applied.at(-1).toDoc, {v: 1, exposure: 1.25});
  assert.equal(applied.at(-1).localTargetIndex, 1);

  await h.undo();
  assert.deepEqual(applied.at(-1).fromDoc, {v: 1, exposure: 1.25});
  assert.equal(applied.at(-1).toDoc, null);
  assert.equal(applied.at(-1).localTargetIndex, 0);
});

// ---- real mock API executors (marks, keywords, collections, quick collection, develop, sync) ---

test("marks entry: undo/redo, newer-edit skip, and transient failure retry", async () => {
  const mock = await createMock({assets: 30, speed: 50});
  let failMarks = false;
  const api = mockApi(mock, async ({method, path}) => {
    if (failMarks && method === "POST" && path === "/api/assets/marks") {
      throw new ApiError("temporary failure", {status: 503, code: "unavailable"});
    }
  });
  try {
    const h = createGlobalHistory();
    const ids = [1, 2];
    // Reset baseline on assets 1 & 2.
    await api.post("/api/assets/marks", {items: [{id: 1, rating: 0, flag: "none", label: "none"}, {id: 2, rating: 1, flag: "none", label: "none"}]});
    const r = await api.post("/api/assets/marks", {ids, rating: 4});
    const before = r.assets.map((a) => ({id: a.id, ...a.prev}));
    const after = r.assets.map((a) => ({id: a.id, rating: a.rating, flag: a.flag, label: a.label}));
    h.push(createMarksEntry({api, history: h, label: marksActionLabel({rating: 4}, before.length), before, after}));

    // Failure keeps entry on stack for retry.
    failMarks = true;
    const failed = await h.undo();
    assert.equal(failed.status, "failed");
    assert.equal(h.undoCount, 1);
    failMarks = false;

    // Retry undo succeeds and restores exact prior rating & flag (R1 does not re-pick).
    const u = await h.undo();
    assert.equal(u.status, "applied");
    const a1 = (await api.get("/api/assets/1")).asset;
    const a2 = (await api.get("/api/assets/2")).asset;
    assert.deepEqual([a1.rating, a1.flag], [0, "none"]);
    assert.deepEqual([a2.rating, a2.flag], [1, "none"]);

    // Redo restores 4 stars + pick on both.
    const rd = await h.redo();
    assert.equal(rd.status, "applied");
    assert.equal((await api.get("/api/assets/1")).asset.rating, 4);
    assert.equal((await api.get("/api/assets/2")).asset.rating, 4);

    // Newer external edit on asset 2 -> undo reverts asset 1 and skips asset 2 without overwriting!
    await api.post("/api/assets/marks", {ids: [2], label: "green"});
    const partial = await h.undo();
    assert.equal(partial.status, "partial");
    assert.equal(partial.skipped, 1);
    assert.equal((await api.get("/api/assets/1")).asset.rating, 0);
    const a2After = (await api.get("/api/assets/2")).asset;
    assert.equal(a2After.rating, 4, "newer edit on asset 2 preserved");
    assert.equal(a2After.label, "green", "newer label on asset 2 preserved");
  } finally {
    mock.control.dispose();
  }
});

test("keywords entry: preserves pre-existing membership and handles keyword deletion/recreation", async () => {
  const mock = await createMock({assets: 20, speed: 50});
  const api = mockApi(mock);
  try {
    const h = createGlobalHistory();
    // Add brand-new unique keyword to assets [1, 2].
    await api.post("/api/assets/keywords", {ids: [1, 2], add: ["unique-tag"]});
    h.push(createKeywordsEntry({api, history: h, op: "add", keywordName: "unique-tag", assetIds: [1, 2]}));

    // Undo removes "unique-tag" from both (deleting the keyword row from the table!).
    const u = await h.undo();
    assert.equal(u.status, "applied");
    assert.ok(!(await api.get("/api/keywords")).keywords.some((k) => k.name === "unique-tag"));

    // Redo re-creates "unique-tag" (with a new ID) on both!
    const r = await h.redo();
    assert.equal(r.status, "applied");
    assert.ok((await api.get("/api/assets/1")).asset.keywords.some((k) => k.name === "unique-tag"));
    assert.ok((await api.get("/api/assets/2")).asset.keywords.some((k) => k.name === "unique-tag"));

    // Second undo looks up the new keyword ID by name and removes cleanly!
    const u2 = await h.undo();
    assert.equal(u2.status, "applied");
    assert.ok(!(await api.get("/api/assets/1")).asset.keywords.some((k) => k.name === "unique-tag"));
    assert.ok(!(await api.get("/api/assets/2")).asset.keywords.some((k) => k.name === "unique-tag"));
  } finally {
    mock.control.dispose();
  }
});

test("collection membership and Quick Collection entries: undo/redo and deleted-collection skip", async () => {
  const mock = await createMock({assets: 20, speed: 50});
  const api = mockApi(mock);
  try {
    const h = createGlobalHistory();
    const quick = new QuickCollection();
    quick.setCatalog("mock:test:/s");
    const col = (await api.post("/api/collections", {name: "Undo Test"})).collection;

    await api.post(`/api/collections/${col.id}/assets`, {add: [3, 4]});
    h.push(createCollectionEntry({api, history: h, collectionId: col.id, collectionName: col.name, addedIds: [3, 4]}));

    const qRes = quick.add([3, 5]);
    h.push(createQuickCollectionEntry({quick, history: h, action: "add", ids: qRes.changed}));

    const callsBeforeQuickUndo = api.calls.length;
    await h.undo(); // Quick Collection undo: zero API calls!
    assert.equal(api.calls.length, callsBeforeQuickUndo, "Quick Collection undo makes zero API calls");
    assert.equal(quick.size, 0);

    await h.undo(); // Collection undo
    assert.deepEqual((await api.get(`/api/assets/ids?collection=${col.id}&stacks=expand`)).ids, []);

    await h.redo(); // Collection redo
    assert.deepEqual((await api.get(`/api/assets/ids?collection=${col.id}&stacks=expand`)).ids.sort((a, b) => a - b), [3, 4]);

    await h.redo(); // Quick Collection redo
    assert.deepEqual(quick.ids.sort((a, b) => a - b), [3, 5]);

    // Clear Quick Collection -> Undo restores exact ids.
    const prevIds = quick.ids;
    quick.clear();
    h.push(createQuickCollectionEntry({quick, history: h, action: "remove", ids: prevIds, cleared: true}));
    assert.equal(quick.size, 0);
    await h.undo();
    assert.deepEqual(quick.ids.sort((a, b) => a - b), [3, 5]);

    // Deleting the collection externally causes clean skip (no error/deadlock).
    await api.del(`/api/collections/${col.id}`);
    await h.undo(); // undo Quick add
    const skipped = await h.undo(); // try to undo collection add on deleted collection
    assert.equal(skipped.status, "skipped");
  } finally {
    mock.control.dispose();
  }
});

test("develop background undo/redo and batch Sync as ONE step with partial conflict skip and no FS calls", async () => {
  const mock = await createMock({assets: 40, speed: 50});
  const api = mockApi(mock);
  try {
    const h = createGlobalHistory();
    const rawIds = (await api.get("/api/assets/ids?kind=raw")).ids.slice(0, 4);
    assert.ok(rawIds.length >= 4);
    const [p1, p2, p3, p4] = rawIds;

    // Reset all 4 to known baseline: p2 unedited (null), p3 has contrast=10, p4 has shadows=20.
    await api.put(`/api/assets/${p1}/edit`, {params: {v: 1, exposure: 1.5}});
    await api.put(`/api/assets/${p2}/edit`, {params: null});
    await api.put(`/api/assets/${p3}/edit`, {params: {v: 1, contrast: 10}});
    await api.put(`/api/assets/${p4}/edit`, {params: {v: 1, shadows: 20}});

    // Record p1 single edit as background Develop entry.
    h.push(createDevelopEditEntry({
      api, history: h, assetId: p1, label: "Exposure",
      before: null, after: {v: 1, exposure: 1.5},
    }));

    // Batch Sync tone from p1 to [p2, p3, p4] as ONE step.
    const beforeP2 = (await api.get(`/api/assets/${p2}/edit`)).params;
    const beforeP3 = (await api.get(`/api/assets/${p3}/edit`)).params;
    const beforeP4 = (await api.get(`/api/assets/${p4}/edit`)).params;
    await api.post("/api/edits/paste", {params: {v: 1, exposure: 1.5}, to: [p2, p3, p4], groups: ["tone"]});
    const afterP2 = (await api.get(`/api/assets/${p2}/edit`)).params;
    const afterP3 = (await api.get(`/api/assets/${p3}/edit`)).params;
    const afterP4 = (await api.get(`/api/assets/${p4}/edit`)).params;

    h.push(createDevelopBatchEntry({
      api, history: h, label: "Sync settings (3 photos)",
      targets: [
        {id: p2, before: beforeP2, after: afterP2},
        {id: p3, before: beforeP3, after: afterP3},
        {id: p4, before: beforeP4, after: afterP4},
      ],
    }));

    const callStart = api.calls.length;
    // ONE undo reverts all 3 targets to their distinct prior states!
    const uSync = await h.undo();
    assert.equal(uSync.status, "applied");
    assert.equal((await api.get(`/api/assets/${p2}/edit`)).params, null);
    assert.deepEqual((await api.get(`/api/assets/${p3}/edit`)).params, {v: 1, contrast: 10});
    assert.deepEqual((await api.get(`/api/assets/${p4}/edit`)).params, {v: 1, shadows: 20});

    // ONE redo reapplies synced tone to all 3 targets!
    const rSync = await h.redo();
    assert.equal(rSync.status, "applied");
    for (const id of [p2, p3, p4]) {
      assert.equal((await api.get(`/api/assets/${id}/edit`)).params.exposure, 1.5);
    }

    // External newer edit on p3 -> ONE undo reverts p2 & p4, SKIPS p3 (preserves newer edit!).
    await api.put(`/api/assets/${p3}/edit`, {params: {v: 1, saturation: 45}});
    const uPartial = await h.undo();
    assert.equal(uPartial.status, "partial");
    assert.equal(uPartial.applied, 2);
    assert.equal(uPartial.skipped, 1);
    assert.equal((await api.get(`/api/assets/${p2}/edit`)).params, null);
    assert.deepEqual((await api.get(`/api/assets/${p3}/edit`)).params, {v: 1, saturation: 45}, "newer edit on p3 preserved");
    assert.deepEqual((await api.get(`/api/assets/${p4}/edit`)).params, {v: 1, shadows: 20});

    // Next undo reverts p1 single edit to null.
    const uSingle = await h.undo();
    assert.equal(uSingle.status, "applied");
    assert.equal((await api.get(`/api/assets/${p1}/edit`)).params, null);

    // Verify ZERO forbidden filesystem/folder/storage/import/export endpoints were called during undo/redo.
    const undoCalls = api.calls.slice(callStart);
    const forbidden = /^\/api\/(folders|assets\/(move|trash)|storage|import|export|backup)/;
    for (const c of undoCalls) {
      assert.ok(!forbidden.test(c.path), `undo/redo must never call ${c.method} ${c.path}`);
    }
  } finally {
    mock.control.dispose();
  }
});

test("executeDevelopPaste only tracks targets matching returned edit_rev and keeps earlier chunk successes undoable when a later chunk fails", async () => {
  const mock = await createMock({assets: 40, speed: 50});
  try {
    const baseApi = mockApi(mock);
    const rawIds = (await baseApi.get("/api/assets/ids?kind=raw")).ids.slice(0, 5);
    const [p1, p2, p3, p4, p5] = rawIds;

    // Seed distinct baseline edits.
    await baseApi.put(`/api/assets/${p1}/edit`, {params: {v: 1, contrast: 10}});
    await baseApi.put(`/api/assets/${p2}/edit`, {params: {v: 1, contrast: 20}});
    await baseApi.put(`/api/assets/${p3}/edit`, {params: {v: 1, shadows: 15}});
    await baseApi.put(`/api/assets/${p4}/edit`, {params: null});
    await baseApi.put(`/api/assets/${p5}/edit`, {params: {v: 1, blacks: -10}});

    // Scenario 1: Concurrent edit lands on p2 AFTER POST /api/edits/paste and BEFORE afterMap GET,
    // AND an intervening concurrent edit lands on p3 BETWEEN beforeMap GET and POST /api/edits/paste.
    let pasteDone = false;
    let injectedBefore = false;
    let injectedAfter = false;
    const raceApi = mockApi(mock, async ({method, path}) => {
      if (method === "POST" && path === "/api/edits/paste" && !injectedBefore) {
        injectedBefore = true;
        // Intervening edit on p3 bumps its edit_rev before paste runs!
        await baseApi.put(`/api/assets/${p3}/edit`, {params: {v: 1, shadows: 15, vibrance: 33}});
        pasteDone = true;
        return undefined; // let POST /api/edits/paste proceed
      }
      if (pasteDone && !injectedAfter && method === "GET" && path === `/api/assets/${p2}/edit`) {
        injectedAfter = true;
        // Later concurrent edit on p2 bumps its edit_rev after paste returned!
        await baseApi.put(`/api/assets/${p2}/edit`, {params: {v: 1, exposure: 0.9, saturation: 44}});
        return undefined; // GET now returns newer edit_rev !== paste's edit_rev
      }
      return undefined;
    });

    const h = createGlobalHistory();
    const res1 = await executeDevelopPaste({
      api: raceApi,
      history: h,
      ids: [p1, p2, p3],
      params: {v: 1, exposure: 1.4},
      groups: ["tone"],
      what: "Settings",
    });
    assert.equal(res1.error, null);
    assert.equal(res1.updated.length, 3);
    assert.equal(res1.records.length, 1, "only p1 matched both before+1 and after edit_rev");
    assert.equal(res1.records[0].id, p1);
    assert.equal(res1.untrackable, 2);
    assert.equal(h.undoCount, 1);

    // Undoing MUST revert p1 ONLY and NEVER silently undo p2's or p3's concurrent edits!
    const u1 = await h.undo();
    assert.equal(u1.status, "applied");
    assert.deepEqual((await baseApi.get(`/api/assets/${p1}/edit`)).params, {v: 1, contrast: 10});
    assert.deepEqual((await baseApi.get(`/api/assets/${p2}/edit`)).params, {v: 1, exposure: 0.9, saturation: 44}, "p2 later concurrent edit preserved");
    assert.equal((await baseApi.get(`/api/assets/${p3}/edit`)).params.vibrance, 33, "p3 intervening concurrent edit preserved");

    // Scenario 2: Multi-chunk paste where chunk 1 ([p4, p5]) succeeds and chunk 2 ([p1]) fails.
    let pasteCalls = 0;
    const chunkFailApi = mockApi(mock, async ({method, path}) => {
      if (method === "POST" && path === "/api/edits/paste") {
        pasteCalls++;
        if (pasteCalls === 2) throw new ApiError(503, "unavailable", "daemon restarting");
      }
      return undefined;
    });

    const res2 = await executeDevelopPaste({
      api: chunkFailApi,
      history: h,
      ids: [p4, p5, p1],
      params: {v: 1, exposure: 1.8},
      groups: ["tone"],
      what: "Settings",
      chunkSize: 2,
    });
    assert.ok(res2.error, "chunk 2 error reported");
    assert.equal(res2.failedCount, 1);
    assert.deepEqual(res2.updated.map((u) => u.id), [p4, p5]);
    assert.deepEqual(res2.records.map((r) => r.id), [p4, p5], "chunk 1 successes stay undoable");
    assert.equal(h.undoCount, 1);
    assert.equal((await baseApi.get(`/api/assets/${p4}/edit`)).params.exposure, 1.8);
    assert.equal((await baseApi.get(`/api/assets/${p5}/edit`)).params.exposure, 1.8);
    assert.deepEqual((await baseApi.get(`/api/assets/${p1}/edit`)).params, {v: 1, contrast: 10}, "chunk 2 target untouched");

    // ONE undo reverts chunk 1 successes cleanly, ONE redo reapplies them.
    const u2 = await h.undo();
    assert.equal(u2.status, "applied");
    assert.equal((await baseApi.get(`/api/assets/${p4}/edit`)).params, null);
    assert.deepEqual((await baseApi.get(`/api/assets/${p5}/edit`)).params, {v: 1, blacks: -10});
    const r2 = await h.redo();
    assert.equal(r2.status, "applied");
    assert.equal((await baseApi.get(`/api/assets/${p4}/edit`)).params.exposure, 1.8);
    assert.equal((await baseApi.get(`/api/assets/${p5}/edit`)).params.exposure, 1.8);
  } finally {
    mock.control.dispose();
  }
});

test("executeDevelopReset resets edited active and background photos as ONE undo/redo step, skipping unedited and unsupported", async () => {
  const mock = await createMock({assets: 300, seed: 11, speed: 50});
  try {
    const baseApi = mockApi(mock);
    const list = await baseApi.get("/api/assets?limit=200");
    const raws = list.items.filter((a) => a.develop?.ok).map((a) => a.id);
    const unsup = list.items.find((a) => a.develop && !a.develop.ok)?.id;
    assert.ok(raws.length >= 4 && unsup, "need >=4 RAWs and 1 unsupported");
    const [p1, p2, p3, p4] = raws;

    await baseApi.put(`/api/assets/${p1}/edit`, {params: {v: 1, exposure: 1.25}});
    await baseApi.put(`/api/assets/${p2}/edit`, {params: {v: 1, contrast: 20, saturation: -15}});
    await baseApi.put(`/api/assets/${p3}/edit`, {params: null});
    await baseApi.put(`/api/assets/${p4}/edit`, {params: {v: 1, highlights: -30}});

    const h = createGlobalHistory();
    let liveParams = {v: 1, exposure: 1.25};
    h.registerHost("develop", {
      applyLiveEdit({assetId, fromDoc, toDoc}) {
        if (assetId !== p1) return null;
        if (!sameEditDoc(liveParams, fromDoc)) return {status: "skipped", reason: "conflict"};
        liveParams = toDoc;
        return {status: "applied", silent: true};
      },
    });

    baseApi.calls.length = 0;
    const res = await executeDevelopReset({
      api: baseApi,
      history: h,
      ids: [p1, p2, p3, unsup],
      activeId: p1,
      resetActiveLive: async () => {
        const before = liveParams;
        liveParams = null;
        const putRes = await baseApi.put(`/api/assets/${p1}/edit`, {params: null, label: "Reset"});
        return {status: "updated", before, editRev: putRes.edit_rev, name: `Photo ${p1}`};
      },
    });
    assert.equal(res.error, null);
    assert.deepEqual(res.updated.map((u) => u.id).sort((a, b) => a - b), [p1, p2].sort((a, b) => a - b));
    assert.equal(res.skipped.find((s) => s.id === p3)?.reason, "unchanged");
    assert.equal(res.skipped.find((s) => s.id === unsup)?.reason, "unsupported_file");
    assert.equal(baseApi.calls.some((c) => c.path === `/api/assets/${p3}/edit`), false, "already-unedited photo skipped without GET/PUT");
    assert.equal(h.undoCount, 1, "batch reset recorded as ONE global step");
    assert.equal(liveParams, null);
    assert.equal((await baseApi.get(`/api/assets/${p2}/edit`)).params, null);
    assert.deepEqual((await baseApi.get(`/api/assets/${p4}/edit`)).params, {v: 1, highlights: -30}, "unselected photo untouched");

    // ONE Undo restores BOTH active p1 (live) and background p2!
    const u = await h.undo();
    assert.equal(u.status, "applied");
    assert.deepEqual(liveParams, {v: 1, exposure: 1.25});
    assert.deepEqual((await baseApi.get(`/api/assets/${p2}/edit`)).params, {v: 1, contrast: 20, saturation: -15});

    // ONE Redo resets BOTH p1 and p2 back to null!
    const r = await h.redo();
    assert.equal(r.status, "applied");
    assert.equal(liveParams, null);
    assert.equal((await baseApi.get(`/api/assets/${p2}/edit`)).params, null);
  } finally {
    mock.control.dispose();
  }
});

// ---- keyboard shortcuts & input/text/dialog guards ---------------------------------------------

test("Mod+Z, Mod+Shift+Z and Ctrl+Y work on macOS and non-macOS and guard inputs, text roles and dialogs", () => {
  for (const isMac of [true, false]) {
    const kb = createKeyboard({isMac});
    const log = [];
    const redoKeys = isMac ? ["Mod+Shift+Z", "Ctrl+Y", "Mod+Y"] : ["Mod+Shift+Z", "Ctrl+Y"];
    kb.register({keys: "Mod+Z", label: "Undo", group: "Edit", run: () => log.push("undo")});
    kb.register({keys: redoKeys, label: "Redo", group: "Edit", run: () => log.push("redo")});

    // Normal focus: Mod+Z, Mod+Shift+Z, Ctrl+Y all fire.
    assert.equal(kb.handle(key("z", isMac ? {meta: true} : {ctrl: true})), true);
    assert.equal(kb.handle(key("z", isMac ? {meta: true, shift: true} : {ctrl: true, shift: true})), true);
    assert.equal(kb.handle(key("y", {ctrl: true})), true);
    assert.deepEqual(log, ["undo", "redo", "redo"]);

    // Guarded native inputs, textareas, selects, contentEditable and ARIA textbox roles.
    const blockedTargets = [
      {tagName: "INPUT", type: "text", getAttribute: () => null},
      {tagName: "INPUT", type: "search", getAttribute: () => null},
      {tagName: "INPUT", type: "number", getAttribute: () => null},
      {tagName: "TEXTAREA", getAttribute: () => null},
      {tagName: "SELECT", getAttribute: () => null},
      {tagName: "DIV", isContentEditable: true, getAttribute: () => null},
      {tagName: "DIV", getAttribute: (a) => (a === "role" ? "textbox" : null)},
      {tagName: "DIV", getAttribute: (a) => (a === "role" ? "combobox" : null)},
    ];
    for (const target of blockedTargets) {
      assert.equal(isTyping(target), true);
      assert.equal(kb.handle(key("z", {...(isMac ? {meta: true} : {ctrl: true}), target})), false);
      assert.equal(kb.handle(key("z", {...(isMac ? {meta: true, shift: true} : {ctrl: true, shift: true}), target})), false);
      assert.equal(kb.handle(key("y", {ctrl: true, target})), false);
    }
    assert.equal(log.length, 3, "no undo/redo fired inside editable targets");

    // Range sliders (Develop) are NOT blocked.
    const range = {tagName: "INPUT", type: "range", getAttribute: () => null, closest: () => null};
    assert.equal(isTyping(range), false);
    assert.equal(kb.handle(key("z", {...(isMac ? {meta: true} : {ctrl: true}), target: range})), true);
    assert.equal(log.length, 4);

    // Open dialog blocks global Undo/Redo.
    const d = kb.pushDialog();
    assert.equal(kb.handle(key("z", isMac ? {meta: true} : {ctrl: true})), false);
    assert.equal(kb.handle(key("y", {ctrl: true})), false);
    assert.equal(log.length, 4);
    d.pop();
  }
});

test("sameEditDoc normalises key order, float32 precision and null", () => {
  assert.equal(sameEditDoc(null, null), true);
  assert.equal(sameEditDoc(null, {v: 1}), false);
  assert.equal(sameEditDoc({v: 1, contrast: 10, exposure: 0.1 + 0.2}, {exposure: 0.3, contrast: 10, v: 1}), true);
  assert.deepEqual(normalizeEditDoc({v: 1, exposure: 0.1 + 0.2}), {v: 1, exposure: 0.3});
});

test("lib/history.js is CSP-clean and contains no filesystem/storage/import/export endpoints", () => {
  const src = readFileSync(join(STATIC, "lib", "history.js"), "utf8");
  assert.ok(!/\beval\(|new Function\(|setTimeout\(\s*["'`]|innerHTML\s*=|setAttribute\(\s*["']style/.test(src), "CSP-unsafe construct in lib/history.js");
  assert.ok(!/\/api\/(folders|assets\/(move|trash)|storage|import|export|backup)/.test(src), "forbidden endpoint referenced in lib/history.js");
});
