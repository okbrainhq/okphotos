// tests/ui/e2.test.mjs - WP-E2: the fixes of the interaction pass that have pure logic, under
// Node: the Import session is kept per backend and library; the mock agrees with docs/API.md
// where it did not (status inbox counts trashed assets, `cache` events at most one per 2 s, the
// backup schedule in local time, the daemon's retention buckets, a repair plan's groups apply
// once, `import` events with phase `store`). Run: node --test tests/ui/
import {test} from "node:test";
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const {createMock} = await import(join(STATIC, "mock", "index.js"));
const {prune} = await import(join(STATIC, "mock", "backup.js"));

const H = {"X-OKPhotos": "1", "Content-Type": "application/json"};
async function call(mock, method, path, body) {
  const res = await mock.fetch(path, {method, headers: H, body: body === undefined ? undefined : JSON.stringify(body)});
  return {status: res.status, body: await res.json()};
}
async function until(fn, ms = 10000) {
  const end = Date.now() + ms;
  for (;;) {
    const v = await fn();
    if (v) return v;
    if (Date.now() > end) throw new Error("timed out");
    await new Promise((r) => setTimeout(r, 10));
  }
}
const job = async (mock, id) => until(async () => { const j = (await call(mock, "GET", `/api/jobs/${id}`)).body.job; return ["done", "failed", "cancelled"].includes(j.state) && j; });

test("Import session: dropped when it belongs to another backend or library", async () => {
  const store = new Map();
  globalThis.localStorage = {getItem: (k) => store.get(k) ?? null, setItem: (k, v) => store.set(k, String(v)), removeItem: (k) => store.delete(k)};
  try {
    const D = await import(join(STATIC, "modules", "import", "data.js"));
    const mockOwner = D.sessionOwner("mock", {library: {library_id: "abc"}});
    const realOwner = D.sessionOwner("real", {library: {library_id: "abc"}});
    assert.equal(mockOwner, "mock:abc");
    assert.equal(D.sessionOwner("real", {library: null}), "real:-");
    D.saveSession({source: "/media/mock/BIG", scanId: "sc_0003"}, mockOwner);
    assert.equal(D.loadSession(mockOwner).scanId, "sc_0003");
    assert.equal(D.loadSession(realOwner), null, "the daemon page does not get the mock's session");
    assert.equal(D.loadSession(mockOwner), null, "and the foreign session is gone");
    D.saveSession({source: "/x"}, realOwner);
    store.set("okphotos.import.session", JSON.stringify({source: "/old"})); // a session from before owners
    assert.equal(D.loadSession(realOwner), null);
  } finally {
    delete globalThis.localStorage;
  }
});

test("mock status: inbox counts assets not yet stored, trashed ones included", async () => {
  const mock = await createMock({assets: 400});
  const st = (await call(mock, "GET", "/api/status")).body.library;
  const lib = mock.control.state.lib;
  let count = 0;
  for (const i of lib.live()) if (lib.tier[i] === 2) count++;
  assert.equal(st.inbox.count, count);
  // Trash one inbox asset: still counted in the inbox, no longer in assets.
  const i = [...lib.live()].find((k) => lib.tier[k] === 2 && !lib.trashed[k]);
  if (i !== undefined) {
    const r = await call(mock, "POST", "/api/assets/trash", {ids: [i + 1], trashed: true});
    assert.equal(r.status, 200, JSON.stringify(r.body));
    const after = (await call(mock, "GET", "/api/status")).body.library;
    assert.equal(after.inbox.count, st.inbox.count);
    assert.equal(after.assets, st.assets - 1);
  }
  mock.close?.();
});

test("mock events: cache at most one per 2 seconds", async () => {
  const mock = await createMock({assets: 50});
  const times = [];
  const es = new mock.EventSource("/api/events");
  es.addEventListener("cache", () => times.push(Date.now()));
  await until(() => times.length >= 0);
  const t0 = Date.now();
  while (Date.now() - t0 < 4500) { mock.control.state.cacheChanged(); await new Promise((r) => setTimeout(r, 100)); }
  await new Promise((r) => setTimeout(r, 300));
  es.close();
  assert.ok(times.length >= 2 && times.length <= 3, `${times.length} cache events in 4.5 s`);
  for (let k = 1; k < times.length; k++) assert.ok(times[k] - times[k - 1] >= 1950, `events ${times[k] - times[k - 1]} ms apart`);
  mock.close?.();
});

