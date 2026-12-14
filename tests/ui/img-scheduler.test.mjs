// tests/ui/img-scheduler.test.mjs - unit tests for bounded viewport-first image scheduling,
// priority preemption, recycling/cancellation, stale-paint prevention, and optional daemon
// preview-warm viewport hints (POST /api/storage/previews/warm).
// Run: node --test tests/ui/img-scheduler.test.mjs
import {test} from "node:test";
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const {
  createImageScheduler,
  createPreviewWarmup,
  normalizeWarmIds,
  stripPriorityIndices,
  isPreviewRootConfigured,
  WARM_ENDPOINT,
  MAX_WARM_IDS,
} = await import(join(STATIC, "lib", "img-scheduler.js"));

const tick = () => new Promise((r) => setImmediate(r));

function fakeImageHarness() {
  const started = [];
  const detached = [];
  const live = new Map(); // target -> {url, fetchPriority, onLoad, onError}
  const makeTarget = (name) => ({name});
  const attach = (target, url, {fetchPriority, onLoad, onError}) => {
    const rec = {target, url, fetchPriority, onLoad, onError};
    started.push(rec);
    live.set(target, rec);
  };
  const detach = (target) => {
    detached.push(target);
    live.delete(target);
  };
  return {started, detached, live, makeTarget, attach, detach};
}

function fakeTimers() {
  let id = 1;
  const active = new Map();
  return {
    setTimer: (fn, ms) => {
      const k = id++;
      active.set(k, {fn, ms});
      return k;
    },
    clearTimer: (k) => { active.delete(k); },
    count: () => active.size,
    flush() {
      const items = [...active.entries()];
      active.clear();
      for (const [, t] of items) t.fn();
    },
  };
}

// ---- createImageScheduler ---------------------------------------------------------------------

test("image scheduler bounds concurrency and loads visible tiles strictly ahead of near/offscreen", () => {
  const h = fakeImageHarness();
  const sched = createImageScheduler({maxConcurrent: 4, attach: h.attach, detach: h.detach});
  const targets = Array.from({length: 10}, (_, i) => h.makeTarget(`t${i}`));
  const loaded = [];

  // Schedule overscan (priority 1) before visible (priority 0) inside a batch: visible must win.
  sched.batch(() => {
    for (let i = 0; i < 4; i++) {
      sched.schedule(targets[i], {url: `/img/thumb/near-${i}/0`, priority: 1, order: i, onLoad: (_, u) => loaded.push(u)});
    }
    for (let i = 4; i < 10; i++) {
      sched.schedule(targets[i], {url: `/img/thumb/vis-${i}/0`, priority: 0, order: i - 4, onLoad: (_, u) => loaded.push(u)});
    }
  });

  assert.equal(sched.inFlightCount, 4, "bounded to 4 concurrent requests");
  assert.equal(sched.queuedCount, 6);
  assert.deepEqual(
    h.started.map((s) => s.url),
    ["/img/thumb/vis-4/0", "/img/thumb/vis-5/0", "/img/thumb/vis-6/0", "/img/thumb/vis-7/0"],
    "first 4 started are visible tiles in priority order",
  );
  assert.ok(h.started.every((s) => s.fetchPriority === "auto"));

  // Complete first two visible tiles -> remaining two visible tiles start before any near tile.
  h.started[0].onLoad();
  h.started[1].onLoad();
  assert.equal(sched.inFlightCount, 4);
  assert.deepEqual(
    h.started.slice(4).map((s) => s.url),
    ["/img/thumb/vis-8/0", "/img/thumb/vis-9/0"],
  );

  // Complete remaining visible tiles -> near tiles start with low fetchPriority.
  for (let k = 2; k < 6; k++) h.started[k].onLoad();
  assert.equal(sched.inFlightCount, 4);
  assert.deepEqual(
    h.started.slice(6).map((s) => s.url),
    ["/img/thumb/near-0/0", "/img/thumb/near-1/0", "/img/thumb/near-2/0", "/img/thumb/near-3/0"],
  );
  assert.ok(h.started.slice(6).every((s) => s.fetchPriority === "low"));
  for (let k = 6; k < 10; k++) h.started[k].onLoad();

  assert.equal(sched.inFlightCount, 0);
  assert.equal(sched.queuedCount, 0);
  assert.equal(sched.stats().maxInFlight, 4);
  assert.equal(loaded.length, 10);
});

