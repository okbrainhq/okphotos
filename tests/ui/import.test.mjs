// tests/ui/import.test.mjs - the pure logic of the Import module (WP-D4) under Node: paths and
// destination rules, where files land, item badges, the selection and its exclude list (checked
// against the mock's POST /api/import), the space check, the rate meter, the pause reason, the
// result summary, the damaged report, re-attach decisions, grid geometry, and the mock's import
// flow (scan counts, back-pressure, failures, dest_folder rule). Run: node --test tests/ui/
import {test} from "node:test";
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const M = await import(join(STATIC, "modules", "import", "model.js"));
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
const item = (rel, extra = {}) => ({index: 0, rel, name: rel.split("/").pop(), size: 100, mtime: "2026-12-03T09:14:24Z", kind: "raw", status: "new", damaged: null, duplicate_of: null, dest_name: rel.split("/").pop(), import: true, preview: true, ...extra});

test("absolute paths: clean check, tidy, parent, base, crumbs", () => {
  assert.ok(M.isCleanAbs("/"));
  assert.ok(M.isCleanAbs("/media/me/CARD"));
  for (const p of ["media", "/a/", "/a//b", "/a/./b", "/a/../b", ""]) assert.equal(M.isCleanAbs(p), false, p);
  assert.equal(M.tidyPath(" /media//me/CARD/ "), "/media/me/CARD");
  assert.equal(M.tidyPath("/a/b/../c/."), "/a/c");
  assert.equal(M.tidyPath("~/Pictures", "/home/me"), "/home/me/Pictures");
  assert.equal(M.tidyPath("relative/path"), null);
  assert.equal(M.tidyPath(""), null);
  assert.equal(M.tidyPath("/.."), "/");
  assert.equal(M.parentOf("/a/b"), "/a");
  assert.equal(M.parentOf("/a"), "/");
  assert.equal(M.baseOf("/media/me/CARD"), "CARD");
  assert.deepEqual(M.crumbs("/media/me").map((c) => c.path), ["/", "/media", "/media/me"]);
  assert.deepEqual(M.crumbs("/").map((c) => c.name), ["/"]);
});

test("destination: parse, name rules (API.md 4.2), suggestion", () => {
  assert.deepEqual(M.parseDest(" /2026//Kyoto/ "), {path: "2026//Kyoto", error: M.parseDest("2026//Kyoto").error});
  assert.ok(M.parseDest("2026//Kyoto").error, "an empty segment is an error");
  assert.deepEqual(M.parseDest("2026/2026-12 Kyoto"), {path: "2026/2026-12 Kyoto", error: null});
  assert.deepEqual(M.parseDest(""), {path: "", error: null});
  assert.deepEqual(M.parseDest("/"), {path: "", error: null});
  for (const bad of [".hidden", "a/..", "a/ b", "a/b /c", "x\u0001y", "é".repeat(130)]) assert.ok(M.parseDest(bad).error, bad);
  assert.equal(M.suggestDest("/mnt/Arunoda002/Q2"), "Q2");
  assert.equal(M.suggestDest("/media/me/.hidden"), "hidden");
  assert.equal(M.suggestDest("/"), "");
});

test("existing folders: matching and dest info", () => {
  const folders = [{id: 1, path: "2026", count_recursive: 3}, {id: 2, path: "2026/2026-12 Kyoto", count_recursive: 3}, {id: 3, path: "Q2", count_recursive: 9}, {id: 4, path: "Archive/q2 old", count_recursive: 1}];
  assert.deepEqual(M.matchFolders(folders, "q2").map((f) => f.id), [3, 4]);
  assert.deepEqual(M.matchFolders(folders, "2026").map((f) => f.id), [1, 2]);
  assert.equal(M.matchFolders(folders, "").length, 4);
  assert.deepEqual(M.destInfo(folders, "q2"), {exists: true, folder: folders[2], top: false, existingPrefix: "Q2"});
  const n = M.destInfo(folders, "2026/New");
  assert.equal(n.exists, false);
  assert.equal(n.existingPrefix, "2026");
  assert.equal(M.destInfo(folders, "").top, true);
});

test("where files land: destination + source subfolders + dest_name", () => {
  assert.equal(M.landsIn("Q2", "2020-07/L1090001.DNG"), "Q2/2020-07/L1090001.DNG");
  assert.equal(M.landsIn("Q2", "L1.DNG", "L1-2.DNG"), "Q2/L1-2.DNG");
  assert.equal(M.landsIn("", "100LEICA/L1.DNG"), "100LEICA/L1.DNG");
  assert.match(M.landsInHint("Q2", "/mnt/x/Q2"), /^Q2\/<subfolders of Q2>\/<file>$/);
});

