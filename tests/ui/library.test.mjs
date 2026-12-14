// tests/ui/library.test.mjs - the pure logic of the Library module (WP-D2) under Node: route and
// filter state round trips, the API query, saved-filter parsing and comparison, the marks
// prediction against the mock's rules (API.md 4.5), selection, undo bodies, grid geometry, facet
// helpers and the asset cache's optimistic overrides. Run: node --test tests/ui/
import {test} from "node:test";
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const M = await import(join(STATIC, "modules", "library", "model.js"));
const {AssetSource} = await import(join(STATIC, "modules", "library", "data.js"));
const {createMock} = await import(join(STATIC, "mock", "index.js"));
const {parseHash} = await import(join(STATIC, "shell.js"));

const route = (hash) => parseHash(hash);

test("splitList and joinList honour the camera/lens escapes", () => {
  assert.deepEqual(M.splitList("a,b\\,c,d\\\\e", true), ["a", "b,c", "d\\e"]);
  assert.deepEqual(M.splitList("pick,none"), ["pick", "none"]);
  assert.equal(M.joinList(["a", "b,c", "d\\e"], true), "a,b\\,c,d\\\\e");
  assert.deepEqual(M.splitList(M.joinList(["x,y", ""], true), true), ["x,y", ""]);
});

test("ranges and ratings parse as the grammar says", () => {
  assert.deepEqual(M.parseRating("ge:3"), {op: "ge", n: 3});
  assert.equal(M.parseRating("gt:3"), null);
  assert.equal(M.parseRating("ge:6"), null);
  assert.deepEqual(M.parseRange("100..400"), {lo: 100, hi: 400});
  assert.deepEqual(M.parseRange("1600.."), {lo: 1600, hi: null});
  assert.deepEqual(M.parseRange("800"), {lo: 800, hi: 800});
  assert.equal(M.parseRange(".."), null);
  assert.equal(M.parseRange("abc"), null);
  assert.equal(M.rangeString({lo: 200, hi: 200}), "200");
  assert.equal(M.rangeString({lo: null, hi: 800}), "..800");
});

