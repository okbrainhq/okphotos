// tests/ui/export.test.mjs - the pure logic of the Export dialog (WP-D6) under Node: remembered
// settings, capabilities from GET /api/status, validation (ranges of API.md 6.6, destinations the
// contract refuses), the request for ids and for a filter, where a server error lands, the result
// summary, the re-attach choice; and the mock's export job (progress, skipped, failed, conflicts
// across exports, TIFF without the core's exporter, cancel with a partial result, dest errors).
// Run: node --test tests/ui/
import {test} from "node:test";
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const M = await import(join(STATIC, "modules", "export", "model.js"));
const {createMock} = await import(join(STATIC, "mock", "index.js"));

const H = {"X-OKPhotos": "1", "Content-Type": "application/json"};
async function call(mock, method, path, body) {
  const res = await mock.fetch(path, {method, headers: H, body: body === undefined ? undefined : JSON.stringify(body)});
  return {status: res.status, body: await res.json()};
}
async function waitJob(mock, id, ms = 10000) {
  const end = Date.now() + ms;
  for (;;) {
    const {body} = await call(mock, "GET", `/api/jobs/${id}`);
    if (["done", "failed", "cancelled"].includes(body.job.state)) return body;
    if (Date.now() > end) throw new Error(`job ${id} did not end`);
    await new Promise((r) => setTimeout(r, 10));
  }
}
const STATUS = {
  state_dir: "/home/me/.local/share/okphotos/state", cache_dir: "/home/me/.cache/okphotos",
  core: {stub: true, caps: ["synthetic", "params", "render", "jpeg"]},
  library: {roots: [{role: "working", path: "/mnt/okdisk/photos"}, {role: "picked", path: "/mnt/okdisk/picked"}, {role: "backup", path: null}]},
};
const FULL = {...STATUS, core: {stub: false, caps: [...STATUS.core.caps, "export"]}};

test("remembered settings: defaults, valid values kept, invalid ones dropped", () => {
  assert.deepEqual(M.normaliseSettings(null), {...M.DEFAULTS});
  assert.deepEqual(M.normaliseSettings("junk"), {...M.DEFAULTS});
  const s = M.normaliseSettings({dest: "/x", format: "tiff16", quality: 75, subsampling: "444", size: "long_edge", long_edge: 3000, sharpen: "print", metadata: "no_gps", on_conflict: "skip", extra: 1});
  assert.deepEqual(s, {dest: "/x", format: "tiff16", gpu: true, reencode: false, quality: 75, subsampling: "444", size: "long_edge", long_edge: 3000, colorspace: "srgb", sharpen: "print", metadata: "no_gps", on_conflict: "skip"});
  const bad = M.normaliseSettings({format: "png", quality: 101, long_edge: 15, colorspace: "adobe", sharpen: "max", metadata: 1, on_conflict: "rename", dest: 7});
  assert.deepEqual(bad, {...M.DEFAULTS});
  assert.equal(M.normaliseSettings({quality: 50.5}).quality, 90);
});

test("the remembered job list: newest first, bounded, marked seen", () => {
  let list = [];
  for (let i = 1; i <= 25; i++) list = M.rememberJob(list, {id: `j_${i}`, dest: "/d"});
  assert.equal(list.length, 20);
  assert.equal(list[0].id, "j_25");
  assert.equal(list[0].seen, false);
  list = M.rememberJob(list, {id: "j_10", dest: "/e"});
  assert.equal(list[0].id, "j_10");
  assert.equal(list.filter((e) => e.id === "j_10").length, 1);
  list = M.markSeen(list, "j_10");
  assert.equal(list[0].seen, true);
  assert.equal(list[1].seen, false);
});

