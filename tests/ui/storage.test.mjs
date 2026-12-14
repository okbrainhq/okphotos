// tests/ui/storage.test.mjs - unit tests of the pure logic of the Storage, Backup and Settings
// modules (WP-D5, modules/storage/model.js) and of the mock behaviour they rely on (the backup
// section revised by WP-B6, retrying operations, failing probes, resumable deep verify).
//   node --test tests/ui/storage.test.mjs
import {test, describe} from "node:test";
import assert from "node:assert/strict";
import * as M from "../../internal/server/static/modules/storage/model.js";
import {createMock} from "../../internal/server/static/mock/index.js";

const st = (o) => new Map(Object.entries(o));
const ALL_ON = st({working: "online", picked: "online", backup: "online"});
const plan = (groups, extra = {}) => ({plan_id: "p_1", groups: groups.map(([kind, count, bytes = count * 10, held = false, blocked = 0]) => ({kind, count, bytes, held, blocked})), ...extra});

describe("plan groups and Apply", () => {
  const p = plan([["promote", 12], ["demote", 1, 85, true], ["move", 0], ["sidecar_put", 40], ["trash", 2]]);

  test("Apply never takes a held group, and sends its kinds explicitly in plan order", () => {
    const all = new Set(M.SYNC_KINDS);
    assert.deepEqual(M.selectableKinds(p, ALL_ON), ["promote", "sidecar_put", "trash"]);
    assert.deepEqual(M.applyKinds(p, all, ALL_ON), ["promote", "sidecar_put", "trash"]);
    assert.deepEqual(M.applyKinds(p, new Set(["demote", "trash"]), ALL_ON), ["trash"], "a held group cannot be selected into Apply");
    assert.deepEqual(M.heldGroups(p).map((g) => g.kind), ["demote"]);
    assert.deepEqual(M.totalsOf(p, ["promote", "trash"]), {count: 14, bytes: 140});
  });

  test("with auto_demote (demote not held) demotions are part of Apply", () => {
    const q = plan([["promote", 1], ["demote", 3]]);
    assert.deepEqual(M.applyKinds(q, new Set(M.SYNC_KINDS), ALL_ON), ["promote", "demote"]);
    assert.equal(M.heldGroups(q).length, 0);
  });

  test("an offline root blocks the groups that need it; nothing is offered on it", () => {
    const off = st({working: "online", picked: "offline", backup: "online"});
    const q = plan([["promote", 5, 50, false, 0], ["demote", 2, 20, true, 0], ["move", 3, 30, false, 1], ["sidecar_put", 4, 4, false, 4], ["trash", 1]]);
    const s = M.groupStatus(q.groups[0], off);
    assert.equal(s.fullyBlocked, true, "promote needs both tiers (the live root state wins over a stale count)");
    assert.match(s.reason, /picked root offline/);
    assert.equal(M.groupStatus(q.groups[1], off).fullyBlocked, true, "a held demotion is blocked too");
    assert.equal(M.groupStatus(q.groups[2], off).partlyBlocked, true, "a move on the working root can still run");
    assert.equal(M.groupStatus(q.groups[3], off).fullyBlocked, true, "every sidecar write is blocked");
    assert.deepEqual(M.selectableKinds(q, off), ["move", "trash"]);
    assert.equal(M.rootsProblem(off, ["working"]), null);
    assert.equal(M.rootsProblem(st({working: "stalled"}), ["working", "picked"]), "working root stalled, picked root unknown");
  });

  test("roots an operation needs", () => {
    assert.deepEqual(M.rootsForKind("promote"), ["working", "picked"]);
    assert.equal(M.rootsForKind("trash"), null);
    assert.deepEqual(M.rootsForItem({kind: "trash", src: {root: "picked"}, dst: {root: "picked"}}), ["picked"]);
    assert.deepEqual(M.rootsForItem({kind: "sidecar_put", src: null, dst: {root: "working"}}), ["working"]);
  });
});

