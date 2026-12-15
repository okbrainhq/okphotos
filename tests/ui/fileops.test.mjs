// tests/ui/fileops.test.mjs - unit tests for lib/fileops.js and mock virtual copy / duplicate / delete-guard endpoints.
import {describe, it} from "node:test";
import assert from "node:assert/strict";

import {buildDeleteConfirmation, confirmAndDeleteAssets} from "../../internal/server/static/lib/fileops.js";
import {createMock} from "../../internal/server/static/mock/index.js";

describe("buildDeleteConfirmation", () => {
  it("explains single original photo moves to trash", () => {
    const plan = buildDeleteConfirmation([{id: 10, name: "IMG_0010.DNG"}], [10]);
    assert.equal(plan.title, "Delete “IMG_0010.DNG”?");
    assert.match(plan.message, /Moves this photo to the trash/i);
    assert.equal(plan.confirmLabel, "Move to trash");
    assert.equal(plan.needsWithCopies, false);
    assert.equal(plan.stackExtra, 0);
    assert.equal(plan.extraCopies, 0);
  });

  it("explains standalone virtual copy deletion leaves underlying original untouched", () => {
    const plan = buildDeleteConfirmation([
      {id: 21, name: "IMG_0010 (Copy 1).DNG", copy_of: 10, copy_name: "Copy 1"},
    ], [21]);
    assert.equal(plan.title, "Delete virtual copy “IMG_0010 (Copy 1).DNG”?");
    assert.match(plan.message, /original file is not touched/i);
    assert.equal(plan.confirmLabel, "Delete virtual copy");
    assert.equal(plan.needsWithCopies, false);
  });

  it("explains multiple virtual copies without masters", () => {
    const plan = buildDeleteConfirmation([
      {id: 21, name: "A (Copy 1).DNG", copy_of: 10},
      {id: 22, name: "A (Copy 2).DNG", copy_of: 10},
    ], [21, 22]);
    assert.equal(plan.title, "Delete 2 virtual copies?");
    assert.match(plan.message, /original files are not touched/i);
    assert.equal(plan.needsWithCopies, false);
  });

  it("warns about paired stack files and surviving virtual copies on selected master", () => {
    const plan = buildDeleteConfirmation([
      {id: 10, name: "IMG_0010.DNG", stack: {id: 7, count: 2}, virtual_copy_count: 2},
    ], [10]);
    assert.equal(plan.stackExtra, 1);
    assert.equal(plan.extraCopies, 2);
    assert.equal(plan.needsWithCopies, true);
    assert.match(plan.message, /1 paired stack file/);
    assert.match(plan.message, /2 virtual copies sharing these files/);
  });

  it("does not double-count virtual copies already included in the selection", () => {
    const plan = buildDeleteConfirmation([
      {id: 10, name: "IMG_0010.DNG", virtual_copy_count: 1},
      {id: 21, name: "IMG_0010 (Copy 1).DNG", copy_of: 10},
    ], [10, 21]);
    assert.equal(plan.mastersCount, 1);
    assert.equal(plan.vcopiesCount, 1);
    assert.equal(plan.extraCopies, 0);
    assert.equal(plan.needsWithCopies, false);
    assert.equal(plan.title, "Delete 2 items?");
    assert.match(plan.message, /1 original photo/);
    assert.match(plan.message, /1 virtual copy/);
  });
});