test("capabilities follow core.caps: TIFF only with the core's exporter", () => {
  const c = M.capabilities(STATUS);
  assert.equal(c.known, true);
  assert.equal(c.exporter, false);
  assert.deepEqual(c.formats, {jpeg: true, tiff8: false, tiff16: false});
  assert.match(c.note, /no exporter yet/);
  const f = M.capabilities(FULL);
  assert.equal(f.exporter, true);
  assert.deepEqual(f.formats, {jpeg: true, tiff8: true, tiff16: true});
  assert.equal(f.note, null);
  const u = M.capabilities(null);
  assert.equal(u.known, false);
  assert.equal(u.formats.tiff8, false);
  assert.match(u.note, /did not report/);
  // A remembered TIFF falls back to JPEG only while TIFF is not available.
  assert.equal(M.fitSettings({...M.DEFAULTS, format: "tiff8"}, c).format, "jpeg");
  assert.equal(M.fitSettings({...M.DEFAULTS, format: "tiff8"}, f).format, "tiff8");
});

test("destinations the contract refuses: STATE, CACHE, storage roots", () => {
  assert.match(M.destProblem("/home/me/.local/share/okphotos/state/x", STATUS), /STATE/);
  assert.match(M.destProblem("/home/me/.cache/okphotos", STATUS), /cache/);
  assert.match(M.destProblem("/mnt/okdisk/photos/2026", STATUS), /working storage folder/);
  assert.match(M.destProblem("/mnt/okdisk/picked", STATUS), /picked/);
  assert.equal(M.destProblem("/mnt/okdisk/photos-export", STATUS), null, "a sibling with the same prefix is fine");
  assert.equal(M.destProblem("/home/me/Pictures/export", STATUS), null);
  assert.equal(M.destProblem("/x", null), null);
});

test("validation mirrors the ranges of API.md 6.6", () => {
  const ok = {...M.DEFAULTS, dest: "/home/me/out"};
  const caps = M.capabilities(STATUS);
  assert.deepEqual(M.validate(ok, {caps, status: STATUS}), {});
  assert.match(M.validate({...ok, dest: ""}).dest, /Choose/);
  assert.match(M.validate({...ok, dest: "out"}).dest, /absolute/);
  assert.equal(M.validate({...ok, dest: "~/out"}, {home: "/home/me"}).dest, undefined);
  assert.match(M.validate({...ok, dest: "/mnt/okdisk/photos/x"}, {status: STATUS}).dest, /inside the working/);
  for (const q of [0, 101, NaN, 1.5]) assert.ok(M.validate({...ok, quality: q}).quality, `quality ${q}`);
  for (const q of [1, 100]) assert.equal(M.validate({...ok, quality: q}).quality, undefined);
  assert.equal(M.validate({...ok, format: "tiff16", quality: NaN}, {caps: M.capabilities(FULL)}).quality, undefined, "quality is JPEG only");
  assert.match(M.validate({...ok, format: "tiff8"}, {caps}).format, /not available/);
  for (const n of [15, 65536, NaN]) assert.ok(M.validate({...ok, size: "long_edge", long_edge: n}).long_edge, `long edge ${n}`);
  for (const n of [16, 65535]) assert.equal(M.validate({...ok, size: "long_edge", long_edge: n}).long_edge, undefined);
  assert.equal(M.validate({...ok, size: "full", long_edge: NaN}).long_edge, undefined, "full size ignores the long edge");
  assert.match(M.validate(ok, {target: {scope: "ids", ids: []}}).scope, /no photos/);
  assert.match(M.validate(ok, {target: {scope: "ids", ids: Array.from({length: 50001}, (_, i) => i + 1)}}).scope, /50,000/);
  assert.match(M.validate(ok, {target: {scope: "filter", filter: "rating=eq:5", count: 0}}).scope, /no photos/);
  assert.equal(M.parseIntField(" 42 "), 42);
  assert.ok(Number.isNaN(M.parseIntField("4.2")));
  assert.ok(Number.isNaN(M.parseIntField("")));
});