test("item badges say why a file is or is not imported", () => {
  assert.equal(M.itemBadge(item("a.DNG")).key, "new");
  const dup = M.itemBadge(item("a.DNG", {status: "duplicate", duplicate_of: 42, import: false}));
  assert.equal(dup.key, "duplicate");
  assert.match(dup.tip, /asset 42/);
  assert.match(dup.tip, /Skipped/);
  assert.equal(M.itemBadge(item("a.DNG", {status: "damaged", damaged: "empty", import: false})).key, "empty");
  assert.match(M.itemBadge(item("a.DNG", {status: "damaged", damaged: "truncated"})).tip, /never promoted/);
  const col = M.itemBadge(item("a.DNG", {status: "collision", dest_name: "a-2.DNG"}));
  assert.equal(col.key, "collision");
  assert.match(col.tip, /a-2\.DNG/);
  assert.equal(M.notImportedReason(item("a", {status: "duplicate", import: false})), "already in the library");
  assert.equal(M.notImportedReason(item("a", {status: "damaged", damaged: "empty", import: false})), "empty file");
  assert.equal(M.notImportedReason(item("a")), null);
});

test("kind counts and filters", () => {
  const items = [item("A/1.DNG"), item("A/2.JPG", {kind: "jpeg"}), item("B/3.MP4", {kind: "video", preview: false}), item("x.DAT", {kind: "other", preview: false, status: "duplicate", import: false})];
  assert.deepEqual(M.kindCounts(items), {raw: 1, jpeg: 1, video: 1, other: 1, noPreview: 2});
  assert.deepEqual(M.filterPositions(items), [0, 1, 2, 3]);
  assert.deepEqual(M.filterPositions(items, {status: "duplicate"}), [3]);
  assert.deepEqual(M.filterPositions(items, {folder: "A"}), [0, 1]);
  assert.deepEqual(M.filterPositions(items, {folder: ""}), [3]);
  assert.deepEqual(M.filterPositions(items, {status: "new", folder: "B"}), [2]);
});

test("selection: per file, per folder (direct and recursive), all, none, totals", () => {
  const items = [
    item("A/1.DNG", {size: 10}), item("A/2.DNG", {size: 20}), item("A/sub/3.DNG", {size: 30}),
    item("B/4.DNG", {size: 40, status: "duplicate", import: false}), item("B/5.DNG", {size: 50}), item("top.JPG", {size: 1, kind: "jpeg"}),
  ];
  const s = new M.ScanSelection(items);
  assert.deepEqual(s.totals(), {files: 5, bytes: 111, importable: 5, excluded: 0});
  assert.equal(s.toggle(3), false, "a duplicate cannot be selected");
  assert.equal(s.included(3), false);
  s.toggle(0);
  assert.equal(s.included(0), false);
  assert.equal(s.folderState("A"), "some");
  assert.equal(s.folderState("A", {recursive: true}), "some");
  assert.equal(s.setFolder("A", false), 1);
  assert.equal(s.folderState("A"), "none");
  assert.equal(s.folderState("A/sub"), "all", "a folder toggle is not recursive (folders[] are per directory)");
  s.setFolder("A", false, {recursive: true});
  assert.equal(s.folderState("A", {recursive: true}), "none");
  assert.equal(s.folderState("B"), "all", "B's duplicate does not count");
  assert.deepEqual(s.totals(), {files: 2, bytes: 51, importable: 5, excluded: 3});
  s.setAll(false);
  assert.equal(s.totals().files, 0);
  s.setAll(true);
  assert.equal(s.totals().files, 5);
  assert.equal(s.folderState("C"), "empty");
  // setItems keeps exclusions of files still present.
  s.toggle(4);
  s.setItems(items.slice(0, 5));
  assert.equal(s.excluded.has("B/5.DNG"), true);
  assert.equal(M.topLevelProblem("", s), false);
  s.setItems(items);
  assert.equal(M.topLevelProblem("", s), true);
  assert.equal(M.topLevelProblem("Dest", s), false);
  s.set(5, false);
  assert.equal(M.topLevelProblem("", s), false, "excluded top-level files need no destination");
});