describe("confirmAndDeleteAssets", () => {
  it("does not call API when user cancels confirmation", async () => {
    const calls = [];
    const api = {
      post: async (path, body) => {
        calls.push({path, body});
        if (path === "/api/assets/batch") return {items: [{id: 5, name: "A.DNG"}]};
        throw new Error("should not call trash after cancel");
      },
    };
    const ui = {
      confirm: async () => false,
      toast: () => { throw new Error("should not toast on cancel"); },
    };
    const res = await confirmAndDeleteAssets({api, ui, ids: [5]});
    assert.equal(res.cancelled, true);
    assert.equal(calls.length, 1);
    assert.equal(calls[0].path, "/api/assets/batch");
  });

  it("passes with_copies: true when master has surviving virtual copies", async () => {
    let trashBody = null;
    const toasts = [];
    const api = {
      post: async (path, body) => {
        if (path === "/api/assets/batch") return {items: [{id: 5, name: "A.DNG", virtual_copy_count: 1}]};
        if (path === "/api/assets/trash") {
          trashBody = body;
          return {assets: [{id: 5, trashed_at: "2026-01-01T00:00:00Z"}, {id: 99, trashed_at: "2026-01-01T00:00:00Z"}]};
        }
        throw new Error(`unexpected ${path}`);
      },
    };
    const ui = {
      confirm: async () => true,
      toast: (t) => toasts.push(t),
    };
    const res = await confirmAndDeleteAssets({api, ui, ids: [5]});
    assert.equal(res.cancelled, false);
    assert.deepEqual(trashBody, {ids: [5], trashed: true, with_stack: true, with_copies: true});
    assert.deepEqual(res.ids, [5, 99]);
    assert.equal(toasts.length, 1);
  });

  it("resolves hidden stack partners and their virtual copies before confirming", async () => {
    let confirmOpts = null;
    let trashBody = null;
    const api = {
      get: async (path) => {
        if (path === "/api/assets/10") return {asset: {id: 10, stack_members: [10, 11]}};
        throw new Error(`unexpected GET ${path}`);
      },
      post: async (path, body) => {
        if (path === "/api/assets/batch") {
          const all = {
            10: {id: 10, name: "IMG_10.DNG", stack: {id: 4, count: 2}, virtual_copy_count: 0},
            11: {id: 11, name: "IMG_10.JPG", stack: {id: 4, count: 2}, virtual_copy_count: 2},
          };
          return {items: body.ids.map((id) => all[id]).filter(Boolean)};
        }
        if (path === "/api/assets/trash") {
          trashBody = body;
          return {assets: [{id: 10}, {id: 11}, {id: 101}, {id: 102}]};
        }
        throw new Error(`unexpected POST ${path}`);
      },
    };
    const ui = {
      confirm: async (opts) => { confirmOpts = opts; return true; },
      toast: () => {},
    };
    const res = await confirmAndDeleteAssets({api, ui, ids: [10]});
    assert.equal(res.cancelled, false);
    assert.equal(res.plan.stackExtra, 1);
    assert.equal(res.plan.extraCopies, 2);
    assert.equal(res.plan.needsWithCopies, true);
    assert.deepEqual(res.plan.affectedMasterIds, [10, 11]);
    assert.match(confirmOpts.message, /1 paired stack file/);
    assert.match(confirmOpts.message, /2 virtual copies sharing these files/);
    assert.deepEqual(trashBody, {ids: [10], trashed: true, with_stack: true, with_copies: true});
  });

  it("aborts deletion without confirming when required summaries cannot be resolved", async () => {
    let confirmCalled = false;
    const toasts = [];
    const api = {
      post: async (path) => {
        if (path === "/api/assets/batch") throw new Error("daemon unreachable");
        throw new Error(`should not call ${path}`);
      },
    };
    const ui = {
      confirm: async () => { confirmCalled = true; return true; },
      toast: (t) => toasts.push(t),
    };
    const res = await confirmAndDeleteAssets({api, ui, ids: [5]});
    assert.equal(res.cancelled, true);
    assert.equal(res.aborted, true);
    assert.equal(confirmCalled, false);
    assert.equal(toasts[0]?.kind, "error");
  });

  it("runs beforeDelete only on confirm and aborts trash if beforeDelete returns false", async () => {
    let beforeCalls = 0;
    let trashCalled = false;
    const api = {
      post: async (path) => {
        if (path === "/api/assets/batch") return {items: [{id: 5, name: "A.DNG"}]};
        if (path === "/api/assets/trash") { trashCalled = true; return {assets: [{id: 5}]}; }
        throw new Error(`unexpected ${path}`);
      },
    };
    const ui = {confirm: async () => false, toast: () => {}};
    await confirmAndDeleteAssets({api, ui, ids: [5], beforeDelete: async () => { beforeCalls++; return true; }});
    assert.equal(beforeCalls, 0, "beforeDelete must not run when cancelled");

    ui.confirm = async () => true;
    const aborted = await confirmAndDeleteAssets({api, ui, ids: [5], beforeDelete: async () => { beforeCalls++; return false; }});
    assert.equal(beforeCalls, 1);
    assert.equal(aborted.cancelled, true);
    assert.equal(trashCalled, false, "trash must not be called when beforeDelete returns false");
  });
});