test("the request: ids or filter, tidied dest, JPEG-only fields, long edge 0 for full size", () => {
  const s = {...M.DEFAULTS, dest: " /home/me//out/ ", quality: 80, subsampling: "444", size: "long_edge", long_edge: 3000, sharpen: "none", metadata: "no_gps", on_conflict: "replace"};
  assert.deepEqual(M.buildRequest({scope: "ids", ids: [3, 1, 3]}, s), {
    ids: [3, 1], dest: "/home/me/out", format: "jpeg", gpu: true, quality: 80, subsampling: "444", long_edge: 3000,
    colorspace: "srgb", sharpen: "none", metadata: "no_gps", on_conflict: "replace",
  });
  const f = M.buildRequest({scope: "filter", filter: "?folder=3&rating=ge:3", count: 10}, {...s, format: "tiff16", size: "full"});
  assert.deepEqual(f, {filter: "folder=3&rating=ge:3", dest: "/home/me/out", format: "tiff16", long_edge: 0, colorspace: "srgb", sharpen: "none", metadata: "no_gps", on_conflict: "replace"});
  assert.equal("ids" in f, false);
  assert.equal(M.buildRequest({scope: "filter", filter: ""}, s).filter, "", "everything (no filter parameters)");
  assert.equal(M.buildRequest({scope: "ids", ids: [1]}, {...s, dest: "~/x"}, {home: "/home/me"}).dest, "/home/me/x");
});

test("server errors land on the field named by param", () => {
  const e = (code, data = {}) => ({code, data, message: `m ${code}`});
  assert.equal(M.errorField(e("bad_request", {param: "dest"})), "dest");
  assert.equal(M.errorField(e("bad_request", {param: "long_edge"})), "long_edge");
  assert.equal(M.errorField(e("bad_request", {param: "quality"})), "quality");
  assert.equal(M.errorField(e("bad_request", {param: "ids"})), "scope");
  assert.equal(M.errorField(e("bad_request", {param: "filter"})), "scope");
  assert.equal(M.errorField(e("bad_request", {param: "surprise"})), null);
  assert.equal(M.errorField(e("bad_filter", {param: "rating"})), "scope");
  assert.equal(M.errorField(e("asset_not_found", {ids: [4]})), "scope");
  assert.equal(M.errorField(e("fs_denied")), "dest");
  assert.equal(M.errorField(e("fs_not_dir")), "dest");
  assert.equal(M.errorField(e("no_library")), null);
  assert.match(M.errorText(e("fs_denied"), "/root/x"), /\/root\/x cannot be created/);
  assert.match(M.errorText(e("asset_not_found", {ids: [4, 9]})), /2 photos no longer exist \(id 4, 9\)/);
  assert.equal(M.errorText(e("bad_request", {param: "dest"})), "m bad_request");
});

test("progress text and the result summary", () => {
  assert.equal(M.progressText({state: "running", progress: {done: 12, total: 40, unit: "assets", message: "L100.DNG"}}), "12 / 40 photos · L100.DNG");
  assert.equal(M.progressText({state: "queued", progress: {done: 0, total: 0, unit: "assets", message: ""}}), "Queued");
  const job = (state, result, extra = {}) => ({id: "j_1", kind: "export", state, progress: {done: 5, total: 5, unit: "assets"}, error: null, result, ...extra});
  const r = {dest: "/out", exported: 2, skipped: [{id: 3, reason: "unsupported_file"}, {id: 4, reason: "dest_exists"}, {id: 6, reason: "unsupported_file"}], failed: [{id: 5, error: "not_implemented", message: "no exporter"}], files: ["A.jpg", "B.jpg"]};
  const s = M.summarise(job("done", r));
  assert.equal(s.title, "Exported 2 of 5 photos");
  assert.equal(s.tone, "error");
  assert.equal(s.line, "2 files written, 3 skipped, 1 failed");
  assert.deepEqual(s.skipped.map((g) => [g.code, g.count]), [["unsupported_file", 2], ["dest_exists", 1]]);
  assert.match(s.skipped[0].text, /cannot be developed/);
  assert.deepEqual(s.failed.map((g) => [g.code, g.count, g.items[0].message]), [["not_implemented", 1, "no exporter"]]);
  assert.equal(s.dest, "/out");
  assert.equal(s.filesTruncated, false);
  assert.equal(s.partial, false);
  const all = M.summarise(job("done", {dest: "/out", exported: 5, skipped: [], failed: [], files: ["a", "b", "c", "d", "e"]}));
  assert.equal(all.title, "Exported 5 photos");
  assert.equal(all.tone, "good");
  const c = M.summarise(job("cancelled", {dest: "/out", exported: 1, skipped: [], failed: [], files: ["a"]}, {progress: {done: 2, total: 40, unit: "assets"}}));
  assert.equal(c.title, "Cancelled: 1 of 40 exported");
  assert.equal(c.partial, true);
  const f = M.summarise(job("failed", null, {error: {error: "interrupted", message: "the daemon stopped"}}));
  assert.match(f.title, /Export failed: the daemon stopped/);
  assert.equal(f.exported, 0);
  assert.equal(f.dest, null);
  const many = M.summarise(job("done", {dest: "/o", exported: 1500, skipped: [], failed: [], files: Array.from({length: 1000}, (_, i) => `${i}.jpg`)}, {progress: {done: 1500, total: 1500}}));
  assert.equal(many.filesTruncated, true);
  assert.equal(M.summarise(job("done", {dest: "/o", exported: 0, skipped: [], failed: [], files: []}, {progress: {done: 0, total: 0}})).title, "Nothing to export: the filter selected no photos");
  assert.equal(M.toastLine(job("done", r)), "2 files written, 3 skipped, 1 failed → /out");
});

