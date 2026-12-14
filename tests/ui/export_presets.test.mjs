// tests/ui/export_presets.test.mjs - unit tests for Lightroom-like export naming, saved export
// presets helpers, ask-destination no-cache behavior, and mock /api/export/presets + naming API.
// Run: node --test tests/ui/export_presets.test.mjs
import {test} from "node:test";
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const M = await import(join(STATIC, "modules", "export", "model.js"));
const N = await import(join(STATIC, "modules", "export", "naming.js"));
const P = await import(join(STATIC, "modules", "export", "presets.js"));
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

test("naming tokens render original, custom text, date, compact date and padded sequence with preview", () => {
  const naming = {template: "{date}_{custom}_{original}_{seq}", custom_text: "Kyoto", seq_start: 7, seq_pad: 4};
  const samples = [
    {name: "L1000001.DNG", captured_at: "2026-10-14T09:10:11"},
    {name: "L1000002.DNG", captured_at: "", imported_at: "2026-10-20T12:00:00Z"},
  ];
  const pv = N.previewFilenames(naming, samples, ".jpg");
  assert.equal(pv.error, null);
  assert.deepEqual(pv.names, ["2026-10-14_Kyoto_L1000001_0007.jpg", "2026-10-20_Kyoto_L1000002_0008.jpg"]);

  const compact = N.renderFilename({template: "{date:YYYYMMDD}-{seq:2}", custom_text: "", seq_start: 1, seq_pad: 5}, samples[0], 3, ".tif");
  assert.deepEqual(compact, {name: "20261014-03.tif", error: null});

  const undated = N.renderFilename({template: "{date}_{seq}", seq_pad: 3}, {name: "A.DNG", captured_at: "", imported_at: ""}, 1, ".jpg");
  assert.deepEqual(undated, {name: "undated_001.jpg", error: null});

  assert.equal(N.isDefaultNaming(null), true);
  assert.equal(N.isDefaultNaming({template: ""}), true);
  assert.equal(N.isDefaultNaming({template: "{original}"}), true);
  assert.equal(N.isDefaultNaming({template: "{date}_{original}"}), false);

  assert.deepEqual(N.insertToken("{date}", "{seq}", 6, 6), {value: "{date}{seq}", caret: 11});
  assert.deepEqual(N.insertToken("{date}", "{seq}"), {value: "{date}_{seq}", caret: 12});
});

test("naming validation rejects traversal, separators, hidden names, unknown tokens and bad ranges", () => {
  assert.ok(N.validateNaming({template: "../evil"}).naming);
  assert.ok(N.validateNaming({template: "sub/{original}"}).naming);
  assert.ok(N.validateNaming({template: "a\\b"}).naming);
  assert.ok(N.validateNaming({template: ".."}).naming);
  assert.ok(N.validateNaming({template: ".{original}"}).naming);
  assert.ok(N.validateNaming({template: "{unknown}"}).naming);
  assert.ok(N.validateNaming({template: "{date"}).naming);
  assert.ok(N.validateNaming({template: "a}"}).naming);
  assert.ok(N.validateNaming({template: "{custom}_{seq}", custom_text: "../bad"}).custom_text);
  assert.ok(N.validateNaming({template: "{custom}", custom_text: ""}).custom_text);
  assert.ok(N.validateNaming({template: "{seq}", seq_start: 0}).seq_start);
  assert.ok(N.validateNaming({template: "{seq}", seq_pad: 7}).seq_pad);
  assert.deepEqual(N.validateNaming({template: "{date}_{custom}_{seq}", custom_text: "Trip", seq_start: 1, seq_pad: 3}), {});
});