describe("mock file ops endpoints", () => {
  const H = {"X-OKPhotos": "1", "Content-Type": "application/json"};
  const req = async (m, method, path, body) => {
    const r = await m.fetch(path, {method, headers: H, body: body === undefined ? undefined : JSON.stringify(body)});
    return {status: r.status, body: await r.json()};
  };

  it("supports virtual copy, copy-of-copy, independent edits, delete protection, and physical duplicate", async () => {
    const m = await createMock({speed: 100});
    try {
      const list = await req(m, "GET", "/api/assets?kind=raw&limit=5");
      const master = list.body.items[0];
      assert.ok(master, "need a RAW asset in mock");

      // Save an edit on master before creating a virtual copy.
      const edM = await req(m, "PUT", `/api/assets/${master.id}/edit`, {params: {v: 1, exposure: 0.7}, label: "Master"});
      assert.equal(edM.status, 200);

      // Create virtual copy of master.
      const vc1Res = await req(m, "POST", "/api/assets/virtual-copy", {ids: [master.id]});
      assert.equal(vc1Res.status, 200);
      const vc1 = vc1Res.body.assets[0];
      assert.equal(vc1.copy_of, master.id);
      assert.equal(vc1.copy_name, "Copy 1");
      assert.notEqual(vc1.sha, master.sha);

      // VC inherits master edit, and modifying VC does not modify master.
      const vc1EditBefore = await req(m, "GET", `/api/assets/${vc1.id}/edit`);
      assert.equal(vc1EditBefore.body.params.exposure, 0.7);
      await req(m, "PUT", `/api/assets/${vc1.id}/edit`, {params: {v: 1, exposure: -1.4}, label: "Dark"});
      const masterEditAfter = await req(m, "GET", `/api/assets/${master.id}/edit`);
      assert.equal(masterEditAfter.body.params.exposure, 0.7);

      // Virtual copy of virtual copy links directly to root master while snapshotting VC1's edit.
      const vc2Res = await req(m, "POST", "/api/assets/virtual-copy", {ids: [vc1.id]});
      assert.equal(vc2Res.status, 200);
      const vc2 = vc2Res.body.assets[0];
      assert.equal(vc2.copy_of, master.id);
      assert.equal(vc2.copy_name, "Copy 2");
      const vc2Edit = await req(m, "GET", `/api/assets/${vc2.id}/edit`);
      assert.equal(vc2Edit.body.params.exposure, -1.4);

      // Duplicate of VC1 creates standalone file (no copy_of) with VC1's edit.
      const dupRes = await req(m, "POST", "/api/assets/duplicate", {ids: [vc1.id]});
      assert.equal(dupRes.status, 200);
      const dup = dupRes.body.assets[0];
      assert.equal(dup.copy_of, undefined);
      assert.match(dup.name, /copy/i);
      const dupEdit = await req(m, "GET", `/api/assets/${dup.id}/edit`);
      assert.equal(dupEdit.body.params.exposure, -1.4);

      // Deleting VC2 alone removes only VC2 and leaves master + VC1 intact.
      const delVc2 = await req(m, "POST", "/api/assets/trash", {ids: [vc2.id], trashed: true});
      assert.equal(delVc2.status, 200);
      assert.equal(delVc2.body.assets[0].deleted, true);
      const vc2Gone = await req(m, "GET", `/api/assets/${vc2.id}`);
      assert.equal(vc2Gone.status, 404);

      // Trashing master while VC1 survives fails with 409 has_virtual_copies unless with_copies=true.
      const blocked = await req(m, "POST", "/api/assets/trash", {ids: [master.id], trashed: true});
      assert.equal(blocked.status, 409);
      assert.equal(blocked.body.error, "has_virtual_copies");

      const okTrash = await req(m, "POST", "/api/assets/trash", {ids: [master.id], trashed: true, with_copies: true});
      assert.equal(okTrash.status, 200);
      assert.equal(okTrash.body.assets.length, 2);

      // Duplicate remains completely unaffected after master + VC are trashed.
      const dupStill = await req(m, "GET", `/api/assets/${dup.id}`);
      assert.equal(dupStill.status, 200);
      assert.equal(dupStill.body.asset.trashed_at, null);
    } finally {
      m.dispose?.();
    }
  });
});