test("re-attach: a running export first (ours before others), else our unseen recent result, else the form", () => {
  const now = Date.parse("2026-12-10T12:00:00Z");
  const j = (id, state, created, finished = null, kind = "export") => ({id, kind, state, created_at: created, finished_at: finished});
  const jobs = [
    j("j_1", "done", "2026-12-10T11:50:00Z", "2026-12-10T11:55:00Z"),
    j("j_2", "running", "2026-12-10T11:56:00Z"),
    j("j_3", "running", "2026-12-10T11:58:00Z"),
    j("j_4", "running", "2026-12-10T11:59:00Z", null, "import"),
  ];
  let p = M.pickAttach([{id: "j_2"}], jobs, now);
  assert.equal(p.mode, "progress");
  assert.equal(p.job.id, "j_2", "ours, though another export is newer");
  assert.deepEqual(p.others.map((x) => x.id), ["j_3"]);
  p = M.pickAttach([], jobs, now);
  assert.equal(p.job.id, "j_3", "none of ours: the newest running export");
  const ended = jobs.map((x) => (x.kind === "export" && x.state === "running" ? {...x, state: "done", finished_at: "2026-12-10T11:59:30Z"} : x));
  p = M.pickAttach([{id: "j_3", seen: false}, {id: "j_1", seen: true}], ended, now);
  assert.equal(p.mode, "result");
  assert.equal(p.job.id, "j_3");
  assert.equal(M.pickAttach([{id: "j_3", seen: true}], ended, now).mode, "form", "already looked at");
  assert.equal(M.pickAttach([{id: "j_3", seen: false}], ended, now + 3600000).mode, "form", "too old");
  assert.equal(M.pickAttach([{id: "j_9", seen: false}], ended, now).mode, "form", "the daemon no longer knows it");
  assert.equal(M.pickAttach(null, null, now).mode, "form");
  // A saved id that now names another kind (a new daemon state reuses ids) is not ours.
  assert.equal(M.pickAttach([{id: "j_4", seen: false}], [{...jobs[3], state: "done", finished_at: "2026-12-10T11:59:59Z"}], now).mode, "form");
});

// ---- the mock's export job ---------------------------------------------------------------------------