test("a route round-trips: view, source, every filter field, sort, off, lock, id", () => {
  const s = M.defaultState();
  s.view = "compare";
  s.folder = 17;
  s.recursive = false;
  s.filter = {...M.emptyFilter(), q: "kyoto night", rating: {op: "le", n: 2}, flag: ["pick", "reject"], label: ["red", "none"],
    kind: ["raw"], edited: "0", tier: ["working"], pending: "1", camera: ["LEICA Q2", "A,B"], lens: [""], keyword: [3, 8],
    from: "2026-01-01", to: "2026-12-31", iso: "100..800"};
  s.sort = "name:desc";
  s.off = true;
  s.lock = true;
  s.id = 4211;
  const hash = M.routeHash(s);
  assert.match(hash, /^#library\/compare\?folder=17&recursive=0&/);
  assert.match(hash, /filters=off&lock=1&id=4211$/);
  const back = M.stateFromRoute(route(hash));
  assert.deepEqual(back, s);
  assert.equal(M.routeHash(back), hash);
});

test("invalid route values are dropped, never thrown", () => {
  const s = M.stateFromRoute(route("#library/nope?rating=gt:9&flag=pick,maybe&from=2026-02-30&to=2026-13-01&iso=..&sort=size:asc&folder=x&id=y"));
  assert.equal(s.view, "grid");
  assert.equal(s.filter.rating, null);
  assert.deepEqual(s.filter.flag, ["pick"]);
  assert.equal(s.filter.from, null);
  assert.equal(s.filter.to, null);
  assert.equal(s.filter.iso, null);
  assert.equal(s.sort, M.DEFAULT_SORT);
  assert.equal(s.folder, null);
  assert.equal(s.id, null);
});

test("the API query: scope always, filter unless switched off, stacks expand for a kind without raw", () => {
  const s = M.stateFromRoute(route("#library/grid?folder=4&flag=pick&kind=jpeg&q=a+b&sort=rating:desc"));
  assert.equal(M.apiQuery(s), "?folder=4&recursive=1&stacks=expand&flag=pick&kind=jpeg&q=a+b&sort=rating:desc");
  s.off = true;
  assert.equal(M.apiQuery(s), "?folder=4&recursive=1&sort=rating:desc");
  const all = M.defaultState();
  assert.equal(M.apiQuery(all), "");
  const col = M.stateFromRoute(route("#library?collection=2&rating=ge:1"));
  assert.equal(M.apiQuery(col), "?rating=ge:1&collection=2");
  col.off = true;
  assert.equal(M.apiQuery(col), "?collection=2", "the collection is the source: it stays while filters are off");
});

test("every query the module builds is accepted by the mock and selects what it says", async () => {
  const mock = await createMock({assets: 3000, seed: 3});
  try {
    const s = M.defaultState();
    s.filter = {...M.emptyFilter(), rating: {op: "ge", n: 1}, flag: ["pick", "none"], camera: ["LEICA Q2", "ILCE-7M4"], kind: ["raw", "jpeg"],
      from: "2019-01-01", to: "2026-12-31", iso: "100..3200", edited: "0", pending: "0", tier: ["working", "picked"], q: "_0"};
    s.sort = "name:asc";
    const r = await (await mock.fetch(`/api/assets/ids${M.apiQuery(s)}`)).json();
    assert.ok(Array.isArray(r.ids), JSON.stringify(r));
    assert.ok(r.matched > 0 && r.matched < r.total, `matched ${r.matched} of ${r.total}`);
    const f = await (await mock.fetch(`/api/assets/facets${M.apiQuery({...s}, {sort: false})}`)).json();
    assert.equal(f.matched, r.matched);
    // The saved-filter form is a valid filter string for POST /api/filters.
    const saved = await (await mock.fetch("/api/filters", {method: "POST", headers: {"X-OKPhotos": "1", "Content-Type": "application/json"}, body: JSON.stringify({name: "t", query: M.savedQuery(s)})})).json();
    assert.ok(saved.filter, JSON.stringify(saved));
    assert.equal(M.normalQuery(saved.filter.query), M.normalQuery(s), "the server's canonical form selects the same");
  } finally { mock.control.dispose(); }
});

test("saved filters: parse a query string; normalQuery compares independent of order", () => {
  const s = M.stateFromQuery("flag=none&rating=ge:1&sort=captured_at:asc");
  assert.deepEqual(s.filter.flag, ["none"]);
  assert.deepEqual(s.filter.rating, {op: "ge", n: 1});
  assert.equal(s.folder, null);
  assert.equal(M.normalQuery("rating=ge:1&flag=none"), M.normalQuery("flag=none&rating=ge:1&sort=captured_at:asc"));
  assert.equal(M.normalQuery("flag=pick&flag=none"), M.normalQuery("flag=none,pick"));
  assert.notEqual(M.normalQuery("flag=pick"), M.normalQuery("flag=none"));
  const withFolder = M.stateFromQuery("folder=9&recursive=1&camera=LEICA+Q2");
  assert.equal(withFolder.folder, 9);
  assert.deepEqual(withFolder.filter.camera, ["LEICA Q2"]);
});

test("changing the source clears the filter unless locked; the sort stays", () => {
  let s = M.stateFromRoute(route("#library?flag=pick&sort=name:asc"));
  let t = M.changeSource(s, {folder: 3});
  assert.equal(t.folder, 3);
  assert.equal(M.filterActive(t.filter), false);
  assert.equal(t.sort, "name:asc");
  s.lock = true;
  t = M.changeSource(s, {folder: 3});
  assert.deepEqual(t.filter.flag, ["pick"]);
  assert.equal(M.filterCount(t.filter), 1);
});

test("marks prediction matches the mock's server rules on every row of API.md 4.5", async () => {
  const mock = await createMock({assets: 2000, seed: 5});
  const lib = mock.control.state.lib;
  const post = async (body) => (await mock.fetch("/api/assets/marks", {method: "POST", headers: {"X-OKPhotos": "1", "Content-Type": "application/json"}, body: JSON.stringify(body)})).json();
  const summary = async (id) => (await (await mock.fetch(`/api/assets/${id}`)).json()).asset;
  try {
    // An unstacked working-tier photo with no pending operation of its own.
    let id = 0;
    for (let i = 0; i < lib.n; i++) if (!lib.stack[i] && lib.tier[i] === 0 && !lib.damaged[i] && !lib.trashed[i] && lib.kind[i] === 0 && lib.flag[i] === 0) { id = i + 1; break; }
    assert.ok(id);
    await post({ids: [id], rating: 0, flag: "none"});
    const writes = [{rating: 3}, {rating: 0}, {flag: "none"}, {flag: "pick"}, {flag: "reject"}, {rating: 4}, {flag: "none"}, {rating_delta: -1},
      {rating_delta: 1}, {rating: 2}, {label: "red"}, {rating: 2}, {rating_delta: 1}, {flag: "reject"}, {rating_delta: -1}, {rating: 0, flag: "pick"}];
    for (const w of writes) {
      const before = await summary(id);
      const predicted = M.predictMarks(before, w);
      const r = await post({ids: [id], ...w});
      const got = r.assets[0];
      for (const k of ["rating", "flag", "label", "want_tier"]) assert.equal(predicted[k], got[k], `${JSON.stringify(w)} on ${before.rating}/${before.flag}: ${k}`);
      const tierKind = (p) => (p && (p.kind === "promote" || p.kind === "demote") ? p.kind : null);
      assert.equal(tierKind(predicted.pending), tierKind(got.pending), `${JSON.stringify(w)}: pending`);
    }
  } finally { mock.control.dispose(); }
});

test("predictMarks: undo writes (rating and flag together) do not pick; damaged stays working", () => {
  const a = {rating: 3, flag: "pick", label: "none", tier: "working", damaged: null, pending: {kind: "promote", state: "planned", op_id: null}};
  const u = M.predictMarks(a, {rating: 0, flag: "none"});
  assert.deepEqual([u.rating, u.flag, u.want_tier, u.pending], [0, "none", "working", null]);
  const d = M.predictMarks({...a, flag: "none", damaged: "truncated", pending: null}, {rating: 5});
  assert.deepEqual([d.flag, d.want_tier, d.pending], ["pick", "working", null]);
  const picked = M.predictMarks({rating: 2, flag: "pick", label: "none", tier: "picked", damaged: null, pending: null}, {flag: "none"});
  assert.deepEqual(picked.pending, {kind: "demote", state: "held", op_id: null});
  const live = {kind: "promote", state: "running", op_id: 9};
  assert.equal(M.predictMarks({...a, pending: live}, {flag: "none"}).pending, live, "a live operation is left as it is");
});

test("tier and sync badges: starring a working photo shows promote pending", () => {
  const a = {rating: 0, flag: "none", label: "none", tier: "working", damaged: null, pending: null};
  assert.equal(M.tierBadge(a).state, "working");
  const after = {...a, ...M.predictMarks(a, {rating: 3})};
  assert.equal(after.flag, "pick");
  assert.equal(M.tierBadge(after).state, "promote");
  assert.match(M.tierBadge(after).tip, /Promote pending/);
  assert.equal(M.tierBadge({...a, tier: "inbox", pending: {kind: "store", state: "planned"}}).state, "inbox");
  assert.equal(M.syncBadge(after), null, "the tier badge carries promote");
  assert.equal(M.syncBadge({...a, pending: {kind: "move", state: "planned"}}).text, "MV");
  assert.equal(M.syncBadge({...a, pending: {kind: "promote", state: "failed", op_id: 3}}).tone, "error");
});

test("labelToggle clears when every target already has the label", () => {
  assert.equal(M.labelToggle([{label: "red"}, {label: "red"}], "red"), "none");
  assert.equal(M.labelToggle([{label: "red"}, {label: "none"}], "red"), "red");
  assert.equal(M.labelToggle([], "blue"), "blue");
});

test("undoItems restores rating and flag together and the label only where it changed", () => {
  const r = {assets: [
    {id: 1, rating: 3, flag: "pick", label: "none", prev: {rating: 0, flag: "none", label: "none"}},
    {id: 2, rating: 3, flag: "pick", label: "red", prev: {rating: 3, flag: "pick", label: "none"}},
    {id: 3, rating: 3, flag: "pick", label: "none", prev: {rating: 3, flag: "pick", label: "none"}},
  ]};
  assert.deepEqual(M.undoItems(r), [{id: 1, rating: 0, flag: "none"}, {id: 2, rating: 3, flag: "pick", label: "none"}]);
  const h = new M.MarkHistory(2);
  h.push({items: [1]}); h.push({items: [2]}); h.push({items: [3]}); h.push({items: []});
  assert.equal(h.size, 2);
  assert.deepEqual(h.pop().items, [3]);
});

test("selection: click, Mod-click, Shift-click, Shift+Mod, select all, retain", () => {
  const order = [10, 11, 12, 13, 14, 15];
  const s = new M.Selection();
  s.click(11, {}, order);
  assert.deepEqual([...s.ids], [11]);
  s.click(14, {shift: true}, order);
  assert.deepEqual([...s.ids], [11, 12, 13, 14]);
  assert.equal(s.active, 14);
  s.click(10, {mod: true}, order);
  assert.deepEqual([...s.ids].sort(), [10, 11, 12, 13, 14]);
  s.click(12, {mod: true}, order);
  assert.equal(s.has(12), false);
  s.click(15, {shift: true, mod: true}, order); // anchor 12 → 15 added to what is there
  assert.deepEqual([...s.ids].sort(), [10, 11, 12, 13, 14, 15]);
  s.moveTo(13, {}, order);
  assert.deepEqual([...s.ids], [13]);
  s.moveTo(15, {extend: true}, order);
  assert.deepEqual([...s.ids].sort(), [13, 14, 15]);
  assert.equal(s.anchor, 13, "the anchor stays while extending");
  s.all(order);
  assert.equal(s.size, 6);
  assert.deepEqual(s.targets("grid").length, 6);
  assert.deepEqual(s.targets("loupe"), [15]);
  s.retain((id) => id !== 15 && id !== 10, 14);
  assert.equal(s.has(15), false);
  assert.equal(s.active, 14);
});

test("grid geometry and visible ranges stay bounded for 100,000 cells", () => {
  const g = M.gridGeometry(1200, 180, 100000);
  assert.ok(g.cols >= 5 && g.cols <= 7, `cols ${g.cols}`);
  assert.ok(g.cellW >= 180);
  assert.equal(g.rows, Math.ceil(100000 / g.cols));
  const r0 = M.visibleRange(0, 800, g, 2);
  assert.equal(r0.first, 0);
  const r1 = M.visibleRange(g.height / 2, 800, g, 2);
  const n1 = r1.last - r1.first + 1;
  assert.ok(n1 <= (Math.ceil(800 / (g.cellH + g.gap)) + 1 + 4) * g.cols, `${n1} cells in the middle`);
  const r2 = M.visibleRange(g.height - 800, 800, g, 2);
  for (const r of [r0, r2]) assert.ok(r.last - r.first + 1 <= n1, "never more cells than in the middle");
  assert.equal(r2.last, 99999);
  const p = M.cellPosition(g.cols + 1, g);
  assert.equal(p.row, 1);
  assert.equal(p.col, 1);
  assert.equal(M.visibleRange(0, 800, M.gridGeometry(1200, 180, 0)).last, -1);
});

test("facet helpers: rating sums for ≥ = ≤, date tree", () => {
  const f = {0: 10, 1: 1, 2: 2, 3: 3, 4: 4, 5: 5};
  assert.deepEqual(M.ratingCounts(f, "ge"), [25, 15, 14, 12, 9, 5]);
  assert.deepEqual(M.ratingCounts(f, "le"), [10, 11, 13, 16, 20, 25]);
  assert.deepEqual(M.ratingCounts(f, "eq"), [10, 1, 2, 3, 4, 5]);
  const t = M.dateTree([{value: null, count: 4}, {value: "2025-02-03", count: 2}, {value: "2025-02-27", count: 1}, {value: "2026-12-01", count: 5}]);
  assert.equal(t.undated, 4);
  assert.deepEqual(t.years.map((y) => [y.year, y.count]), [["2025", 3], ["2026", 5]]);
  assert.deepEqual(t.years[0].months[0], {month: "2025-02", count: 3, from: "2025-02-01", to: "2025-02-28", days: t.years[0].months[0].days});
});

test("AssetSource: batches, overrides survive refetches until settled, failures restore", async () => {
  const calls = [];
  const db = new Map([[1, {id: 1, rating: 0, flag: "none"}], [2, {id: 2, rating: 1, flag: "pick"}]]);
  const api = {
    get: async () => ({ids: [1, 2, 9], matched: 3, total: 3, query: ""}),
    post: async (path, body) => { calls.push(body.ids); return {items: body.ids.filter((id) => db.has(id)).map((id) => ({...db.get(id)}))}; },
  };
  const changes = [];
  const s = new AssetSource(api, {onItems: (c) => changes.push([...c])});
  await s.loadIds("");
  assert.equal(s.indexOf(2), 1);
  s.want([1, 2, 9]);
  await new Promise((r) => setTimeout(r, 10));
  assert.deepEqual(calls, [[1, 2, 9]]);
  assert.equal(s.get(9), null, "unknown id: tombstone");
  s.want([1, 2, 9]);
  assert.equal(calls.length, 1, "fresh ids are not asked for again");
  s.override(1, {rating: 3, flag: "pick"});
  assert.equal(s.get(1).flag, "pick");
  s.invalidate([1]);
  s.want([1]);
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(s.get(1).flag, "pick", "the override wins over a refetch while the request is pending");
  s.settle(1, {rating: 3, flag: "pick", want_tier: "picked"});
  assert.equal(s.get(1).want_tier, "picked");
  s.override(2, {rating: 4});
  s.override(2, {rating: 5});
  s.settle(2, {rating: 4});
  assert.equal(s.get(2).rating, 5, "an older answer does not undo a newer prediction");
  s.settle(2, {rating: 5});
  assert.equal(s.get(2).rating, 5);
  s.dispose();
});

test("Quick Collection route, source changes, API query and Develop hash", () => {
  const s = M.stateFromRoute(route("#library/grid?quick=1&sort=name:desc&id=42"));
  assert.equal(s.quick, true);
  assert.equal(s.folder, null);
  assert.equal(s.collection, null);
  assert.equal(s.sort, "name:desc");
  assert.equal(s.id, 42);
  assert.equal(M.routeHash(s), "#library/grid?quick=1&sort=name:desc&id=42");
  assert.equal(M.apiQuery(s), "?stacks=expand&sort=name:desc", "API query uses stacks=expand and never sends unknown quick param");
  assert.equal(M.savedQuery(s, {withSource: true}), "sort=name:desc", "saved filter query never includes quick");

  // Switching to Quick Collection clears folder/collection; switching back to All clears quick.
  const fromFolder = M.changeSource(M.stateFromRoute(route("#library?folder=7&flag=pick")), {quick: true});
  assert.equal(fromFolder.quick, true);
  assert.equal(fromFolder.folder, null);
  assert.equal(M.filterActive(fromFolder.filter), false);
  const backAll = M.changeSource(fromFolder, {folder: null, collection: null});
  assert.equal(backAll.quick, false);
  assert.equal(backAll.folder, null);

  // Opening Develop from Quick Collection carries the Quick Collection ids instead of the whole library.
  const sel = new M.Selection();
  sel.single(42);
  const fakeSource = {ids: [10, 42, 88], count: 3, indexOf: (id) => [10, 42, 88].indexOf(id)};
  assert.equal(M.developHash(s, sel, fakeSource), "#develop?id=42&ids=10,42,88");
});

test("QuickCollection toggles, clears, persists in sessionStorage and never mixes catalogs", () => {
  const bag = new Map();
  const storage = {
    getItem: (k) => (bag.has(k) ? bag.get(k) : null),
    setItem: (k, v) => { bag.set(k, String(v)); },
  };
  const keyA = M.catalogKey({state_dir: "/tmp/a", library: {library_id: "aaa111"}}, "real");
  const keyB = M.catalogKey({state_dir: "/tmp/b", library: {library_id: "bbb222"}}, "real");
  const keyMock = M.catalogKey({state_dir: "/tmp/a", library: {library_id: "aaa111"}}, "mock");
  assert.equal(M.catalogKey({library: null}, "real"), null);
  assert.notEqual(keyA, keyB);
  assert.notEqual(keyA, keyMock);

  const qc = new M.QuickCollection(storage);
  qc.setCatalog(keyA);
  assert.deepEqual(qc.toggle([10, 20]), {action: "add", changed: [10, 20], count: 2});
  // Partial overlap adds only the missing ids.
  assert.deepEqual(qc.toggle([20, 30]), {action: "add", changed: [30], count: 3});
  assert.deepEqual(qc.ids, [10, 20, 30]);
  // Full overlap removes all toggled ids.
  assert.deepEqual(qc.toggle([10, 30]), {action: "remove", changed: [10, 30], count: 1});
  assert.deepEqual(qc.ids, [20]);

  // Reloading in the same session restores the same catalog's items.
  const qcReloaded = new M.QuickCollection(storage);
  qcReloaded.setCatalog(keyA);
  assert.deepEqual(qcReloaded.ids, [20]);

  // Switching to another catalog starts empty and never leaks catalog A's ids.
  qcReloaded.setCatalog(keyB);
  assert.equal(qcReloaded.size, 0);
  assert.deepEqual(qcReloaded.ids, []);
  qcReloaded.toggle([99]);
  assert.deepEqual(qcReloaded.ids, [99]);

  // Mock mode with same library_id is also separate.
  qcReloaded.setCatalog(keyMock);
  assert.equal(qcReloaded.size, 0);

  // Returning to catalog A restores catalog A's own items only.
  qcReloaded.setCatalog(keyA);
  assert.deepEqual(qcReloaded.ids, [20]);
  assert.equal(qcReloaded.clear(), 1);
  assert.equal(qcReloaded.size, 0);

  // Null catalog clears active view without touching stored catalogs.
  qcReloaded.setCatalog(keyB);
  assert.deepEqual(qcReloaded.ids, [99]);
  qcReloaded.setCatalog(null);
  assert.equal(qcReloaded.size, 0);
});