describe("results, tones, summaries", () => {
  test("apply outcome: done, failed with reason, retrying, blocked, cancelled", () => {
    const r = {batch_id: 31, ops: 54, done: 51, failed: 1, blocked: 1, skipped: 0, retrying: 1, bytes: 9, by_kind: {}};
    assert.deepEqual(M.applyOutcome({state: "done", result: r}), {tone: "error", text: "51 of 54 done · 1 failed · 1 retrying · 1 blocked"});
    assert.equal(M.applyOutcome({state: "done", result: {...r, failed: 0}}).tone, "attention");
    assert.equal(M.applyOutcome({state: "done", result: {...r, failed: 0, retrying: 0, blocked: 0}}).tone, "good");
    assert.match(M.applyOutcome({state: "failed", error: {error: "io_error", message: "input/output error"}}).text, /input\/output error \(io_error\)/);
    assert.match(M.applyOutcome({state: "cancelled", result: {done: 3, ops: 9}}).text, /3 of 9.*nothing is lost/);
    assert.deepEqual(M.applyResultRows(r).map((x) => x.key), ["done", "failed", "retrying", "blocked"]);
  });

  test("op and snapshot tones", () => {
    assert.equal(M.opTone("failed"), "error");
    assert.equal(M.opTone("retrying"), "attention");
    assert.equal(M.opTone("done"), "good");
    assert.equal(M.snapshotTone("missing"), "error");
    assert.equal(M.snapshotTone("local"), "attention");
    assert.equal(M.snapshotTone("unverified"), "info");
    assert.equal(M.phaseIndex("release"), 1);
  });

  test("probe summary: failed required steps, informational ones, steps not reached", () => {
    const s = M.probeSummary({ok: false, steps: [
      {name: "mkdir", ok: true}, {name: "put_small", ok: true}, {name: "put_large", ok: true}, {name: "fetch_small", ok: true},
      {name: "fetch_large", ok: true}, {name: "mtime", ok: false, error: "mtime not preserved"}, {name: "rename", ok: false, error: "EXDEV"},
    ]});
    assert.equal(s.ok, false);
    assert.deepEqual(s.failed.map((x) => x.name), ["rename"]);
    assert.deepEqual(s.warnings.map((x) => x.name), ["mtime"]);
    assert.deepEqual(s.skipped, ["remove", "free_space"]);
    assert.equal(M.probeSummary(null), null);
  });

  test("findings rows and totals", () => {
    const f = {missing: 1, unknown: 3, size_mismatch: 0, hash_mismatch: 0, leftover_part: 2, both_tiers: 1, sidecar_stale: 4};
    assert.equal(M.findingsTotal(f), 11);
    assert.equal(M.findingRows(f).length, 7);
    assert.equal(M.findingRows(f).find((r) => r.key === "unknown").n, 3);
  });
});