test("exclude list: outermost fully excluded directories as dir/, other files by rel, round trip", () => {
  const items = [
    item("A/1.DNG"), item("A/2.DNG"), item("A/sub/3.DNG"), item("A/sub/4.DNG"),
    item("B/5.DNG"), item("B/dup.DNG", {status: "duplicate", import: false}), item("C/6.DNG"), item("top.JPG"),
  ];
  const s = new M.ScanSelection(items);
  assert.deepEqual(s.excludeList(), []);
  s.setFolder("A/sub", false);
  assert.deepEqual(s.excludeList(), ["A/sub/"]);
  s.setFolder("A", false);
  assert.deepEqual(s.excludeList(), ["A/"], "A/sub/ is covered by A/");
  s.set(4, false); // B/5.DNG: B's only importable file → B/ (its duplicate is excluded too, harmless)
  assert.deepEqual(s.excludeList(), ["A/", "B/"]);
  s.set(7, false);
  assert.deepEqual(s.excludeList(), ["A/", "B/", "top.JPG"]);
  s.set(0, true);
  assert.deepEqual(s.excludeList(), ["A/sub/", "B/", "A/2.DNG", "top.JPG"], "directories first, then files");
  const t = new M.ScanSelection(items);
  t.applyExcludeList(s.excludeList());
  assert.deepEqual([...t.excluded].sort(), [...s.excluded].sort());
});

test("space check, rate meter, eta, pause reason", () => {
  assert.deepEqual(M.spaceCheck({inbox_free: 100, inbox_min_free: 20, fits: true}, 80), {bytes: 80, room: 80, free: 100, keep: 20, fits: true});
  assert.equal(M.spaceCheck({inbox_free: 100, inbox_min_free: 20}, 81).fits, false);
  assert.equal(M.spaceCheck(null, 1), null);
  const r = new M.RateMeter(6000);
  assert.equal(r.rate(), null);
  r.add(0, 0, 0);
  r.add(1000, 10, 100e6);
  r.add(2000, 20, 200e6);
  const v = r.rate(1000e6);
  assert.equal(Math.round(v.bytesPerSec), 100e6);
  assert.equal(Math.round(v.filesPerSec), 10);
  assert.equal(Math.round(v.etaSec), 10);
  r.add(10000, 100, 1000e6);
  assert.ok(r.samples.length <= 3, "old samples leave the window");
  r.add(11000, 1, 1); // a new job: counters went down
  assert.equal(r.samples.length, 1);
  assert.equal(M.eta(42), "42 s");
  assert.equal(M.eta(125), "2 min 05 s");
  assert.equal(M.eta(3720), "1 h 02 min");
  assert.equal(M.eta(null), "–");
  const cache = {inbox: {bytes: 8e10, count: 900, min_free_bytes: 2e10, paused: true}, disks: {state: {free_bytes: 2.1e10}}};
  const online = M.pauseReason({cache, working: "online"});
  assert.match(online.detail, /continues by itself/);
  assert.equal(online.facts.length, 2);
  assert.match(online.facts.join(" "), /900 files/);
  assert.match(M.pauseReason({cache, working: "offline"}).detail, /working root is offline/);
  assert.equal(M.pauseReason({}).facts.length, 0);
});

test("result summary and the damaged-file report", () => {
  const result = {import_id: "i_00007", dest_folder_id: 17, imported: 853, duplicates: 12, excluded: 2,
    damaged: [{rel: "100LEICA/L1000400.DNG", damaged: "truncated", asset_id: 5100}, {rel: "100LEICA/L1000401.DNG", damaged: "empty", asset_id: null}],
    collisions: [{rel: "100LEICA/L1000001.DNG", dest_name: "L1000001-2.DNG", asset_id: 5101}],
    failed: [{rel: "100LEICA/L1000777.DNG", error: "read_error", message: "input/output error"}]};
  assert.deepEqual(M.resultSummary(result), {imported: 853, duplicates: 12, excluded: 2, damaged: 2, truncated: 1, empty: 1, collisions: 1, failed: 1});
  assert.equal(M.resultSummary(null), null);
  const text = M.damagedReport(result.damaged, {source: "/media/CARD"});
  const lines = text.split("\n");
  assert.equal(lines.length, 3);
  assert.match(lines[0], /2 damaged files in \/media\/CARD/);
  assert.equal(lines[1], "100LEICA/L1000400.DNG\ttruncated\ttruncated: imported, flagged, never promoted\tasset 5100");
  assert.match(lines[2], /^100LEICA\/L1000401\.DNG\tempty\tempty file/);
  const fromScan = M.damagedReport([item("a.DNG", {damaged: "empty", size: 0}), item("b.DNG")]);
  assert.equal(fromScan, "a.DNG\tempty\tempty file (0 bytes): not imported\t0 bytes");
});

