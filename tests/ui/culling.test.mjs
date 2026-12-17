import test from "node:test";
import assert from "node:assert/strict";
import * as M from "../../internal/server/static/modules/library/model.js";
import {AssetSource} from "../../internal/server/static/modules/library/data.js";
import {createStripLoader} from "../../internal/server/static/modules/develop/filmstrip.js";
import {previewWarmer} from "../../internal/server/static/modules/library/views.js";

const tick = () => new Promise((resolve) => setImmediate(resolve));

test("handoff follows live focus and order, not first selected, anchor, or old route", () => {
  const source = new AssetSource({});
  source.commit({ids: Array.from({length: 3500}, (_, i) => 3500 - i)});
  const state = M.stateFromQuery("folder=17&flag=pick&sort=name:desc");
  state.id = 3499;
  const selection = new M.Selection();
  const route = () => new URLSearchParams(M.developHash(state, selection, source).split("?")[1]);
  assert.equal(M.developHash(state, selection, source), null);
  selection.single(411);
  selection.click(422, {mod: true});
  selection.active = 411;
  assert.deepEqual([route().get("id"), route().get("ids")], ["411", "422,411"]);
  assert.equal(selection.anchor, 422);
  selection.single(399);
  assert.deepEqual([route().get("folder"), route().get("sort"), route().get("flag")], ["17", "name:desc", "pick"]);
  state.off = true;
  assert.ok(!route().has("flag") && !route().has("ids"));
  assert.match(M.developHash(M.defaultState(), selection, source), /sort=captured_at:asc/);
});

test("summary-only culling avoids reloading ids; relevant filters and rating order still refresh", () => {
  const state = M.stateFromQuery("folder=4&kind=raw");
  for (const reason of ["marks", "thumbs", "storage"]) assert.equal(M.needsListRefresh(state, reason), false);
  for (const q of ["flag=none", "label=red", "pending=1", "rating=ge:3", "sort=rating:desc"]) {
    assert.equal(M.needsListRefresh(M.stateFromQuery(q), "marks"), true, q);
  }
  assert.equal(M.needsListRefresh(state, "import"), true);
});

test("a late summary cannot roll back a settled rating and reject, even across invalidation", async () => {
  const old = Promise.withResolvers();
  let calls = 0;
  const source = new AssetSource({post: () => ++calls === 1 ? old.promise : {items: [{id: 3, rating: 4, flag: "reject"}]}});
  source.put({id: 3, rating: 0});
  source.invalidate([3]);
  source.want([3]);
  source.override(3, {rating: 4, flag: "pick"});
  source.override(3, {flag: "reject"});
  source.settle(3, {flag: "pick"});
  source.invalidate([3]);
  source.settle(3, {flag: "reject", rating: 4});
  old.resolve({items: [{id: 3, rating: 0}]});
  await tick();
  assert.deepEqual(source.get(3), {id: 3, rating: 4, flag: "reject"});
  assert.equal(calls, 2);
});

test("Library abandons outdated previews and caps the settled neighbourhood", (t) => {
  t.mock.timers.enable({apis: ["setTimeout"]});
  const loaded = [], removed = [];
  globalThis.Image = class { set src(url) { loaded.push(this.url = url); } removeAttribute() { removed.push(this.url); } };
  t.after(() => delete globalThis.Image);
  const warm = previewWarmer();
  warm.update(["obsolete"]);
  warm.update(["a", "a", "b", "c"]);
  t.mock.timers.tick(150);
  warm.update(["b", "d"]);
  warm.clear();
  t.mock.timers.tick(150);
  assert.deepEqual(loaded, ["a", "b"]);
  assert.deepEqual(removed, ["a", "b"]);
});