test("preset helpers never persist photo IDs or destination when ask_dest is true", () => {
  const form = {
    ...M.DEFAULTS,
    ask_dest: true,
    dest: "/tmp/should-not-save",
    format: "jpeg",
    quality: 80,
    subsampling: "444",
    size: "long_edge",
    long_edge: 2048,
    sharpen: "print",
    metadata: "no_gps",
    on_conflict: "skip",
    naming: {template: "{date}_{custom}_{seq}", custom_text: "Client", seq_start: 2, seq_pad: 4},
    ids: [1, 2, 3],
    filter: "rating=ge:4",
  };
  const payload = P.formSettingsToPresetPayload("  Client Web  ", form);
  assert.equal(payload.name, "Client Web");
  assert.equal(payload.ask_dest, true);
  assert.equal(payload.dest, "");
  assert.equal("ids" in payload, false);
  assert.equal("filter" in payload, false);
  assert.equal(payload.long_edge, 2048);
  assert.deepEqual(payload.naming, {template: "{date}_{custom}_{seq}", custom_text: "Client", seq_start: 2, seq_pad: 4});

  // Normalising settings with ask_dest clears dest.
  const norm = M.normaliseSettings({ask_dest: true, dest: "/tmp/cached"});
  assert.equal(norm.ask_dest, true);
  assert.equal(norm.dest, "");
  // Validation skips dest requirement when ask_dest is true.
  assert.deepEqual(M.validate(norm), {});

  // Converting ask_dest preset to export request requires a freshly picked destination.
  const preset = {id: 5, ...payload};
  assert.equal(P.presetToExportRequest(preset, [10, 20]), null);
  const req = P.presetToExportRequest(preset, [10, 20, 10], {dest: "/tmp/picked"});
  assert.deepEqual(req.ids, [10, 20]);
  assert.equal(req.dest, "/tmp/picked");
  assert.deepEqual(req.naming, payload.naming);

  // Default naming is omitted from POST /api/export to preserve legacy behavior.
  const plainPreset = {id: 6, ...P.formSettingsToPresetPayload("Plain", {...M.DEFAULTS, ask_dest: false, dest: "/tmp/plain"})};
  const plainReq = P.presetToExportRequest(plainPreset, [1]);
  assert.equal("naming" in plainReq, false);
  assert.equal(plainReq.dest, "/tmp/plain");
});

test("mock /api/export/presets CRUD and templated export job", async () => {
  const mock = await createMock({assets: 120, speed: 50, seed: 7});
  try {
    assert.deepEqual((await call(mock, "GET", "/api/export/presets")).body, {presets: []});
    const saved = await call(mock, "POST", "/api/export/presets", {
      name: "Web Ask",
      ask_dest: true,
      dest: "/tmp/ignored",
      format: "jpeg",
      quality: 80,
      naming: {template: "{date}_{custom}_{seq}", custom_text: "Show", seq_start: 1, seq_pad: 3},
    });
    assert.equal(saved.status, 200);
    assert.equal(saved.body.preset.dest, "");
    assert.equal(saved.body.preset.ask_dest, true);

    // Reject unknown photo ids field.
    const badIds = await call(mock, "POST", "/api/export/presets", {name: "Bad", ask_dest: true, ids: [1]});
    assert.equal(badIds.status, 400);

    // Duplicate name conflict.
    const dup = await call(mock, "POST", "/api/export/presets", {name: "web ask", ask_dest: true});
    assert.equal(dup.status, 409);

    // Export using the preset's naming into a fresh folder.
    const lib = mock.control.state.lib;
    const ids = [];
    for (let i = 0; i < lib.n && ids.length < 3; i++) if (lib.developOf(i).ok) ids.push(i + 1);
    const req = P.presetToExportRequest(saved.body.preset, ids, {dest: "/home/mock/Pictures/preset-out"});
    const exp = await call(mock, "POST", "/api/export", req);
    assert.equal(exp.status, 202);
    const {job} = await waitJob(mock, exp.body.job_id);
    assert.equal(job.state, "done");
    assert.equal(job.result.exported, 3);
    assert.match(job.result.files[0], /^\d{4}-\d{2}-\d{2}_Show_001\.jpg$/);
    assert.match(job.result.files[1], /^\d{4}-\d{2}-\d{2}_Show_002\.jpg$/);
    assert.match(job.result.files[2], /^\d{4}-\d{2}-\d{2}_Show_003\.jpg$/);

    // Delete preset.
    const del = await call(mock, "DELETE", `/api/export/presets/${saved.body.preset.id}`);
    assert.equal(del.status, 200);
    assert.deepEqual((await call(mock, "GET", "/api/export/presets")).body, {presets: []});
  } finally {
    mock.control.dispose();
  }
});