test("re-attach after a reload picks the right job", () => {
  const job = (id, kind, state) => ({id, kind, state});
  assert.deepEqual(M.pickAttach({}, []), {kind: null, job: null, own: false});
  // A running import is followed, ours or not.
  let p = M.pickAttach({importJob: "j_9"}, [job("j_9", "import", "running")]);
  assert.equal(p.kind, "import");
  assert.equal(p.own, true);
  p = M.pickAttach({importJob: "j_1"}, [job("j_9", "import", "running")]);
  assert.equal(p.own, false, "a running import with another id: resumed or started elsewhere");
  // The saved import ended: show its result.
  p = M.pickAttach({importJob: "j_9", scanJob: "j_8"}, [job("j_9", "import", "done"), job("j_8", "import_scan", "done")]);
  assert.deepEqual([p.kind, p.own], ["import", true]);
  // A saved id that now names another kind of job (a fresh daemon state) is not ours.
  p = M.pickAttach({importJob: "j_2", scanJob: "j_1"}, [job("j_2", "storage_apply", "done"), job("j_1", "import_scan", "running")]);
  assert.equal(p.kind, "scan");
  p = M.pickAttach({inPlaceJob: "j_4"}, [job("j_4", "import_in_place", "running")]);
  assert.deepEqual([p.kind, p.own], ["in_place", true]);
  // A resumed import is a new job with the same refs.import_id (API.md 2.3): ours.
  p = M.pickAttach({importJob: "j_1", importId: "i_00007"}, [{...job("j_9", "import", "running"), refs: {import_id: "i_00007"}}]);
  assert.deepEqual([p.kind, p.own], ["import", true]);
  p = M.pickAttach({importJob: "j_1", importId: "i_00007"}, [{...job("j_9", "import", "running"), refs: {import_id: "i_00008"}}]);
  assert.equal(p.own, false, "another import_id is not ours");
  assert.equal(M.sameImport("i_1", {kind: "import", refs: {import_id: "i_1"}}), true);
  assert.equal(M.sameImport("i_1", {kind: "import_in_place", refs: {import_id: "i_1"}}), false);
  assert.equal(M.sameImport(null, {kind: "import", refs: {}}), false);
  assert.equal(M.isStale({finished_at: "2026-12-10T07:00:00Z"}, Date.parse("2026-12-10T08:00:01Z")), true);
  assert.equal(M.isStale({finished_at: "2026-12-10T07:30:00Z"}, Date.parse("2026-12-10T08:00:01Z")), false);
  assert.equal(M.isStale({finished_at: null}, Date.now()), false);
  assert.equal(M.isActive(job("x", "import", "queued")), true);
  assert.equal(M.isActive(job("x", "import", "failed")), false);
});

test("grid geometry and visible ranges", () => {
  const g = M.gridGeometry(1000, 168, 10000);
  assert.equal(g.cols, 5);
  assert.equal(g.rows, 2000);
  assert.equal(g.cellH, Math.round(g.cellW * 0.75) + 40);
  const r = M.visibleRange(0, 800, g, 2);
  assert.equal(r.first, 0);
  assert.ok(r.last < 60 && r.last >= 20);
  const deep = M.visibleRange(g.height - 800, 800, g, 2);
  assert.equal(deep.last, 9999);
  assert.deepEqual(M.cellPosition(6, g), {x: g.pad + (g.cellW + g.gap), y: g.pad + g.cellH + g.gap, row: 1, col: 1});
  assert.deepEqual(M.visibleRange(0, 800, M.gridGeometry(1000, 168, 0)), {first: 0, last: -1});
});