test("previewWarmer decodes into ready LRU, skips cached URLs, preserves active in-flight, and evicts oldest", async (t) => {
  t.mock.timers.enable({apis: ["setTimeout"]});
  const created = new Map();
  const removed = [];
  globalThis.Image = class {
    set src(url) {
      this.url = url;
      created.set(url, this);
    }
    decode() { return Promise.resolve(); }
    removeAttribute() { removed.push(this.url); }
  };
  t.after(() => delete globalThis.Image);

  const warm = previewWarmer({delayMs: 50, max: 2, readyMax: 3});
  warm.update(["p1", "p2"]);
  t.mock.timers.tick(60);
  assert.equal(warm.isLoading("p1"), true);
  assert.equal(warm.isLoading("p2"), true);
  assert.equal(warm.isReady("p1"), false);

  // Finish p1: moves from loading -> ready after decode().
  created.get("p1").onload();
  await tick();
  assert.equal(warm.isLoading("p1"), false);
  assert.equal(warm.isReady("p1"), true);

  // Pause preserving p2: keeps p2 in flight and preserves ready LRU (p1).
  warm.pause({preserve: "p2"});
  assert.equal(warm.isLoading("p2"), true);
  assert.equal(warm.isReady("p1"), true);

  // Finish p2 -> ready LRU now has [p1, p2].
  created.get("p2").onload();
  await tick();
  assert.equal(warm.isReady("p2"), true);

  // Asking for [p3, p1, p4]: p1 is already ready so both uncached slots go to p3 and p4.
  warm.update(["p3", "p1", "p4"]);
  t.mock.timers.tick(60);
  assert.equal(warm.isLoading("p3"), true);
  assert.equal(warm.isLoading("p4"), true);

  // Finish p3 and p4 -> readyMax=3 evicts p2 (p1 was touched more recently than p2).
  created.get("p3").onload();
  created.get("p4").onload();
  await tick();
  assert.equal(warm.isReady("p1"), true);
  assert.equal(warm.isReady("p3"), true);
  assert.equal(warm.isReady("p4"), true);
  assert.equal(warm.isReady("p2"), false);
  assert.ok(removed.includes("p2"), `expected p2 evicted, removed=${JSON.stringify(removed)}`);

  warm.clear();
  assert.equal(warm.isReady("p1"), false);
  assert.equal(warm.isReady("p3"), false);
  assert.equal(warm.isReady("p4"), false);
});

function harness(t) {
  t.mock.timers.enable({apis: ["setTimeout"]});
  const calls = [];
  const strip = {
    items: [], set(items, id, info) { Object.assign(this, {items, id, info}); },
    setCurrent(id) { this.id = id; }, nearEdge(id) { return !this.items.slice(0, -3).some((a) => a.id === id); },
  };
  const api = {
    query: () => "?kind=raw",
    post: async (_, {ids}) => ({items: ids.map((id) => ({id})).reverse()}),
    raw: async (...args) => { calls.push(args); return new Response(null, {status: 204}); },
  };
  return {strip, api, calls, loader: createStripLoader(api, strip), advance: () => t.mock.timers.tick(200)};
}

test("non-first window, cross-boundary lookahead, first-frame gate, full-window prefetch, identical-window dedup and raw 204", async (t) => {
  const {strip, api, calls, loader, advance} = harness(t);
  const ids = Array.from({length: 2200}, (_, i) => 4000 - i);
  let gets = 0;
  api.get = async () => { gets++; return {ids}; };
  const load = (i) => loader.load(ids[i], [], {kind: "raw"});
  await load(1500);
  const edge = strip.info.offset + strip.items.length - 1;
  assert.equal(strip.items.at(-1).id, ids[edge]);
  advance();
  assert.equal(calls.length, 0);
  loader.cancel();
  loader.painted();
  await load(edge);
  loader.painted();
  advance();
  await tick();
  assert.equal(calls.length, 1);
  assert.deepEqual(calls[0].slice(0, 3), ["POST", "/api/develop/prefetch", {asset_ids: ids.slice(edge + 1, edge + 4)}]);
  assert.equal(calls[0][3].quiet, true);
  // Staying on the same selection dedupes the identical lookahead window within TTL.
  loader.refresh();
  advance();
  await tick();
  assert.equal(calls.length, 1);
  // Stepping forward sends the full 3-ID lookahead window so async 204 latest-wins queues never drop unstarted items.
  loader.cancel();
  await load(edge + 1);
  loader.painted();
  advance();
  assert.deepEqual(calls[1][2].asset_ids, ids.slice(edge + 2, edge + 5));
  assert.equal(gets, 1);
  loader.cancel();
});

test("superseded batches cannot install a strip; changes and teardown cancel warm work", async (t) => {
  const {strip, api, calls, loader, advance} = harness(t);
  const stale = Promise.withResolvers();
  const post = api.post;
  api.post = () => stale.promise;
  const before = loader.load(1, [1, 2, 3]);
  api.post = post;
  await loader.load(6, [6, 9, 9, -1, 0, 6, 8, 5, 3]);
  stale.resolve({items: [{id: 1}]});
  await before;
  assert.equal(strip.id, 6);
  api.raw = (...args) => { calls.push(args); return new Promise(() => {}); };
  loader.painted();
  advance();
  assert.deepEqual(calls[0][2].asset_ids, [9, 8, 5]);
  await loader.load(7, [7, 11]);
  assert.equal(calls[0][3].signal.aborted, true);
  loader.cancel();
  advance();
  assert.equal(calls.length, 1);
  await loader.load(8, [8, 99]);
  loader.painted();
  advance();
  loader.cancel();
  assert.equal(calls[1][3].signal.aborted, true);
});