test("mock export: progress in assets, skipped unsupported files, files written into the mock filesystem", async () => {
  const mock = await createMock({assets: 300, speed: 50, seed: 3});
  try {
    const lib = mock.control.state.lib;
    const ids = [];
    const unsupported = [];
    for (let i = 0; i < lib.n && (ids.length < 6 || !unsupported.length); i++) {
      if (lib.developOf(i).ok) { if (ids.length < 6) ids.push(i + 1); } else if (!unsupported.length) unsupported.push(i + 1);
    }
    const r = await call(mock, "POST", "/api/export", {ids: [...ids, ...unsupported], dest: "/home/mock/Pictures/out", long_edge: 2000});
    assert.equal(r.status, 202);
    const {job, log} = await waitJob(mock, r.body.job_id);
    assert.equal(job.state, "done");
    assert.equal(job.progress.unit, "assets");
    assert.equal(job.progress.done, ids.length + 1);
    assert.equal(job.result.exported, ids.length);
    assert.deepEqual(job.result.skipped, [{id: unsupported[0], reason: "unsupported_file"}]);
    assert.ok(job.result.files.every((f) => f.endsWith(".jpg")));
    assert.ok(log.some((l) => l.level === "warn" && /no exporter/.test(l.msg)), "the fallback warning of the real job");
    const listing = (await call(mock, "GET", "/api/fs/list?path=/home/mock/Pictures/out&files=1")).body;
    assert.deepEqual(listing.entries.map((e) => e.name).sort(), [...job.result.files].sort(), "the folder was created and holds the files");
    // A second export into the same folder meets the first one's files.
    const again = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids: ids.slice(0, 2), dest: "/home/mock/Pictures/out", on_conflict: "skip"})).body.job_id);
    assert.deepEqual(again.job.result.skipped.map((s) => s.reason), ["dest_exists", "dest_exists"]);
    const suffix = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids: ids.slice(0, 1), dest: "/home/mock/Pictures/out"})).body.job_id);
    assert.match(suffix.job.result.files[0], /-2\.jpg$/);
    const replace = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids: ids.slice(0, 1), dest: "/home/mock/Pictures/out", on_conflict: "replace"})).body.job_id);
    assert.equal(replace.job.result.files[0], job.result.files[0]);
  } finally {
    mock.control.dispose();
  }
});

test("mock export: TIFF fails with not_implemented until the core reports its exporter; injected failures", async () => {
  const mock = await createMock({assets: 200, speed: 50, seed: 4});
  try {
    const lib = mock.control.state.lib;
    const ids = [];
    for (let i = 0; i < lib.n && ids.length < 3; i++) if (lib.developOf(i).ok) ids.push(i + 1);
    let st = (await call(mock, "GET", "/api/status")).body;
    assert.equal(st.core.caps.includes("export"), false);
    assert.equal(st.core.stub, true);
    const t = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids, dest: "/tmp/tiff", format: "tiff16"})).body.job_id);
    assert.equal(t.job.state, "done");
    assert.equal(t.job.result.exported, 0);
    assert.deepEqual(t.job.result.failed.map((f) => f.error), ["not_implemented", "not_implemented", "not_implemented"]);
    mock.control.setCoreCaps(["synthetic", "params", "container", "decode", "profiles", "base", "render", "simd", "geometry", "jpeg", "export"]);
    st = (await call(mock, "GET", "/api/status")).body;
    assert.equal(st.core.stub, false);
    assert.ok(st.core.caps.includes("export"));
    const ok = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids, dest: "/tmp/tiff2", format: "tiff8"})).body.job_id);
    assert.equal(ok.job.result.exported, 3);
    assert.ok(ok.job.result.files.every((f) => f.endsWith(".tif")));
    assert.equal(ok.log.some((l) => /no exporter/.test(l.msg)), false);
    mock.control.failNextExports(2, "io_error");
    const f = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids, dest: "/tmp/f"})).body.job_id);
    assert.equal(f.job.result.exported, 1);
    assert.deepEqual(f.job.result.failed.map((x) => [x.id, x.error]), [[ids[0], "io_error"], [ids[1], "io_error"]]);
  } finally {
    mock.control.dispose();
  }
});