test("mock: scanning the card gives the documented counts, and exclude lists are accepted", async () => {
  const mock = await createMock({assets: 2000, seed: 1, speed: 100});
  try {
    const st = await call(mock, "POST", "/api/import/scan", {source: "/media/mock/CARD", dest_folder: "Card test"});
    assert.equal(st.status, 202);
    const scan = await until(async () => { const r = await call(mock, "GET", `/api/import/scan/${st.body.scan_id}`); return r.body.state === "done" && r.body; });
    assert.deepEqual(scan.counts, {total: 170, new: 165, duplicate: 0, damaged: 4, collision: 1});
    assert.equal(scan.ignored, 13);
    const all = [];
    let after = null;
    for (;;) {
      const r = await call(mock, "GET", `/api/import/scan/${scan.scan_id}/items?limit=50${after ? `&after=${after}` : ""}`);
      all.push(...r.body.items);
      if (!r.body.next) break;
      after = r.body.next;
    }
    assert.equal(all.length, 170);
    const s = new M.ScanSelection(all);
    assert.equal(s.totals().files, 169, "the empty file is never imported");
    s.setFolder("DCIM/101MOCK", false);
    s.set(all.findIndex((it) => it.rel === "MISC/SETTINGS.DAT"), false);
    s.set(all.findIndex((it) => it.rel === "DCIM/100MOCK/LQ2_90001.DNG"), false);
    const exclude = s.excludeList();
    assert.deepEqual(exclude, ["DCIM/101MOCK/", "MISC/", "DCIM/100MOCK/LQ2_90001.DNG"]);
    const imp = await call(mock, "POST", "/api/import", {scan_id: scan.scan_id, exclude});
    assert.equal(imp.status, 202);
    const job = await until(async () => { const r = await call(mock, "GET", `/api/jobs/${imp.body.job_id}`); return r.body.job.state === "done" && r.body.job; });
    assert.equal(job.result.imported, s.totals().files);
    assert.equal(job.result.excluded, 169 - s.totals().files);
    assert.equal(job.result.collisions.length, 1);
    assert.equal(job.result.collisions[0].dest_name, "lq2_90002-2.dng");
    assert.deepEqual(job.result.damaged.map((d) => d.damaged).sort(), ["empty", "truncated", "truncated", "truncated"]);
    // A second scan finds the imported files as duplicates.
    const again = await call(mock, "POST", "/api/import/scan", {source: "/media/mock/CARD", dest_folder: "Card test"});
    const scan2 = await until(async () => { const r = await call(mock, "GET", `/api/import/scan/${again.body.scan_id}`); return r.body.state === "done" && r.body; });
    assert.equal(scan2.counts.duplicate, job.result.imported);
  } finally {
    mock.control.dispose();
  }
});

test("mock: top-level files need a destination folder; back-pressure and failures (WP-D4 hooks)", async () => {
  const mock = await createMock({assets: 500, seed: 2, speed: 50});
  const events = [];
  const es = new mock.EventSource("/api/events");
  es.addEventListener("import", (e) => events.push(JSON.parse(e.data)));
  try {
    const st = await call(mock, "POST", "/api/import/scan", {source: "/media/mock/CARD/DCIM/101MOCK", dest_folder: ""});
    const scan = await until(async () => { const r = await call(mock, "GET", `/api/import/scan/${st.body.scan_id}`); return r.body.state === "done" && r.body; });
    const bad = await call(mock, "POST", "/api/import", {scan_id: scan.scan_id, exclude: []});
    assert.equal(bad.status, 400);
    assert.equal(bad.body.param, "dest_folder");
    // Back-pressure: hold the inbox, see inbox_paused, release, finish.
    const st2 = await call(mock, "POST", "/api/import/scan", {source: "/media/mock/CARD/DCIM/101MOCK", dest_folder: "Held"});
    await until(async () => (await call(mock, "GET", `/api/import/scan/${st2.body.scan_id}`)).body.state === "done");
    mock.control.state.importer.holdInbox(true);
    const imp = await call(mock, "POST", "/api/import", {scan_id: st2.body.scan_id, exclude: []});
    assert.equal(imp.status, 202);
    await until(() => events.some((e) => e.job_id === imp.body.job_id && e.inbox_paused));
    const cache = await call(mock, "GET", "/api/storage/cache");
    assert.equal(cache.body.inbox.paused, true);
    mock.control.state.importer.holdInbox(false);
    const done = await until(async () => { const r = await call(mock, "GET", `/api/jobs/${imp.body.job_id}`); return r.body.job.state === "done" && r.body.job; });
    assert.equal(done.result.imported, 48);
    assert.equal(events.filter((e) => e.job_id === imp.body.job_id).at(-1).inbox_paused, false);
    // Failures: two files fail, then the job fails after 5 files with a partial result.
    const st3 = await call(mock, "POST", "/api/import/scan", {source: "/media/mock/ARCHIVE/Sony", dest_folder: "Fail"});
    await until(async () => (await call(mock, "GET", `/api/import/scan/${st3.body.scan_id}`)).body.state === "done");
    mock.control.state.importer.failFiles = 2;
    mock.control.state.importer.failJobAfter = {files: 5, code: "no_space", message: "the inbox disk is full"};
    const imp3 = await call(mock, "POST", "/api/import", {scan_id: st3.body.scan_id, exclude: []});
    const failed = await until(async () => { const r = await call(mock, "GET", `/api/jobs/${imp3.body.job_id}`); return r.body.job.state === "failed" && r.body.job; });
    assert.deepEqual(failed.error, {error: "no_space", message: "the inbox disk is full"});
    assert.equal(failed.result.failed.length, 2);
    assert.equal(failed.result.imported, 3);
  } finally {
    es.close();
    mock.control.dispose();
  }
});