test("mock backup: next_at is the schedule's local time; retention keeps the daemon's buckets", async () => {
  const mock = await createMock({assets: 50});
  const b = (await call(mock, "GET", "/api/backup")).body;
  const next = new Date(b.next_at);
  assert.equal(`${String(next.getHours()).padStart(2, "0")}:${String(next.getMinutes()).padStart(2, "0")}`, b.schedule.at, `next_at ${b.next_at} is ${b.schedule.at} local time`);
  // Prune: 7 daily, 2 weekly, 2 monthly over 60 days of one snapshot a day.
  const day = 86400000;
  const base = Date.UTC(2026, 11, 10, 3);
  const snaps = Array.from({length: 60}, (_, k) => ({name: `s${k}`, at: new Date(base - k * day).toISOString()}));
  const drop = new Set(prune(snaps, {daily: 7, weekly: 2, monthly: 2}, "s0"));
  const keep = snaps.filter((x) => !drop.has(x.name)).map((x) => x.name);
  // Days 0–6; the newest of the two most recent ISO weeks (in the 7 days already); the newest of
  // November (day 10 → 2026-11-30).
  assert.deepEqual(keep, ["s0", "s1", "s2", "s3", "s4", "s5", "s6", "s10"]);
  assert.deepEqual(prune(snaps.slice(0, 3), {daily: 1, weekly: 0, monthly: 0}, "s2").sort(), ["s1"]);
  mock.close?.();
});

test("mock repair plan: each group applies once, then 409 plan_empty; the plan stays readable", async () => {
  const mock = await createMock({assets: 2000, speed: 50});
  const v = await call(mock, "POST", "/api/storage/verify", {depth: "quick"});
  assert.equal(v.status, 202, JSON.stringify(v.body));
  const r = (await job(mock, v.body.job_id)).result;
  assert.ok(r.plan_id, `the mock verify has findings: ${JSON.stringify(r.findings)}`);
  const plan = (await call(mock, "GET", `/api/storage/plan?plan_id=${r.plan_id}`)).body;
  const kinds = plan.groups.filter((g) => g.count && !g.held).map((g) => g.kind);
  assert.ok(kinds.length, JSON.stringify(plan.groups));
  const a = await call(mock, "POST", "/api/storage/apply", {plan_id: r.plan_id});
  assert.equal(a.status, 202, JSON.stringify(a.body));
  await job(mock, a.body.job_id);
  const again = await call(mock, "POST", "/api/storage/apply", {plan_id: r.plan_id, kinds});
  assert.equal(again.status, 409);
  assert.equal(again.body.error, "plan_empty");
  const after = (await call(mock, "GET", `/api/storage/plan?plan_id=${r.plan_id}`)).body;
  for (const k of kinds) assert.equal(after.groups.find((g) => g.kind === k).count, 0, `${k} reported with count 0`);
  const items = await call(mock, "GET", `/api/storage/plan/items?plan_id=${r.plan_id}&kind=${kinds[0]}`);
  assert.equal(items.status, 200);
  assert.equal(items.body.items.length, 0);
  mock.close?.();
});

test("mock import: phase store after the copy, then done", async () => {
  const mock = await createMock({assets: 200, speed: 20});
  const phases = [];
  const es = new mock.EventSource("/api/events");
  es.addEventListener("import", (e) => { const d = JSON.parse(e.data); if (phases.at(-1) !== d.phase) phases.push(d.phase); });
  const s = await call(mock, "POST", "/api/import/scan", {source: "/media/mock/CARD/DCIM/101MOCK", dest_folder: "E2"});
  assert.equal(s.status, 202, JSON.stringify(s.body));
  await job(mock, s.body.job_id);
  const i = await call(mock, "POST", "/api/import", {scan_id: s.body.scan_id, exclude: []});
  assert.equal(i.status, 202, JSON.stringify(i.body));
  const j = await job(mock, i.body.job_id);
  assert.equal(j.state, "done");
  assert.equal(j.refs.import_id, i.body.import_id);
  await new Promise((r) => setTimeout(r, 50));
  es.close();
  assert.deepEqual(phases, ["copy", "store", "done"]);
  mock.close?.();
});