test("visible tiles preempt in-flight overscan tiles and return preempted tiles to the queue", () => {
  const h = fakeImageHarness();
  const sched = createImageScheduler({maxConcurrent: 2, attach: h.attach, detach: h.detach});
  const nearA = h.makeTarget("nearA");
  const nearB = h.makeTarget("nearB");
  const visA = h.makeTarget("visA");
  const loaded = [];

  sched.schedule(nearA, {url: "/img/thumb/na/0", priority: 1, order: 0, onLoad: (_, u) => loaded.push(u)});
  sched.schedule(nearB, {url: "/img/thumb/nb/0", priority: 1, order: 1, onLoad: (_, u) => loaded.push(u)});
  assert.equal(sched.inFlightCount, 2);
  const preemptedAttempt = h.started[1]; // nearB (higher order -> victim)

  // Visible tile arrives while both slots hold overscan tiles -> nearB is preempted immediately.
  sched.schedule(visA, {url: "/img/thumb/va/0", priority: 0, order: 0, onLoad: (_, u) => loaded.push(u)});
  assert.equal(sched.inFlightCount, 2);
  assert.equal(sched.queuedCount, 1, "preempted nearB returned to queue");
  assert.equal(sched.stats().preempted, 1);
  assert.equal(sched.stats().cancelled, 1);
  assert.ok(h.detached.includes(nearB));
  assert.equal(h.started[2].url, "/img/thumb/va/0");

  // Late completion from preempted attempt must be ignored (no stale paint).
  preemptedAttempt.onLoad();
  assert.deepEqual(loaded, []);
  assert.equal(sched.stats().staleIgnored, 1);

  // Completing visA frees slot and restarts nearB cleanly.
  h.started[2].onLoad();
  assert.deepEqual(loaded, ["/img/thumb/va/0"]);
  assert.equal(h.started[3].url, "/img/thumb/nb/0");
  h.started[0].onLoad();
  h.started[3].onLoad();
  assert.deepEqual(loaded, ["/img/thumb/va/0", "/img/thumb/na/0", "/img/thumb/nb/0"]);
});

test("cancelling recycled or obsolete tiles immediately frees slots and blocks stale paints", () => {
  const h = fakeImageHarness();
  const sched = createImageScheduler({maxConcurrent: 2, attach: h.attach, detach: h.detach});
  const cell = h.makeTarget("cell");
  const other = h.makeTarget("other");
  const waiting = h.makeTarget("waiting");
  const events = [];

  sched.schedule(cell, {url: "/img/thumb/old/0", priority: 0, order: 0, onLoad: (_, u) => events.push(`load:${u}`), onError: (_, u) => events.push(`err:${u}`)});
  sched.schedule(other, {url: "/img/thumb/other/0", priority: 0, order: 1, onLoad: (_, u) => events.push(`load:${u}`)});
  sched.schedule(waiting, {url: "/img/thumb/wait/0", priority: 0, order: 2, onLoad: (_, u) => events.push(`load:${u}`)});
  const oldAttempt = h.started[0];

  // Cell recycled out of viewport -> cancels immediately and promotes `waiting`.
  assert.equal(sched.cancel(cell), true);
  assert.equal(sched.stats().cancelled, 1);
  assert.ok(h.detached.includes(cell));
  assert.equal(h.started[2].url, "/img/thumb/wait/0");

  // Recycle `cell` for a brand new photo while oldAttempt fires late -> oldAttempt must NOT paint.
  sched.schedule(cell, {url: "/img/thumb/new/0", priority: 0, order: 0, onLoad: (_, u) => events.push(`load:${u}`)});
  oldAttempt.onLoad();
  oldAttempt.onError();
  assert.deepEqual(events, []);
  assert.equal(sched.stats().staleIgnored, 2);

  h.started[1].onLoad();
  h.started[2].onLoad();
  h.started[3].onLoad();
  assert.deepEqual(events, ["load:/img/thumb/other/0", "load:/img/thumb/wait/0", "load:/img/thumb/new/0"]);

  // Re-scheduling an already-loaded URL does not re-fetch it.
  const loadsBefore = sched.stats().loads;
  sched.schedule(cell, {url: "/img/thumb/new/0", priority: 0, order: 0});
  assert.equal(sched.stats().loads, loadsBefore);
});