describe("settings and paths", () => {
  test("settingsPatch sends only what changed, nested", () => {
    const a = {apply: {policy: "manual", at: "02:00", idle_minutes: 15}, auto_demote: false, cache: {originals_cap_bytes: 1e11, previews_cap_bytes: 2e10}};
    const b = M.clone(a);
    assert.deepEqual(M.settingsPatch(a, b), {});
    b.apply.policy = "idle";
    b.cache.previews_cap_bytes = 3e10;
    assert.deepEqual(M.settingsPatch(a, b), {apply: {policy: "idle"}, cache: {previews_cap_bytes: 3e10}});
    b.auto_demote = true;
    assert.deepEqual(Object.keys(M.settingsPatch(a, b)), ["apply", "auto_demote", "cache"]);
    assert.equal(M.getPath(b, "apply.policy"), "idle");
    assert.deepEqual(M.setPath({}, "backup.schedule.at", "03:00"), {backup: {schedule: {at: "03:00"}}});
  });

  test("field checks", () => {
    assert.equal(M.checkHHMM("03:00"), null);
    assert.ok(M.checkHHMM("3:00"));
    assert.ok(M.checkHHMM("24:00"));
    assert.equal(M.checkInt(15, 15, 10080), null);
    assert.ok(M.checkInt(14, 15, 10080));
    assert.ok(M.checkInt(1.5, 1, 8));
    assert.equal(M.gbToBytes("100"), 1e11);
    assert.equal(M.gbToBytes("0"), 0);
    assert.equal(M.gbToBytes(""), null);
    assert.equal(M.gbToBytes("-1"), null);
    assert.equal(M.gbToBytes("x"), null);
    assert.equal(M.bytesToGb(2e10), "20");
    assert.equal(M.bytesToGb(0), "0");
  });

  test("root paths: absolute and clean, different, none inside another", () => {
    assert.equal(M.checkRootPath("/mnt/photos"), null);
    assert.ok(M.checkRootPath("photos"));
    assert.equal(M.checkRootPath("okdisk://nas/Photos/A%20B"), null);
    for (const p of ["nas", "nas:0/P", "nas:65536/P", "nas/P/", "nas/P//a", "nas/P/%2e%2e", "nas/P%2Fa", "nas/P?x", "me@nas/P"]) assert.ok(M.checkRootPath(`okdisk://${p}`));
    assert.equal(M.overlapProblem({working: "/a", picked: "okdisk://nas/Photos", backup: "okdisk://NAS:8773/Photos2"}), null);
    assert.equal(M.overlapProblem({working: "okdisk://nas/Photos", backup: "okdisk://NAS:8773/Photos/b"}).role, "backup");
    assert.ok(M.checkRootPath("/mnt/photos/"));
    assert.ok(M.checkRootPath("/mnt//photos"));
    assert.ok(M.checkRootPath("/mnt/../photos"));
    assert.ok(M.checkRootPath(""));
    assert.equal(M.checkRootPath("", {optional: true}), null);
    assert.equal(M.checkRootPath("okdisk://nas:8773/Photos/previews", {optional: true}), null);
    assert.equal(M.overlapProblem({working: "/a", picked: "/b", backup: "/c", previews: null}), null);
    assert.equal(M.overlapProblem({working: "okdisk://nas/Photos", picked: "/b", backup: "/c", previews: "okdisk://NAS:8773/Photos/previews"}).role, "previews");
    assert.equal(M.overlapProblem({working: "/a", picked: "/b", backup: "/c"}), null);
    assert.equal(M.overlapProblem({working: "/a", picked: "/a/b", backup: "/c"}).role, "picked");
    assert.match(M.overlapProblem({working: "/a", picked: "/a", backup: "/c"}).text, /Same folder/);
    assert.equal(M.overlapProblem({working: "/ab", picked: "/a", backup: "/c"}), null, "a common prefix is not containment");
  });

  test("virtual list window", () => {
    assert.deepEqual(M.visibleRange(0, 300, 30, 50000, 5), {first: 0, last: 15});
    assert.deepEqual(M.visibleRange(30000, 300, 30, 50000, 5), {first: 995, last: 1015});
    assert.deepEqual(M.visibleRange(1499700, 300, 30, 50000, 5), {first: 49985, last: 49999});
    assert.deepEqual(M.visibleRange(0, 300, 30, 0), {first: 0, last: -1});
  });
});

// ---- the mock (API.md 8, 9) -------------------------------------------------------------------

function client(mock) {
  const call = async (method, path, body) => {
    const init = {method, headers: {"X-OKPhotos": "1"}};
    if (body !== undefined) { init.headers["Content-Type"] = "application/json"; init.body = JSON.stringify(body); }
    const res = await mock.fetch(path, init);
    return {status: res.status, data: await res.json()};
  };
  const ok = async (method, path, body, status = 200) => {
    const r = await call(method, path, body);
    assert.equal(r.status, status, `${method} ${path}: ${JSON.stringify(r.data)}`);
    return r.data;
  };
  const waitJob = async (id, ms = 20000) => {
    const end = Date.now() + ms;
    for (;;) {
      const j = (await ok("GET", `/api/jobs/${id}`)).job;
      if (["done", "failed", "cancelled"].includes(j.state)) return j;
      if (Date.now() > end) throw new Error(`job ${id} still ${j.state}`);
      await new Promise((r) => setTimeout(r, 10));
    }
  };
  return {call, ok, waitJob};
}