test("mock export: cancel ends with a partial result; dest and request errors as the contract says", async () => {
  const mock = await createMock({assets: 2000, speed: 1, seed: 5});
  try {
    mock.control.state.develop.exportDelay = 20;
    const r = await call(mock, "POST", "/api/export", {filter: "", dest: "/home/mock/Pictures/all"});
    assert.equal(r.status, 202);
    await new Promise((res) => setTimeout(res, 150));
    assert.equal((await call(mock, "POST", `/api/jobs/${r.body.job_id}/cancel`, {})).status, 200);
    const c = await waitJob(mock, r.body.job_id);
    assert.equal(c.job.state, "cancelled");
    assert.ok(c.job.result && c.job.result.exported > 0 && c.job.result.exported < 2000, `partial ${JSON.stringify(c.job.result?.exported)}`);
    assert.equal(c.job.result.dest, "/home/mock/Pictures/all");
    // Several exports at once (API.md 1.8): no job_running.
    mock.control.state.develop.exportDelay = 1;
    const a = await call(mock, "POST", "/api/export", {ids: [1, 2], dest: "/tmp/a"});
    const b = await call(mock, "POST", "/api/export", {ids: [3, 4], dest: "/tmp/b"});
    assert.equal(a.status, 202);
    assert.equal(b.status, 202);
    const err = async (body) => (await call(mock, "POST", "/api/export", body)).body;
    assert.equal((await err({ids: [1], filter: "", dest: "/tmp/x"})).param, "ids");
    assert.equal((await err({dest: "/tmp/x"})).param, "ids");
    assert.equal((await err({ids: [], dest: "/tmp/x"})).param, "ids");
    assert.equal((await err({ids: [1], dest: "tmp/x"})).param, "dest");
    assert.equal((await err({ids: [1], dest: "/home/mock/.local/share/okphotos/state/x"})).param, "dest");
    assert.equal((await err({ids: [1], dest: "/tmp/x", quality: 0})).param, "quality");
    assert.equal((await err({ids: [1], dest: "/tmp/x", long_edge: 8})).param, "long_edge");
    assert.equal((await err({ids: [1], dest: "/tmp/x", colorspace: "adobergb"})).param, "colorspace");
    assert.equal((await err({ids: [1], dest: "/tmp/x", format: "png"})).param, "format");
    assert.equal((await err({ids: [1], dest: "/tmp/x", size: 3})).param, "size", "unknown fields are refused");
    assert.equal((await err({filter: "rating=ge:9", dest: "/tmp/x"})).error, "bad_filter");
    assert.deepEqual((await err({ids: [1, 999999], dest: "/tmp/x"})).ids, [999999]);
    assert.equal((await err({ids: [1], dest: "/root/x"})).error, "fs_denied");
    assert.equal((await err({ids: [1], dest: "/media/mock/ARCHIVE/out"})).error, "fs_denied");
    // API.md 6.6: an untidy dest is cleaned (the result carries the cleaned path); a repeated id is exported once.
    const tidy = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids: [1, 2, 1], dest: "/tmp//tidy/./x/../"})).body.job_id);
    assert.equal(tidy.job.result.dest, "/tmp/tidy");
    assert.equal(tidy.job.progress.total, 2);
    // A file in the way: export once, then use one of its output files as a folder.
    const done = await waitJob(mock, (await call(mock, "POST", "/api/export", {ids: [1], dest: "/tmp/file"})).body.job_id);
    if (done.job.result.exported) assert.equal((await err({ids: [1], dest: `/tmp/file/${done.job.result.files[0]}/sub`})).error, "fs_not_dir");
  } finally {
    mock.control.dispose();
  }
});

test("GPU preference is JPEG-only and results show actual use", () => {
  const t = {scope: "ids", ids: [1]};
  const s = M.normaliseSettings({gpu: false, reencode: true, dest: "/out"});
  assert.equal(M.buildRequest(t, s).gpu, false);
  assert.equal(M.buildRequest(t, s).reencode, true);
  assert.equal("gpu" in M.buildRequest(t, {...s, format: "tiff8"}), false);
  assert.equal(M.performanceLine({}), "");
  const r = {elapsed_ms: 439, exported: 1, gpu_requested: true};
  assert.equal(M.performanceLine(r), "439 ms · 1 CPU-only · GPU not used");
  assert.equal(M.performanceLine({...r, copied: 1}), "439 ms · 1 copied without rendering");
  assert.equal(M.performanceLine({...r, elapsed_ms: 2030, exported: 3, gpu_accelerated: 2}), "2.03 s · 2 GPU-assisted · 1 CPU-only");
});