test("rapid-scroll pause prevents new starts while still cancelling recycled in-flight tiles", () => {
  const h = fakeImageHarness();
  const sched = createImageScheduler({maxConcurrent: 2, attach: h.attach, detach: h.detach});
  const a = h.makeTarget("a");
  const b = h.makeTarget("b");
  const c = h.makeTarget("c");

  sched.schedule(a, {url: "/img/thumb/a/0", priority: 0, order: 0});
  assert.equal(h.started.length, 1);

  // Rapid scroll starts: pause scheduler, cancel recycled `a`, enqueue `b` and `c`.
  sched.setPaused(true);
  sched.cancel(a);
  sched.schedule(b, {url: "/img/thumb/b/0", priority: 1, order: 0});
  sched.schedule(c, {url: "/img/thumb/c/0", priority: 0, order: 0});
  assert.equal(h.started.length, 1, "no new images start while paused during rapid scroll");
  assert.equal(sched.inFlightCount, 0);
  assert.equal(sched.queuedCount, 2);

  // Scroll settles: unpause drains visible `c` ahead of near `b`.
  sched.setPaused(false);
  assert.deepEqual(h.started.slice(1).map((x) => x.url), ["/img/thumb/c/0", "/img/thumb/b/0"]);

  // cancelPending aborts in-flight without detaching already-loaded tiles.
  h.started[1].onLoad(); // `c` loaded; `b` still loading
  h.detached.length = 0;
  sched.cancelPending();
  assert.deepEqual(h.detached, [b]);
  assert.equal(sched.stateOf(c), "loaded");
  assert.equal(sched.inFlightCount, 0);
});

// ---- Warmup helpers & createPreviewWarmup ------------------------------------------------------

test("normalizeWarmIds and stripPriorityIndices preserve priority order and 64-id cap", () => {
  const raw = [10, 20, 10, -5, 0, NaN, "30", 1.5, 40, ...Array.from({length: 100}, (_, i) => i + 100)];
  const ids = normalizeWarmIds(raw);
  assert.equal(ids.length, MAX_WARM_IDS);
  assert.deepEqual(ids.slice(0, 4), [10, 20, 30, 40]);
  assert.equal(new Set(ids).size, MAX_WARM_IDS);

  assert.deepEqual(stripPriorityIndices(2, 6, 4), [4, 5, 3, 6, 2]);
  assert.deepEqual(stripPriorityIndices(2, 5, -1), [2, 3, 4, 5]);
  assert.deepEqual(stripPriorityIndices(5, 2, 3), []);
});

test("isPreviewRootConfigured distinguishes configured online previews root from unset/offline/absent", () => {
  assert.equal(isPreviewRootConfigured(null), false);
  assert.equal(isPreviewRootConfigured({library: null}), false);
  assert.equal(isPreviewRootConfigured({library: {roots: [
    {role: "working", path: "/w", state: "online"},
    {role: "picked", path: "/p", state: "online"},
    {role: "backup", path: "/b", state: "online"},
  ]}}), false, "no previews root in status.library.roots");
  assert.equal(isPreviewRootConfigured({library: {roots: [
    {role: "previews", path: null, state: "unset"},
  ]}}), false, "unset previews root");
  assert.equal(isPreviewRootConfigured({library: {roots: [
    {role: "previews", path: "okdisk://nas/previews", state: "offline"},
  ]}}), false, "offline previews root");
  assert.equal(isPreviewRootConfigured({library: {roots: [
    {role: "previews", path: "okdisk://nas/previews", state: "foreign"},
  ]}}), false, "foreign previews root");
  assert.equal(isPreviewRootConfigured({library: {roots: [
    {role: "working", path: "/w", state: "online"},
    {role: "previews", path: "okdisk://nas/previews", state: "online"},
  ]}}), true, "configured online previews root");
});