describe("mock: backup (API.md 9 as revised by WP-B6)", () => {
  test("with the backup root offline nothing is taken or staged; the job fails with root_offline", async () => {
    const mock = await createMock({assets: 500, speed: 50});
    const api = client(mock);
    const before = (await api.ok("GET", "/api/backup")).snapshots.length;
    mock.control.setRootState("backup", "offline");
    const {job_id: id} = await api.ok("POST", "/api/backup/run", {}, 202);
    const j = await api.waitJob(id);
    assert.equal(j.state, "failed");
    assert.equal(j.error.error, "root_offline");
    const b = await api.ok("GET", "/api/backup");
    assert.equal(b.snapshots.length, before, "no snapshot recorded");
    assert.ok(b.snapshots.every((s) => s.state !== "local"), "nothing staged");
    assert.equal(b.state, "failed");
    assert.equal(b.error.error, "root_offline");
    mock.control.setRootState("backup", "online");
    const ok = await api.waitJob((await api.ok("POST", "/api/backup/run", {}, 202)).job_id);
    assert.equal(ok.state, "done");
    assert.equal(ok.result.snapshot.state, "ok");
    assert.equal(ok.result.snapshot.latest, true);
    const after = await api.ok("GET", "/api/backup");
    assert.equal(after.state, "idle");
    assert.equal(after.error, null);
    assert.equal(after.snapshots.filter((s) => s.latest).length, 1);
    mock.control.dispose();
  });

  test("a running backup lists its snapshot as local until it is verified", async () => {
    const mock = await createMock({assets: 300, speed: 2});
    const api = client(mock);
    const {job_id: id} = await api.ok("POST", "/api/backup/run", {}, 202);
    let sawLocal = false;
    for (let k = 0; k < 200 && !sawLocal; k++) {
      sawLocal = (await api.ok("GET", "/api/backup")).snapshots.some((s) => s.state === "local");
      await new Promise((r) => setTimeout(r, 10));
    }
    assert.ok(sawLocal, "a local snapshot while running");
    assert.equal((await api.waitJob(id)).state, "done");
    assert.ok((await api.ok("GET", "/api/backup")).snapshots.every((s) => s.state !== "local"));
    mock.control.dispose();
  });

  test("unverified snapshots: sha256, schema and assets are null unless the manifest names them", async () => {
    const mock = await createMock({library: false, speed: 50});
    const api = client(mock);
    const r = await api.ok("GET", "/api/backup/snapshots?root=/mnt/nas/backup");
    assert.ok(r.snapshots.every((s) => s.state === "unverified"));
    const latest = r.snapshots.find((s) => s.latest);
    assert.match(latest.sha256, /^[0-9a-f]{64}$/);
    assert.equal(typeof latest.assets, "number");
    for (const s of r.snapshots.filter((x) => !x.latest)) {
      assert.equal(s.sha256, null);
      assert.equal(s.schema, null);
      assert.equal(s.assets, null);
      assert.ok("sha256" in s && "schema" in s && "assets" in s, "nullable fields stay present");
    }
    mock.control.dispose();
  });
});

describe("mock: storage hooks used by the D5 browser pass", () => {
  test("retryNext: an operation goes retrying with next_try_at, then runs again", async () => {
    const mock = await createMock({assets: 2000, speed: 20});
    const api = client(mock);
    mock.control.state.storage.retryNext = 1;
    mock.control.failNextOps(1);
    const p = await api.ok("GET", "/api/storage/plan");
    const {job_id: id, batch_id: batch} = await api.ok("POST", "/api/storage/apply", {plan_id: p.plan_id, kinds: ["sidecar_put"]}, 202);
    const j = await api.waitJob(id);
    assert.equal(j.state, "done");
    assert.equal(j.result.retrying, 1);
    assert.equal(j.result.failed, 1);
    const failed = await api.ok("GET", `/api/storage/ops?batch=${batch}&state=failed`);
    assert.equal(failed.items[0].last_error.error, "io_error");
    const retrying = await api.ok("GET", `/api/storage/ops?batch=${batch}&state=retrying`);
    assert.equal(retrying.items.length, 1);
    assert.ok(retrying.items[0].next_try_at);
    const end = Date.now() + 5000;
    for (;;) {
      const op = (await api.ok("GET", `/api/storage/ops?batch=${batch}`)).items.find((o) => o.id === retrying.items[0].id);
      if (op.state === "done") break;
      assert.ok(Date.now() < end, `still ${op.state}`);
      await new Promise((r) => setTimeout(r, 20));
    }
    mock.control.dispose();
  });

  test("probeFail: a failed required step ends the probe; later steps are omitted", async () => {
    const mock = await createMock({assets: 200, speed: 50});
    const api = client(mock);
    mock.control.state.storage.probeFail.set("picked", {step: "rename", error: "rename refused (EXDEV)"});
    const j = await api.waitJob((await api.ok("POST", "/api/storage/roots/probe", {role: "picked"}, 202)).job_id);
    assert.equal(j.result.ok, false);
    assert.equal(j.result.steps.at(-1).name, "rename");
    assert.equal(j.result.steps.at(-1).error, "rename refused (EXDEV)");
    assert.ok(!j.result.steps.some((s) => s.name === "remove"));
    const again = await api.waitJob((await api.ok("POST", "/api/storage/roots/probe", {role: "picked"}, 202)).job_id);
    assert.equal(again.result.ok, true, "the fault applies once");
    mock.control.dispose();
  });

  test("deep verify resumes where a cancelled one stopped; progress is in bytes", async () => {
    const mock = await createMock({assets: 3000, speed: 1});
    const api = client(mock);
    const {job_id: id} = await api.ok("POST", "/api/storage/verify", {depth: "deep"}, 202);
    await new Promise((r) => setTimeout(r, 700));
    await api.ok("POST", `/api/jobs/${id}/cancel`, {});
    const c = await api.waitJob(id);
    assert.equal(c.state, "cancelled");
    assert.equal(c.result.complete, false);
    assert.ok(c.result.checked > 0);
    assert.equal(c.progress.unit, "bytes");
    const {job_id: id2} = await api.ok("POST", "/api/storage/verify", {depth: "deep"}, 202);
    const d = await api.waitJob(id2, 30000);
    assert.equal(d.state, "done");
    assert.equal(d.result.complete, true);
    assert.ok(d.result.bytes_hashed < d.progress.total, "the second run hashed only the rest");
    assert.ok((await api.ok("GET", `/api/jobs/${id2}`)).log.some((l) => /resuming/.test(l.msg)));
    mock.control.dispose();
  });
});