test("createPreviewWarmup: immediate order, debounce, dedupe, abort outdated, unconfigured skip, unsupported backoff", async () => {
  const timers = fakeTimers();
  let t = 1000;
  let configured = false;
  const calls = [];
  const api = {
    raw: (method, path, body, opts) => {
      const p = Promise.withResolvers();
      calls.push({method, path, body, opts, resolve: p.resolve, reject: p.reject});
      return p.promise;
    },
  };
  const warmer = createPreviewWarmup({
    api,
    enabled: () => configured,
    debounceMs: 75,
    ttlMs: 10000,
    now: () => t,
    setTimer: timers.setTimer,
    clearTimer: timers.clearTimer,
  });

  // 1. Unconfigured: never sends, remembers latest viewport for when config comes online.
  warmer.hint([11, 12, 13], {immediate: true});
  assert.equal(calls.length, 0);
  assert.equal(warmer.stats().skippedDisabled, 1);

  // 2. Preview root becomes online -> immediately warms remembered stable viewport synchronously.
  configured = true;
  warmer.onEnabledChange();
  assert.equal(calls.length, 1);
  assert.equal(calls[0].method, "POST");
  assert.equal(calls[0].path, WARM_ENDPOINT);
  assert.deepEqual(calls[0].body, {ids: [11, 12, 13]});
  assert.equal(calls[0].opts.quiet, true);
  assert.equal(calls[0].opts.signal.aborted, false);

  // 3. Same viewport while in-flight -> deduped, not aborted or resent.
  warmer.hint([11, 12, 13], {immediate: true});
  assert.equal(calls.length, 1);
  assert.equal(calls[0].opts.signal.aborted, false);

  // 4. Complete warm request -> ids cached for ttlMs -> same viewport deduped.
  calls[0].resolve({json: async () => ({ok: true})});
  await tick();
  await tick();
  assert.equal(warmer.stats().completed, 1);
  warmer.hint([11, 12, 13], {immediate: true});
  assert.equal(calls.length, 1);

  // 5. Overlapping viewport sends only un-warmed visible ids, debounced on scroll.
  warmer.hint([12, 13, 14, 15]);
  assert.equal(calls.length, 1, "debounced before timer fires");
  assert.equal(timers.count(), 1);
  // Rapidly scrolling again coalesces into the newest viewport before timer fires.
  warmer.hint([13, 14, 15, 16]);
  timers.flush();
  assert.equal(calls.length, 2);
  assert.deepEqual(calls[1].body, {ids: [14, 15, 16]});

  // 6. Viewport moves while call #2 is still in-flight -> call #2 is aborted immediately.
  warmer.hint([20, 21], {immediate: true});
  assert.equal(calls[1].opts.signal.aborted, true, "outdated warm hint aborted");
  assert.equal(calls.length, 3);
  assert.deepEqual(calls[2].body, {ids: [20, 21]});

  // 7. Invalidate allows re-warming an edited asset; ttl expiry also allows re-warming.
  calls[2].resolve({json: async () => ({ok: true})});
  await tick();
  await tick();
  warmer.invalidate([20]);
  warmer.hint([20, 21], {immediate: true});
  assert.equal(calls.length, 4);
  assert.deepEqual(calls[3].body, {ids: [20]});

  // 8. Unsupported endpoint (404 / 501) silently backs off for the rest of the session.
  calls[3].reject(Object.assign(new Error("not found"), {status: 404, code: "not_found"}));
  await tick();
  await tick();
  assert.equal(warmer.unsupported, true);
  warmer.hint([99, 100], {immediate: true});
  assert.equal(calls.length, 4, "no more warm requests after 404 unsupported");
  assert.equal(warmer.stats().skippedUnsupported, 1);

  warmer.dispose();
});

test("createPreviewWarmup: transient errors stay harmless and retry later; dispose aborts in-flight", async () => {
  const calls = [];
  const api = {
    raw: (method, path, body, opts) => {
      const p = Promise.withResolvers();
      calls.push({body, opts, resolve: p.resolve, reject: p.reject});
      return p.promise;
    },
  };
  const warmer = createPreviewWarmup({api, enabled: () => true, debounceMs: 0});
  warmer.hint([1, 2], {immediate: true});
  assert.equal(calls.length, 1);
  calls[0].reject(Object.assign(new Error("offline"), {status: 503, code: "root_offline"}));
  await tick();
  await tick();
  assert.equal(warmer.unsupported, false, "503 is transient, not unsupported");

  warmer.hint([1, 2], {immediate: true});
  assert.equal(calls.length, 2, "retried after transient failure");
  warmer.dispose();
  assert.equal(calls[1].opts.signal.aborted, true, "dispose aborts active hint");
});