describe("mock: optional previews root and Build Missing Previews", () => {
  test("previews is unset by default, requires create_markers, blocks import, skips plan events, and supports /api/storage/previews/build", async () => {
    const mock = await createMock({assets: 200, speed: 50});
    const api = client(mock);
    try {
      const r0 = await api.ok("GET", "/api/storage/roots");
      assert.deepEqual(r0.roots.map((r) => r.role), ["working", "picked", "backup", "previews"]);
      assert.equal(r0.roots[3].state, "unset");
      assert.equal(r0.roots[3].path, null);

      // Building previews while unset answers 503 root_offline.
      const off = await api.call("POST", "/api/storage/previews/build", {});
      assert.equal(off.status, 503);
      assert.equal(off.data.error, "root_offline");

      // Setting previews without create_markers asks for confirmation.
      const base = {working: "/mnt/mock/photos", picked: "/mnt/mock/photos-picked", backup: "/mnt/mock/okphotos-backup"};
      const needMk = await api.call("PUT", "/api/storage/roots", {...base, previews: "/mnt/mock/okphotos-previews"});
      assert.equal(needMk.status, 409);
      assert.equal(needMk.data.error, "marker_missing");
      assert.deepEqual(needMk.data.roles, ["previews"]);

      // Confirming creates marker and probes only previews.
      const set = await api.ok("PUT", "/api/storage/roots", {...base, previews: "/mnt/mock/okphotos-previews", create_markers: true});
      assert.equal(set.probe_jobs.length, 1);
      assert.equal(set.probe_jobs[0].role, "previews");
      await api.waitJob(set.probe_jobs[0].job_id);

      // Import from previews root is refused.
      const scan = await api.call("POST", "/api/import/scan", {source: "/mnt/mock/okphotos-previews", dest_folder: "X"});
      assert.equal(scan.status, 409);
      assert.equal(scan.data.error, "source_in_state");

      // Taking previews offline does not emit plan events (wait for initial inbox store ops to settle first).
      for (let k = 0; k < 200; k++) {
        const st = await api.ok("GET", "/api/status");
        if (st.library.inbox.count === 0) break;
        await new Promise((r) => setTimeout(r, 15));
      }
      await new Promise((r) => setTimeout(r, 80));
      const planEvents = [];
      const unsub = mock.control.state.bus.subscribe((type) => { if (type === "plan") planEvents.push(type); });
      mock.control.setRootState("previews", "offline");
      await new Promise((r) => setTimeout(r, 80));
      assert.equal(planEvents.length, 0);
      mock.control.setRootState("previews", "online");
      unsub();

      // Build Missing Previews starts a 202 {job_id} job and finishes cleanly.
      const built = await api.ok("POST", "/api/storage/previews/build", {}, 202);
      assert.ok(built.job_id);
      const bj = await api.waitJob(built.job_id);
      assert.equal(bj.state, "done");

      // Clearing previews with null unsets it cleanly.
      const cleared = await api.ok("PUT", "/api/storage/roots", {...base, previews: null});
      assert.equal(cleared.roots[3].state, "unset");
      assert.equal(cleared.roots[3].path, null);
    } finally {
      mock.control.dispose();
    }
  });
});
