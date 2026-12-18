// tests/ui/develop.test.mjs - the pure logic of the Develop module (WP-D3) under Node:
//   - the parameter table of modules/develop/schema.js against docs/PARAMS.md (section 1 document,
//     section 2 table, section 3 white-balance presets, section 4 bands) and API.md 6.5 groups;
//   - canonical form and normalisation, cross-checked with the mock's implementation;
//   - tone-curve maths, view and crop geometry (cross-checked with the mock renderer's mapping,
//     which follows PIPELINE.md 6), history, the latest-wins scheduler and the saver.
// Run: node --test tests/ui/
import {test} from "node:test";
import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const DEV = join(STATIC, "modules", "develop");
const S = await import(join(DEV, "schema.js"));
const C = await import(join(DEV, "curve.js"));
const G = await import(join(DEV, "geometry.js"));
const {createHistory} = await import(join(DEV, "history.js"));
const {createLatestWins} = await import(join(DEV, "scheduler.js"));
const {createSaver} = await import(join(DEV, "saver.js"));
const {createStripSelection, createThumbSlot, createStripLoader, createPreviewPreloader} = await import(join(DEV, "filmstrip.js"));
const H = await import(join(DEV, "histogram.js"));
const {createImageScheduler} = await import(join(STATIC, "lib", "img-scheduler.js"));
const MP = await import(join(STATIC, "mock", "params.js"));
const MR = await import(join(STATIC, "mock", "render.js"));
const paramsDoc = readFileSync(join(here, "..", "..", "docs", "PARAMS.md"), "utf8");
const apiDoc = readFileSync(join(here, "..", "..", "docs", "API.md"), "utf8");

// A small deterministic PRNG for the property checks.
function rng(seed = 1) {
  let s = seed >>> 0;
  return () => { s = (s * 1664525 + 1013904223) >>> 0; return s / 4294967296; };
}

// ---- the table against PARAMS.md --------------------------------------------------------------

const PRESENCE_KEYS = ["texture", "clarity", "dehaze"];

test("GENERIC_DEFAULTS is the document of PARAMS.md section 1, key order included", () => {
  const m = /## 1\. The document[\s\S]*?```json\n([\s\S]*?)```/.exec(paramsDoc);
  assert.ok(m, "PARAMS.md section 1 JSON not found");
  const doc = JSON.parse(m[1]);
  assert.deepEqual(S.GENERIC_DEFAULTS, doc);
  assert.deepEqual(Object.keys(S.GENERIC_DEFAULTS), Object.keys(doc));
  assert.deepEqual(S.GENERIC_DEFAULTS, MP.DEFAULTS, "mock defaults differ");
  assert.deepEqual(Object.keys(S.GENERIC_DEFAULTS), Object.keys(MP.DEFAULTS), "mock defaults key order differs");
  const keys = Object.keys(S.GENERIC_DEFAULTS);
  const curveIdx = keys.indexOf("curve");
  assert.deepEqual(keys.slice(curveIdx + 1, curveIdx + 5), ["texture", "clarity", "dehaze", "vibrance"]);
});

// Parses markdown table rows from a section: [keys…], type-and-range text, default text, meaning.
function parseMarkdownTable(sec) {
  const rows = [];
  for (const line of sec.split("\n")) {
    if (!line.startsWith("| `")) continue;
    const cells = line.split("|").slice(1, -1).map((c) => c.trim());
    const keys = [...cells[0].matchAll(/`([^`]+)`/g)].map((x) => x[1]);
    rows.push({keys, range: cells[1], def: cells[2], meaning: cells[3] || ""});
  }
  return rows;
}
function tableRows() {
  const sec = /## 2\. Fields([\s\S]*?)\n### 2\.1\b/.exec(paramsDoc)[1];
  return parseMarkdownTable(sec);
}
function layerTableRows() {
  const sec = /### 2\.1 Brush layers[^\n]*([\s\S]*?)\n\*\*Curves\.\*\*/.exec(paramsDoc)[1];
  return parseMarkdownTable(sec);
}
const num = (s) => Number(s.replace(/−/g, "-"));

test("every field of the PARAMS.md table is in the schema with its range and default", () => {
  const rows = tableRows();
  assert.ok(rows.length >= 25, `only ${rows.length} rows parsed`);
  const seen = new Set();
  for (const r of rows) {
    for (const key of r.keys) {
      if (key === "layers") {
        // Optional photo-local nested brush layers (section 2.1): omitted from GENERIC_DEFAULTS and GROUPS.
        const lim = /0[–-](\d+)/.exec(r.range);
        assert.ok(lim, `layers: no count limit in "${r.range}"`);
        assert.equal(Number(lim[1]), S.LAYER_LIMITS.maxLayers, "layers maxLayers");
        assert.match(r.def, /\[\]/);
        assert.equal("layers" in S.GENERIC_DEFAULTS, false, "layers omitted from GENERIC_DEFAULTS");
        assert.equal(S.groupOfTop("layers"), null, "layers belongs to no paste/preset group");
        seen.add(key);
        continue;
      }
      const p = S.PARAM[key];
      assert.ok(p, `schema lacks ${key}`);
      seen.add(key);
      const range = /(−?-?[\d.]+) to (−?-?[\d.]+)/.exec(r.range);
      if (p.type === "number" || p.type === "bands") {
        assert.ok(range, `${key}: no range in "${r.range}"`);
        assert.equal(p.min, num(range[1]), `${key} min`);
        assert.equal(p.max, num(range[2]), `${key} max`);
      }
      if (p.type === "bands") {
        assert.match(r.range, /exactly 8/);
        assert.equal(p.length, 8);
        assert.equal(r.def, "all 0");
        assert.deepEqual(p.def, [0, 0, 0, 0, 0, 0, 0, 0]);
        continue;
      }
      if (p.type === "enum") {
        const listed = [...r.range.matchAll(/"([^"]+)"/g)].map((x) => x[1]);
        const values = listed.length ? listed : r.range.split(/,| or /).map((x) => num(x.trim())).filter((x) => Number.isFinite(x));
        assert.deepEqual(values, p.values, `${key} values`);
      }
      if (p.type === "bool") assert.match(r.range, /boolean/);
      if (p.type === "curve") {
        assert.match(r.range, /curve/);
        assert.equal(r.def === "identity" ? JSON.stringify([[0, 0], [1, 1]]) : r.def === "`null`" ? "null" : r.def, JSON.stringify(p.def));
        continue;
      }
      const def = r.def.replace(/`/g, "");
      const want = def === "true" ? true : def === "false" ? false : /^"/.test(def) ? JSON.parse(def) : num(def);
      assert.deepEqual(p.def, want, `${key} default`);
    }
  }
  assert.ok(seen.has("layers"), "section 2 table must document layers");
  for (const p of S.PARAMS) assert.ok(seen.has(p.key), `schema has ${p.key}, PARAMS.md does not`);
});

test("PARAMS.md section 2.1 brush layers schema matches schema.js and mock/params.js", () => {
  const sec21 = /### 2\.1 Brush layers[^\n]*([\s\S]*?)\n\*\*Curves\.\*\*/.exec(paramsDoc)[1];
  const rows = layerTableRows();
  const byKey = new Map(rows.flatMap((r) => r.keys.map((k) => [k, r])));

  // Exact layer and stroke key lists in canonical order.
  const layerKeys = [...byKey.keys()].filter((k) => !k.startsWith("strokes[]."));
  const strokeKeys = [...byKey.keys()].filter((k) => k.startsWith("strokes[].")).map((k) => k.slice("strokes[].".length));
  assert.deepEqual(layerKeys, S.LAYER_KEYS, "layer keys");
  assert.deepEqual(strokeKeys, S.STROKE_KEYS, "stroke keys");

  // Name UTF-8 byte range and default.
  const nameLim = /1[–-](\d+) bytes/.exec(byKey.get("name").range);
  assert.ok(nameLim, `name range: ${byKey.get("name").range}`);
  assert.equal(Number(nameLim[1]), S.LAYER_LIMITS.maxNameBytes, "maxNameBytes");
  assert.equal(S.fullLayer({}, 0).name, "Layer 1");
  assert.equal(S.fullLayer({}, 2).name, "Layer 3");

  // Visible, strokes, erase defaults.
  assert.match(byKey.get("visible").range, /boolean/);
  assert.equal(byKey.get("visible").def, "`true`");
  assert.equal(S.fullLayer({}).visible, true);
  assert.equal(byKey.get("strokes").def, "`[]`");
  assert.deepEqual(S.fullLayer({}).strokes, []);
  assert.match(byKey.get("strokes[].erase").range, /boolean/);
  assert.equal(byKey.get("strokes[].erase").def, "`false`");

  // Stroke size and feather ranges and defaults.
  const sizeRange = /(−?-?[\d.]+) to (−?-?[\d.]+)/.exec(byKey.get("strokes[].size").range);
  assert.ok(sizeRange);
  assert.equal(S.LAYER_LIMITS.minSize, num(sizeRange[1]));
  assert.equal(S.LAYER_LIMITS.maxSize, num(sizeRange[2]));
  assert.equal(S.fullLayer({strokes: [{points: [[0.5, 0.5]]}]}).strokes[0].size, num(byKey.get("strokes[].size").def.replace(/`/g, "")));

  const featherRange = /(−?-?[\d.]+) to (−?-?[\d.]+)/.exec(byKey.get("strokes[].feather").range);
  assert.ok(featherRange);
  assert.equal(S.LAYER_LIMITS.minFeather, num(featherRange[1]));
  assert.equal(S.LAYER_LIMITS.maxFeather, num(featherRange[2]));
  assert.equal(S.fullLayer({strokes: [{points: [[0.5, 0.5]]}]}).strokes[0].feather, num(byKey.get("strokes[].feather").def.replace(/`/g, "")));

  // Local adjustments subset: allowed keys match LAYER_ADJ_KEYS and exclude global-only keys.
  const adjMeaning = byKey.get("adjustments").meaning;
  const localListed = [.../\):\s*([^—]+)/.exec(adjMeaning)[1].matchAll(/`(\w+)`/g)].map((m) => m[1]);
  assert.deepEqual(localListed, S.LAYER_ADJ_KEYS, "local adjustment keys");
  const forbiddenListed = [.../\(no ([^)]+)\)/.exec(adjMeaning)[1].matchAll(/`(\w+)`/g)].map((m) => m[1]);
  for (const k of forbiddenListed) assert.equal(S.isLocalParamKey(k), false, `${k} must not be local`);

  // Document-wide limits in prose match LAYER_LIMITS.
  assert.equal(Number(/at most \*\*(\d+)\*\* layers/.exec(sec21)[1]), S.LAYER_LIMITS.maxLayers);
  assert.equal(Number(/at most \*\*(\d+)\*\* strokes/.exec(sec21)[1]), S.LAYER_LIMITS.maxStrokes);
  assert.equal(Number(/and \*\*(\d+)\*\* points/.exec(sec21)[1]), S.LAYER_LIMITS.maxPoints);

  // Section 2.1 example layer parses cleanly and round-trips identically through schema.js and mock/params.js.
  const ex = /```json\n([\s\S]*?)```/.exec(sec21);
  assert.ok(ex, "section 2.1 example JSON not found");
  const exampleDoc = {v: 1, layers: [JSON.parse(ex[1])]};
  assert.equal(S.check(exampleDoc), null);
  assert.deepEqual(S.canonical(S.fullParams(exampleDoc)), exampleDoc);
  assert.deepEqual(MP.normalise(exampleDoc), exampleDoc);
});

test("white-balance presets and HSL bands follow PARAMS.md sections 3 and 4", () => {
  const sec3 = /## 3\. White balance([\s\S]*?)\n## 4\./.exec(paramsDoc)[1];
  for (const m of sec3.matchAll(/\| `(\w+)` \| (\d+) K, tint ([+-]?\d+) \|/g)) {
    assert.deepEqual(S.WB_PRESETS[m[1]], [Number(m[2]), Number(m[3])], m[1]);
  }
  assert.equal(Object.keys(S.WB_PRESETS).length, 6);
  const modes = [...(/`wb\.mode` \| ([^|]+)\|/.exec(paramsDoc)[1].matchAll(/"(\w+)"/g))].map((m) => m[1]);
  assert.deepEqual(S.WB_MODES, modes);
  const sec4 = /## 4\. HSL bands([\s\S]*?)\n## 5\./.exec(paramsDoc)[1];
  const bands = [...sec4.matchAll(/\| (\d) \| (\w+) \| `(#[0-9A-F]{6})` \|/g)];
  assert.deepEqual(bands.map((b) => b[2]), S.HSL_BANDS);
  assert.deepEqual(bands.map((b) => b[3].toLowerCase()), S.HSL_SWATCH);
});

test("parameter groups are those of API.md 6.5 and cover every top-level key once", () => {
  const sec = /### 6\.5 Paste, sync and presets([\s\S]*?)\*\*POST/.exec(apiDoc)[1];
  const groups = {};
  for (const m of sec.matchAll(/\| `(\w+)` \| ([^|]+) \|/g)) groups[m[1]] = [...m[2].matchAll(/`(\w+)`/g)].map((x) => x[1]);
  assert.deepEqual(S.GROUPS, groups);
  assert.deepEqual(Object.keys(S.GROUPS), Object.keys(groups));
  assert.deepEqual(S.GROUPS, MP.GROUPS);
  assert.deepEqual(Object.keys(S.GROUPS), Object.keys(MP.GROUPS));
  assert.deepEqual(S.GROUPS.presence, ["texture", "clarity", "dehaze"]);
  assert.deepEqual(S.GROUPS.color, ["vibrance", "saturation"]);
  for (const g of S.GROUP_NAMES) assert.ok(typeof S.GROUP_LABELS[g] === "string" && S.GROUP_LABELS[g].length > 0, `label for ${g}`);
  const tops = Object.keys(S.GENERIC_DEFAULTS).filter((k) => k !== "v");
  assert.deepEqual(Object.values(S.GROUPS).flat().sort(), tops.sort());
});

test("Presence sliders: Texture, Clarity, Dehaze sit in order before Vibrance with -100..100 step 1 and signed formatting", () => {
  const presenceRows = S.PARAMS.filter((p) => p.panel === "basic" && p.section === "Presence");
  assert.deepEqual(presenceRows.map((p) => p.key), ["texture", "clarity", "dehaze", "vibrance", "saturation"]);
  assert.deepEqual(presenceRows.map((p) => p.label), ["Texture", "Clarity", "Dehaze", "Vibrance", "Saturation"]);
  for (const key of PRESENCE_KEYS) {
    const row = S.PARAM[key];
    assert.equal(row.control, "slider");
    assert.equal(row.min, -100);
    assert.equal(row.max, 100);
    assert.equal(row.step, 1);
    assert.equal(row.nudge, 1);
    assert.equal(row.def, 0);
    assert.equal(row.fmt(0), "0");
    assert.equal(row.fmt(25), "+25");
    assert.equal(row.fmt(-15), "-15");
    assert.equal(S.isLocalParamKey(key), true);
    assert.equal(S.groupOf(key), "presence");
  }
  assert.equal(S.groupOf("vibrance"), "color");
  assert.equal(S.groupOf("saturation"), "color");
});

test("presence and color groups copy, pick, canonicalise and validate independently", () => {
  const src = S.fullParams({texture: 35, clarity: -20, dehaze: 45, vibrance: 18, saturation: -12});
  const dst = S.fullParams({texture: -10, clarity: 5, dehaze: -5, vibrance: -30, saturation: 40});
  const canon = S.canonical(src);
  assert.deepEqual(Object.keys(canon), ["v", "texture", "clarity", "dehaze", "vibrance", "saturation"]);
  assert.deepEqual(canon, MP.normalise(canon));
  assert.deepEqual(S.canonical(S.fullParams({texture: 0, clarity: 0, dehaze: 0})), {v: 1});
  assert.deepEqual(MP.normalise({v: 1, texture: 0, clarity: 0, dehaze: 0}), {v: 1});

  const onlyPresence = S.pasteGroups(dst, src, ["presence"]);
  assert.equal(onlyPresence.texture, 35);
  assert.equal(onlyPresence.clarity, -20);
  assert.equal(onlyPresence.dehaze, 45);
  assert.equal(onlyPresence.vibrance, -30, "presence group must not overwrite color.vibrance");
  assert.equal(onlyPresence.saturation, 40, "presence group must not overwrite color.saturation");

  const onlyColor = S.pasteGroups(dst, src, ["color"]);
  assert.equal(onlyColor.texture, -10, "color group must not overwrite presence.texture");
  assert.equal(onlyColor.clarity, 5, "color group must not overwrite presence.clarity");
  assert.equal(onlyColor.dehaze, -5, "color group must not overwrite presence.dehaze");
  assert.equal(onlyColor.vibrance, 18);
  assert.equal(onlyColor.saturation, -12);

  assert.deepEqual(Object.keys(S.pickGroups(src, ["presence"])), ["v", "texture", "clarity", "dehaze"]);
  assert.deepEqual(Object.keys(S.pickGroups(src, ["color"])), ["v", "vibrance", "saturation"]);
  assert.deepEqual(S.changedGroups(S.fullParams({clarity: 15}), S.genericDefaults()), ["presence"]);
  assert.deepEqual(S.changedGroups(S.fullParams({vibrance: 15}), S.genericDefaults()), ["color"]);

  for (const key of PRESENCE_KEYS) {
    assert.equal(S.check({...S.genericDefaults(), [key]: 101}).field, key);
    assert.equal(S.check({...S.genericDefaults(), [key]: -101}).field, key);
    assert.throws(() => MP.parseParams({v: 1, [key]: 101}), (e) => e.code === "bad_params" && e.extra?.field === key);
    assert.throws(() => MP.parseParams({v: 1, [key]: -101}), (e) => e.code === "bad_params" && e.extra?.field === key);
  }
});

test("mock renderer: global texture, clarity, dehaze and hsl produce representative non-no-op output and exact zero identity", () => {
  const W = 400;
  const H = 300;
  const base = MR.buildBase(W, H, 0);
  const view = {x: 0, y: 0, w: 1, h: 1, out_w: 120, out_h: 90, flags: []};
  const plain = MR.renderFrame(S.genericDefaults(), {W, H, view, base});
  const zeros = MR.renderFrame(S.fullParams({texture: 0, clarity: 0, dehaze: 0}), {W, H, view, base});
  assert.deepEqual(zeros, plain, "zero presence params are bit-identical to defaults");

  const diffMean = (a, b) => {
    let sum = 0;
    for (let i = 0; i < a.length; i += 4) sum += Math.abs(a[i] - b[i]) + Math.abs(a[i + 1] - b[i + 1]) + Math.abs(a[i + 2] - b[i + 2]);
    return sum / (a.length / 4 * 3);
  };
  const meanLuma = (buf) => {
    let sum = 0;
    for (let i = 0; i < buf.length; i += 4) sum += 0.2126 * buf[i] + 0.7152 * buf[i + 1] + 0.0722 * buf[i + 2];
    return sum / (buf.length / 4);
  };

  const texPos = MR.renderFrame(S.fullParams({texture: 80}), {W, H, view, base});
  const texNeg = MR.renderFrame(S.fullParams({texture: -80}), {W, H, view, base});
  const clrPos = MR.renderFrame(S.fullParams({clarity: 80}), {W, H, view, base});
  const clrNeg = MR.renderFrame(S.fullParams({clarity: -80}), {W, H, view, base});
  const dhPos = MR.renderFrame(S.fullParams({dehaze: 80}), {W, H, view, base});
  const dhNeg = MR.renderFrame(S.fullParams({dehaze: -80}), {W, H, view, base});
  const hslBlue = MR.renderFrame(S.fullParams({hsl: {h: [0, 0, 0, 0, 0, 60, 0, 0], s: [0, 0, 0, 0, 0, 50, 0, 0], l: [0, 0, 0, 0, 0, -40, 0, 0]}}), {W, H, view, base});

  assert.ok(diffMean(texPos, plain) > 0.3, "positive texture changes pixels");
  assert.ok(diffMean(texNeg, plain) > 0.3, "negative texture changes pixels");
  assert.ok(diffMean(texPos, texNeg) > 0.6, "positive and negative texture differ");
  assert.ok(diffMean(clrPos, plain) > 1.0, "positive clarity changes pixels");
  assert.ok(diffMean(clrNeg, plain) > 1.0, "negative clarity changes pixels");
  assert.ok(diffMean(clrPos, texPos) > 0.5, "clarity and texture act at distinct scales");
  assert.ok(diffMean(dhPos, plain) > 5.0, "positive dehaze changes pixels");
  assert.ok(diffMean(dhNeg, plain) > 5.0, "negative dehaze changes pixels");
  assert.ok(meanLuma(dhPos) < meanLuma(plain) && meanLuma(dhNeg) > meanLuma(plain), "dehaze + deepens haze, - lifts haze veil");
  assert.ok(diffMean(hslBlue, plain) > 1.0, "global HSL changes pixels in mock render");
});

test("every numeric field with a slider has a label, step, nudge and format; panels cover every control", () => {
  for (const p of S.PARAMS) {
    if (p.control === "slider" || p.control === "bands") {
      assert.ok(p.label && p.step > 0 && p.nudge > 0 && typeof p.fmt === "function", p.key);
      assert.ok(p.def >= p.min || Array.isArray(p.def), p.key);
    }
    if (p.control) assert.ok(S.PANELS.some((x) => x.id === p.panel), `${p.key}: unknown panel ${p.panel}`);
  }
});

// ---- documents ----------------------------------------------------------------------------------

test("canonical form: the examples of PARAMS.md 3 and 5", () => {
  assert.deepEqual(S.canonical(S.fullParams({wb: {mode: "daylight", temp: 7000}})), {v: 1, wb: {mode: "daylight", temp: 5500, tint: 0}});
  assert.deepEqual(S.canonical(S.fullParams({wb: {temp: 7000}})), {v: 1});
  assert.deepEqual(S.canonical(S.genericDefaults()), {v: 1});
  assert.deepEqual(S.canonical(S.fullParams({curve: {rgb: [[0, 0], [1, 1]]}})), {v: 1});
  assert.deepEqual(S.canonical(S.fullParams({lens: {ca: false}})), {v: 1, lens: {distortion: true, vignette: true, ca: false}});
  assert.deepEqual(S.canonical(S.fullParams({exposure: 0.1 + 0.2})), {v: 1, exposure: 0.3});
  assert.equal(S.canonicalJSON(S.fullParams({contrast: 10, exposure: 1})), '{"v":1,"exposure":1,"contrast":10}');
});

test("canonical form equals the mock's (and therefore the server's contract) on random documents", () => {
  const r = rng(7);
  const pick = (a) => a[Math.floor(r() * a.length)];
  for (let n = 0; n < 400; n++) {
    const p = S.genericDefaults();
    for (const row of S.PARAMS) {
      if (r() < 0.6) continue;
      if (row.type === "number") S.setPath(p, row.key, row.min + r() * (row.max - row.min));
      else if (row.type === "bands") S.setPath(p, row.key, Array.from({length: 8}, () => Math.round(-100 + 200 * r())));
      else if (row.type === "enum") S.setPath(p, row.key, pick(row.values));
      else if (row.type === "bool") S.setPath(p, row.key, r() < 0.5);
      else if (row.type === "curve") S.setPath(p, row.key, r() < 0.3 ? (row.nullable ? null : [[0, 0], [1, 1]]) : [[0, r() * 0.2], [0.5, r()], [1, 0.8 + r() * 0.2]]);
    }
    p.crop.w = Math.min(p.crop.w, 1 - p.crop.x);
    p.crop.h = Math.min(p.crop.h, 1 - p.crop.y);
    if (p.crop.w < 0.01) { p.crop.x = 0; p.crop.w = 0.5; }
    if (p.crop.h < 0.01) { p.crop.y = 0; p.crop.h = 0.5; }
    assert.equal(S.check(p), null, JSON.stringify(S.check(p)));
    const mine = S.canonical(p);
    const theirs = MP.normalise(mine);
    assert.deepEqual(mine, theirs, `doc ${n}`);
    assert.deepEqual(S.canonical(S.fullParams(mine)), mine, "parse(canonical(p)) == p");
  }
});

test("pasteGroups copies whole groups and keeps the rest, as the mock's paste does", () => {
  const a = S.fullParams({exposure: 1, contrast: 20, wb: {mode: "custom", temp: 4000, tint: 5}, crop: {x: 0.1, y: 0.1, w: 0.5, h: 0.5, angle: 2}});
  const b = S.fullParams({exposure: -1, saturation: 30, wb: {mode: "cloudy"}});
  const out = S.pasteGroups(a, b, ["tone", "wb"]);
  assert.equal(out.exposure, -1);
  assert.equal(out.contrast, 0, "a group is copied whole: contrast takes the source's (default) value");
  assert.deepEqual(out.wb, {mode: "cloudy", temp: 5500, tint: 0});
  assert.deepEqual(out.crop, a.crop);
  assert.equal(out.saturation, 0);
  assert.deepEqual(S.canonical(out), MP.canonicalParams(MP.pasteGroups(MP.parseParams(S.canonical(a)), MP.parseParams(S.canonical(b)), ["tone", "wb"])));
  assert.deepEqual(S.changedGroups(a, S.genericDefaults()).sort(), ["crop", "tone", "wb"]);
  assert.deepEqual(Object.keys(S.pickGroups(a, ["color"])), ["v", "vibrance", "saturation"]);
});

test("check() rejects what the server rejects", () => {
  const p = S.genericDefaults();
  assert.equal(S.check(p), null);
  assert.equal(S.check({...p, exposure: 5.5}).field, "exposure");
  assert.equal(S.check({...p, nope: 1}).field, "nope");
  assert.equal(S.check({...p, crop: {x: 0.6, y: 0, w: 0.5, h: 1, angle: 0}}).field, "crop.w");
  assert.equal(S.check({...p, curve: {rgb: [[0, 0], [0, 1]], r: null, g: null, b: null}}).field, "curve.rgb[1]");
  assert.equal(S.check({...p, rotate: 45}).field, "rotate");
  assert.equal(S.check({...p, hsl: {...p.hsl, s: [0, 0, 0, 101, 0, 0, 0, 0]}}).field, "hsl.s[3]");
});

test("white balance values per mode and the mired temperature scale", () => {
  const asShot = {temp: 5150, tint: 6};
  assert.deepEqual(S.wbValues({mode: "as_shot", temp: 5500, tint: 0}, asShot), asShot);
  assert.deepEqual(S.wbValues({mode: "tungsten", temp: 5500, tint: 0}, asShot), {temp: 2850, tint: 0});
  assert.deepEqual(S.wbValues({mode: "custom", temp: 4100, tint: -3}, asShot), {temp: 4100, tint: -3});
  assert.equal(Math.round(S.posToTemp(0)), 2000);
  assert.equal(Math.round(S.posToTemp(1)), 50000);
  for (const k of [2000, 3200, 5500, 9000, 50000]) assert.ok(Math.abs(S.posToTemp(S.tempToPos(k)) - k) < 1e-6);
  const b = S.beforeParams(S.fullParams({exposure: 2, crop: {x: 0.2, y: 0, w: 0.5, h: 1, angle: 0}, rotate: 90}), S.genericDefaults());
  assert.equal(b.exposure, 0);
  assert.equal(b.rotate, 90);
  assert.equal(b.crop.x, 0.2);
});

// ---- curves -------------------------------------------------------------------------------------

test("curve interpolation passes through the points, is monotone and flat outside", () => {
  const pts = [[0.1, 0.05], [0.3, 0.2], [0.5, 0.6], [0.8, 0.85], [0.95, 1]];
  const f = C.interpolator(pts);
  for (const [x, y] of pts) assert.ok(Math.abs(f(x) - y) < 1e-9);
  assert.equal(f(0), 0.05);
  assert.equal(f(1), 1);
  let last = -1;
  for (let i = 0; i <= 1000; i++) { const y = f(i / 1000); assert.ok(y >= last - 1e-12, `not monotone at ${i}`); last = y; }
  const id = C.interpolator(null);
  assert.equal(id(0.37), 0.37);
  const s = C.sample([[0, 0], [1, 1]], 5);
  assert.deepEqual([...s].map((v) => Math.round(v * 100) / 100), [0, 0.25, 0.5, 0.75, 1]);
  // No overshoot on a steep step.
  const g = C.interpolator([[0, 0], [0.45, 0.02], [0.55, 0.98], [1, 1]]);
  for (let i = 0; i <= 100; i++) { const y = g(i / 100); assert.ok(y >= 0 && y <= 1); }
});

test("curve edits keep 2..16 points, strictly increasing x, both in 0..1", () => {
  let pts = [[0, 0], [1, 1]];
  const r = rng(3);
  for (let i = 0; i < 60; i++) {
    const ins = C.insertPoint(pts, r(), r());
    if (ins) pts = ins.points;
    if (pts.length > 2 && r() < 0.3) pts = C.removePoint(pts, Math.floor(r() * pts.length));
    if (pts.length > 2) { const k = Math.floor(r() * pts.length); pts = C.movePoint(pts, k, r() * 1.4 - 0.2, r() * 1.4 - 0.2); }
    assert.ok(pts.length >= 2 && pts.length <= 16);
    for (let k = 0; k < pts.length; k++) {
      assert.ok(pts[k][0] >= 0 && pts[k][0] <= 1 && pts[k][1] >= 0 && pts[k][1] <= 1);
      if (k) assert.ok(pts[k][0] > pts[k - 1][0], "x must increase");
    }
    assert.equal(S.check({...S.genericDefaults(), curve: {rgb: pts, r: null, g: null, b: null}}), null);
  }
  let full = [[0, 0], [1, 1]];
  for (let i = 1; i < 30; i++) { const ins = C.insertPoint(full, i / 30, 0.5); if (ins) full = ins.points; }
  assert.equal(full.length, 16);
  assert.equal(C.insertPoint(full, 0.5, 0.5), null);
  assert.equal(C.insertPoint([[0, 0], [1, 1]], 0.005, 0.5), null, "too close to an existing point");
  assert.deepEqual(C.removePoint([[0, 0], [1, 1]], 0), [[0, 0], [1, 1]], "a curve keeps two points");
  assert.equal(C.hitPoint([[0, 0], [0.5, 0.5], [1, 1]], 0.51, 0.49, 0.03), 1);
  assert.equal(C.hitPoint([[0, 0], [1, 1]], 0.5, 0.5, 0.03), -1);
});

// ---- view geometry ------------------------------------------------------------------------------

test("fit, fill and 1:1 views request what is visible and nothing more", () => {
  const C1 = {w: 1000, h: 800};
  const D = {w: 6000, h: 4000};
  const fit = G.clampView({s: G.fitScale(C1, D), cx: 0.5, cy: 0.5}, C1, D);
  let r = G.visibleRect(fit, C1, D);
  assert.deepEqual([r.x, r.y, r.w, r.h], [0, 0, 1, 1]);
  assert.equal(r.out_w, 1000);
  assert.equal(r.out_h, 667);
  const half = G.visibleRect(fit, C1, D, 0.5);
  assert.equal(half.out_w, 500);
  const fill = G.clampView({s: G.fillScale(C1, D), cx: 0.5, cy: 0.5}, C1, D);
  r = G.visibleRect(fill, C1, D);
  assert.ok(r.w < 1 && r.h === 1);
  assert.equal(r.out_h, 800);
  const one = G.clampView({s: 1, cx: 0.05, cy: 0.95}, C1, D);
  r = G.visibleRect(one, C1, D);
  assert.equal(r.out_w, 1000);
  assert.equal(r.out_h, 800);
  assert.ok(Math.abs(r.w - 1000 / 6000) < 1e-12 && Math.abs(r.x) < 1e-12, "clamped to the left edge");
  assert.ok(Math.abs(r.y + r.h - 1) < 1e-12, "clamped to the bottom edge");
  const d = G.destRect(r, one, C1, D);
  assert.ok(Math.abs(d.x) < 1e-9 && Math.abs(d.y) < 1e-9 && Math.abs(d.w - 1000) < 1e-9 && Math.abs(d.h - 800) < 1e-9);
});

test("zooming keeps the point under the cursor; requests never leave [0,1] (fuzz)", () => {
  const r = rng(11);
  for (let n = 0; n < 2000; n++) {
    const C1 = {w: 200 + Math.floor(r() * 3000), h: 200 + Math.floor(r() * 2000)};
    const D = {w: 1 + Math.floor(r() * 12000), h: 1 + Math.floor(r() * 9000)};
    let v = G.clampView({s: G.fitScale(C1, D), cx: 0.5, cy: 0.5}, C1, D);
    const px = r() * C1.w;
    const py = r() * C1.h;
    const before = G.canvasToDeveloped(px, py, v, C1, D);
    v = G.zoomAt(v, v.s * (0.2 + r() * 20), px, py, C1, D);
    v = G.panBy(v, (r() - 0.5) * 3000, (r() - 0.5) * 3000, C1, D);
    const q = G.visibleRect(v, C1, D, r() < 0.5 ? 0.5 : 1);
    assert.ok(q.x >= 0 && q.y >= 0 && q.w > 0 && q.h > 0 && q.x + q.w <= 1 && q.y + q.h <= 1, JSON.stringify(q));
    assert.ok(Number.isInteger(q.out_w) && q.out_w >= 1 && q.out_w <= 8192 && Number.isInteger(q.out_h) && q.out_h >= 1 && q.out_h <= 8192);
    if (n % 7 === 0) {
      // Without the pan, the zoom alone keeps the point (when the view did not hit an edge).
      const v0 = G.clampView({s: G.fitScale(C1, D), cx: 0.5, cy: 0.5}, C1, D);
      const z = G.zoomAt(v0, v0.s * 3, px, py, C1, D);
      const after = G.canvasToDeveloped(px, py, z, C1, D);
      const vw = C1.w / (z.s * D.w);
      if (vw < 1 && z.cx > vw / 2 + 1e-9 && z.cx < 1 - vw / 2 - 1e-9) assert.ok(Math.abs(after.x - before.x) < 1e-6);
    }
  }
});

test("developed size follows PARAMS.md 6", () => {
  const p = S.fullParams({crop: {x: 0.1, y: 0.2, w: 0.5, h: 0.25, angle: 0}, rotate: 90});
  assert.deepEqual(G.developedSize(p, 8368, 5584), {w: 1396, h: 4184});
  assert.deepEqual(G.developedSize(p, 8368, 5584, {noCrop: true}), {w: 5584, h: 8368});
  assert.deepEqual(G.uprightSize({width: 5584, height: 8368}, 90), {w: 8368, h: 5584});
  for (const s of [developedSizeMock(p, 8368, 5584)]) assert.deepEqual(G.developedSize(p, 8368, 5584), {w: s.width, h: s.height});
});
function developedSizeMock(p, W, H) { return MR.developedSize(p, W, H); }

// ---- crop geometry ------------------------------------------------------------------------------

test("upright ↔ display mapping round-trips and agrees with the renderer's geometry", () => {
  for (const rotate of [0, 90, 180, 270]) {
    for (const flip of [false, true]) {
      const p = S.fullParams({rotate, flip_h: flip});
      const geo = MR.geometry(p, 6000, 4000, {noCrop: true});
      for (const [x, y] of [[0, 0], [0.25, 0.75], [1, 0.3], [0.6, 1]]) {
        const u = G.displayToUpright(x, y, rotate, flip);
        const out = [0, 0];
        geo(x, y, out);
        assert.ok(Math.abs(out[0] - u.u) < 1e-9 && Math.abs(out[1] - u.v) < 1e-9, `rotate ${rotate} flip ${flip}`);
        const back = G.uprightToDisplay(u.u, u.v, rotate, flip);
        assert.ok(Math.abs(back.x - x) < 1e-12 && Math.abs(back.y - y) < 1e-12);
      }
    }
  }
});

test("a frame's corners are where the renderer puts the developed image's corners (PIPELINE.md 6)", () => {
  const W = 6000;
  const H = 4000;
  const crop = {x: 0.2, y: 0.15, w: 0.5, h: 0.6, angle: 12.5};
  const p = S.fullParams({crop});
  const geo = MR.geometry(p, W, H);
  const f = G.cropToFrame(crop, W, H);
  const mine = G.corners(f);
  [[0, 0], [1, 0], [1, 1], [0, 1]].forEach(([dx, dy], i) => {
    const out = [0, 0];
    geo(dx, dy, out);
    assert.ok(Math.abs(out[0] * W - mine[i][0]) < 1e-6 && Math.abs(out[1] * H - mine[i][1]) < 1e-6, `corner ${i}`);
  });
  const back = G.frameToCrop(f, W, H);
  for (const k of ["x", "y", "w", "h", "angle"]) assert.ok(Math.abs(back[k] - crop[k]) < 1e-6, k);
});

test("crop gestures keep the frame inside the image and the crop valid (fuzz)", () => {
  const r = rng(5);
  const W = 7008;
  const H = 4672;
  for (let n = 0; n < 1500; n++) {
    let f = G.cropToFrame({x: 0, y: 0, w: 1, h: 1, angle: 0}, W, H);
    f = G.setAngle(f, (r() - 0.5) * 90, W, H);
    assert.ok(G.frameFits(f, W, H), "setAngle");
    const hx = [-1, 0, 1][Math.floor(r() * 3)];
    const hy = hx === 0 ? [-1, 1][Math.floor(r() * 2)] : [-1, 0, 1][Math.floor(r() * 3)];
    const ratio = r() < 0.5 ? null : [1, 1.5, 0.8, 16 / 9][Math.floor(r() * 4)];
    if (ratio) f = G.setAspect(f, ratio, W, H);
    assert.ok(G.frameFits(f, W, H), "setAspect");
    if (ratio) assert.ok(Math.abs(f.w / f.h - ratio) < 1e-6 || f.w <= 0.0101 * W || f.h <= 0.0101 * H, "aspect kept");
    const fixed = G.framePoint(f, -hx, -hy);
    const g = G.dragHandle(f, hx, hy, (r() * 1.6 - 0.3) * W, (r() * 1.6 - 0.3) * H, W, H, ratio);
    assert.ok(G.frameFits(g, W, H), `dragHandle ${n}`);
    const fixed2 = G.framePoint(g, -hx, -hy);
    assert.ok(Math.hypot(fixed[0] - fixed2[0], fixed[1] - fixed2[1]) < 1e-6 * W, "the opposite side stays");
    if (ratio && hx && hy) assert.ok(Math.abs(g.w / g.h - ratio) < 1e-3, "ratio locked");
    const m = G.moveFrame(g, (r() - 0.5) * W * 2, (r() - 0.5) * H * 2, W, H);
    assert.ok(G.frameFits(m, W, H), "moveFrame");
    const crop = G.frameToCrop(m, W, H);
    assert.equal(S.check({...S.genericDefaults(), crop}), null, JSON.stringify(crop));
  }
});

test("aspect presets: original, portrait and the rotate swap", () => {
  const W = 6000;
  const H = 4000;
  const a = (id) => G.ASPECTS.find((x) => x.id === id);
  assert.equal(G.uprightRatio(a("free"), {W, H, rotate: 0, portrait: false}), null);
  assert.equal(G.uprightRatio(a("original"), {W, H, rotate: 0, portrait: false}), 1.5);
  assert.equal(G.uprightRatio(a("original"), {W: 4000, H: 6000, rotate: 0, portrait: false}), 4000 / 6000, "a portrait photo keeps its own ratio");
  assert.equal(G.uprightRatio(a("original"), {W: 4000, H: 6000, rotate: 90, portrait: false}), 4000 / 6000, "the upright ratio does not depend on rotate");
  assert.equal(G.uprightRatio(a("4:5"), {W, H, rotate: 0, portrait: true}), 0.8);
  assert.equal(G.uprightRatio(a("16:9"), {W, H, rotate: 90, portrait: false}), 9 / 16);
});

// ---- history ------------------------------------------------------------------------------------

test("history: undo, redo, truncation and coalescing of one control", () => {
  let t = 0;
  const h = createHistory({label: "Open", params: {e: 0}}, {now: () => t, coalesceMs: 1000});
  h.push("Exposure", {e: 1}, {key: "exposure"});
  t = 500;
  h.push("Exposure", {e: 2}, {key: "exposure"});
  assert.equal(h.length, 2, "same control within the window is one step");
  t = 3000;
  h.push("Exposure", {e: 3}, {key: "exposure"});
  assert.equal(h.length, 3);
  h.push("Contrast", {e: 3, c: 1}, {key: "contrast"});
  assert.deepEqual(h.undo().params, {e: 3});
  assert.deepEqual(h.undo().params, {e: 2});
  assert.ok(h.canRedo());
  assert.deepEqual(h.redo().params, {e: 3});
  h.push("Reset", {}, {reset: true});
  assert.equal(h.canRedo(), false, "a new step drops the undone ones");
  assert.equal(h.current().reset, true);
  assert.deepEqual(h.list().map((e) => e.label), ["Open", "Exposure", "Exposure", "Reset"]);
  assert.deepEqual(h.go(0).params, {e: 0});
  assert.equal(h.undo(), null);
});

// ---- latest wins -----------------------------------------------------------------------------------

function deferred() {
  let resolve;
  let reject;
  const p = new Promise((a, b) => { resolve = a; reject = b; });
  return {p, resolve, reject};
}
const tick = () => new Promise((r) => setImmediate(r));

test("latest wins: coalesces a drag into the newest request and delivers in order", async () => {
  const sent = [];
  const delivered = [];
  const lw = createLatestWins({
    seqStart: 100,
    send: (payload, seq, signal) => { const d = deferred(); sent.push({payload, seq, signal, d}); return d.p; },
    deliver: (res, job) => { delivered.push({res, seq: job.seq}); },
  });
  lw.request({v: 0}, {interactive: true});
  for (let i = 1; i <= 10; i++) lw.request({v: i}, {interactive: true});
  assert.equal(sent.length, 1, "one request in flight");
  assert.equal(sent[0].signal.aborted, false, "an interactive request does not cancel the running one");
  assert.deepEqual(lw.pending.payload, {v: 10}, "the pending one is the newest");
  sent[0].d.resolve("f0");
  await tick();
  assert.equal(sent.length, 2);
  assert.deepEqual(sent[1].payload, {v: 10});
  assert.ok(sent[1].seq > sent[0].seq && sent[0].seq > 100);
  sent[1].d.resolve("f10");
  await tick();
  assert.deepEqual(delivered.map((d) => d.res), ["f0", "f10"]);
  assert.equal(lw.idle, true);
});

test("latest wins: a final request cancels the running one, whose late answer is dropped", async () => {
  const sent = [];
  const delivered = [];
  const lw = createLatestWins({
    send: (payload, seq, signal) => { const d = deferred(); sent.push({payload, seq, signal, d}); return d.p; },
    deliver: (res) => { delivered.push(res); },
  });
  lw.request("old", {interactive: false});
  lw.request("new", {interactive: false});
  assert.equal(sent[0].signal.aborted, true, "the running request is cancelled");
  // The old answer arrives anyway (a server that ignored the abort): it must not be shown.
  sent[0].d.resolve("old frame");
  await tick();
  assert.equal(sent.length, 2);
  sent[1].d.resolve("new frame");
  await tick();
  assert.deepEqual(delivered, ["new frame"]);
  assert.equal(lw.stats().dropped, 1);
});

test("latest wins: never delivers a seq below one already delivered; superseded is silent", async () => {
  const delivered = [];
  const failed = [];
  let calls = 0;
  const lw = createLatestWins({
    send: async (payload) => {
      calls++;
      if (payload === "gone") throw Object.assign(new Error("superseded"), {code: "superseded"});
      if (payload === "bad") throw Object.assign(new Error("boom"), {code: "decode_failed"});
      return payload;
    },
    deliver: (res, job) => { delivered.push([res, job.seq]); },
    fail: (err) => failed.push(err.code),
  });
  lw.request("a");
  await tick(); await tick();
  lw.request("gone");
  await tick(); await tick();
  lw.request("bad");
  await tick(); await tick();
  lw.request("b");
  await tick(); await tick();
  assert.deepEqual(delivered.map((d) => d[0]), ["a", "b"]);
  assert.ok(delivered[1][1] > delivered[0][1]);
  assert.deepEqual(failed, ["decode_failed"]);
  assert.equal(calls, 4);
  lw.cancel();
});

test("latest wins: seq starts from the clock so a reopened session never goes backwards", () => {
  const seqs = [];
  const a = createLatestWins({send: (p, seq) => { seqs.push(seq); return new Promise(() => {}); }, deliver: () => {}});
  a.request(1);
  const b = createLatestWins({send: (p, seq) => { seqs.push(seq); return new Promise(() => {}); }, deliver: () => {}});
  b.request(1);
  assert.ok(seqs[0] >= Date.now() - 1000 && seqs[1] >= seqs[0]);
  assert.ok(Number.isSafeInteger(seqs[1]));
});

// ---- saver ------------------------------------------------------------------------------------------

function fakeTimers() {
  const list = [];
  return {
    setTimer: (fn, ms) => { const t = {fn, ms, done: false}; list.push(t); return t; },
    clearTimer: (t) => { if (t) t.done = true; },
    async run() { for (;;) { const t = list.find((x) => !x.done); if (!t) return; t.done = true; await t.fn(); await tick(); } },
    pending: () => list.filter((x) => !x.done),
  };
}

test("saver: debounces, sends base_rev, adopts the new revision", async () => {
  const puts = [];
  const timers = fakeTimers();
  let rev = 3;
  const states = [];
  const saver = createSaver({
    rev: 3, stored: {v: 1}, ...timers,
    put: async (body) => { puts.push(body); rev++; return {edit_rev: rev, params: body.params}; },
    onState: (s) => states.push(s),
  });
  saver.set({v: 1, exposure: 0.5}, "Exposure");
  saver.set({v: 1, exposure: 0.7}, "Exposure");
  assert.equal(saver.state, "pending");
  await timers.run();
  assert.equal(puts.length, 1, "debounced into one PUT");
  assert.deepEqual(puts[0], {params: {v: 1, exposure: 0.7}, base_rev: 3, label: "Exposure"});
  assert.equal(saver.rev, 4);
  assert.equal(saver.state, "saved");
  saver.set({v: 1, exposure: 0.7}, "Exposure");
  assert.equal(saver.state, "saved", "setting the saved state sends nothing");
  saver.set(null, "Reset");
  await saver.flush();
  assert.deepEqual(puts[1], {params: null, base_rev: 4, label: "Reset"});
  assert.equal(saver.stored, null);
  assert.ok(states.includes("saving"));
});

test("saver: an edit conflict keeps the user's state on top of the new revision", async () => {
  const puts = [];
  const timers = fakeTimers();
  const conflicts = [];
  let server = {rev: 7, params: {v: 1, contrast: 50}};
  const saver = createSaver({
    rev: 5, stored: {v: 1}, ...timers,
    put: async (body) => {
      puts.push(body);
      if (body.base_rev !== server.rev) throw Object.assign(new Error("conflict"), {code: "edit_conflict", data: {edit_rev: server.rev, params: server.params}});
      server = {rev: server.rev + 1, params: body.params};
      return {edit_rev: server.rev, params: server.params};
    },
    onConflict: (d) => conflicts.push(d),
  });
  saver.set({v: 1, exposure: 1}, "Exposure");
  await timers.run();
  assert.equal(conflicts.length, 1);
  assert.deepEqual(puts.map((p) => p.base_rev), [5, 7]);
  assert.deepEqual(server, {rev: 8, params: {v: 1, exposure: 1}});
  assert.equal(saver.state, "saved");
});

test("saver: failures are retried with a backoff; bad_params is not; flush waits", async () => {
  const timers = fakeTimers();
  let fail = 2;
  let puts = 0;
  const saver = createSaver({
    rev: 1, stored: null, ...timers,
    put: async (body) => { puts++; if (fail-- > 0) throw Object.assign(new Error("offline"), {code: "network"}); return {edit_rev: 2, params: body.params}; },
  });
  saver.set({v: 1, blacks: -5}, "Blacks");
  await timers.run();
  assert.equal(puts, 3);
  assert.equal(saver.state, "saved");
  assert.ok(timers.pending().length === 0);

  const t2 = fakeTimers();
  const s2 = createSaver({rev: 1, ...t2, put: async () => { throw Object.assign(new Error("bad"), {code: "bad_params"}); }});
  s2.set({v: 1, exposure: 9}, "X");
  await t2.run();
  assert.equal(s2.state, "error");
  assert.equal(t2.pending().length, 0, "no retry of a rejected document");
  assert.deepEqual(s2.pendingBody(), {params: {v: 1, exposure: 9}, base_rev: 1, label: "X"});

  let resolveP;
  const s3 = createSaver({rev: 1, debounce: 10000, put: (body) => new Promise((r) => { resolveP = () => r({edit_rev: 2, params: body.params}); })});
  s3.set({v: 1, shadows: 3}, "Shadows");
  const f = s3.flush();
  await tick();
  assert.equal(s3.state, "saving", "flush does not wait for the debounce");
  resolveP();
  assert.equal(await f, "saved");
  s3.close();
});

test("Camera B&W is an editable starting point, not a replacement for saved adjustments", () => {
  const camera = S.fullParams({saturation: -100, curve: {rgb: [[0, 0], [0.5, 0.65], [1, 1]]}});
  const edited = S.fullParams({exposure: 0.5, curve: {r: [[0, 0], [0.3, 0.55], [1, 1]]}});
  const mono = S.withTreatment(edited, camera);
  assert.ok(S.sameTreatment(mono, camera));
  assert.equal(mono.exposure, 0.5);
  assert.deepEqual(mono.curve.r, edited.curve.r);
  assert.equal(S.canonical(mono).saturation, -100);
  assert.deepEqual(S.withTreatment(mono, S.GENERIC_DEFAULTS), edited);
  mono.curve.rgb[1][1] = 0.45;
  assert.ok(!S.sameTreatment(mono, camera));
  assert.equal(camera.curve.rgb[1][1], 0.65);
});

test("Camera Color uses Leica Q2 Color profile with clean sliders and switches back cleanly", () => {
  const original = S.fullParams({profile: "leica-original", look: "linear", sharpen: {amount: 0}});
  const color = S.withTreatment(original, S.CAMERA_COLOR);
  assert.equal(color.profile, "leica-q2-color");
  assert.equal(color.look, "standard");
  assert.equal(color.sharpen.amount, 40);
  assert.equal(color.saturation, 0);
  assert.ok(color.curve.rgb.some(([x, y]) => y > x));
  assert.deepEqual(color.hsl, S.GENERIC_DEFAULTS.hsl);
  const saved = S.canonical(color);
  assert.equal(S.check(saved), null);
  assert.equal(saved.profile, "leica-q2-color");
  const reopened = S.fullParams(saved);
  assert.ok(S.sameTreatment(reopened, S.CAMERA_COLOR));
  assert.deepEqual(S.withTreatment(reopened, S.GENERIC_DEFAULTS), S.GENERIC_DEFAULTS);
  assert.deepEqual(S.withTreatment(reopened, S.CAMERA_BW), S.CAMERA_BW);
  assert.deepEqual(S.withTreatment(reopened, original), original);
  assert.deepEqual(S.withTreatment(S.CAMERA_BW, S.CAMERA_COLOR), color);
  color.curve.rgb[1][1] = 0.05;
  assert.ok(!S.sameTreatment(color, S.CAMERA_COLOR));
  assert.deepEqual(S.CAMERA_COLOR, reopened, "editing the result must not mutate the treatment");

  // Switching off an older saved Camera Color edit resets its untouched legacy HSL mix.
  const legacy = S.fullParams({
    saturation: -22,
    curve: {rgb: S.CAMERA_COLOR.curve.rgb},
    hsl: {h: [34, -5, -12, 34, 6, 3, -2, 76], s: [6, 13, -4, 0, 0, -6, -8, -14], l: [7, 0, -2, -3, 4, 16, 12, 9]},
  });
  assert.deepEqual(S.withTreatment(legacy, S.CAMERA_COLOR), S.CAMERA_COLOR);
  assert.deepEqual(S.withTreatment(legacy, S.GENERIC_DEFAULTS), S.GENERIC_DEFAULTS);
});

test("Camera Color preserves manual adjustments, including a custom mixer", () => {
  const edited = S.fullParams({exposure: 0.75, wb: {mode: "custom", temp: 4900, tint: -3},
    crop: {x: 0.1, y: 0.1, w: 0.8, h: 0.8}, sharpen: {amount: 15}, vibrance: 12,
    curve: {b: [[0, 0], [0.6, 0.7], [1, 1]]}, hsl: {h: [5, 0, 0, 0, 0, 0, 0, 0]}});
  const color = S.withTreatment(edited, S.CAMERA_COLOR);
  assert.ok(S.sameTreatment(color, S.CAMERA_COLOR));
  assert.deepEqual(color.hsl, edited.hsl);
  assert.deepEqual(S.withTreatment(color, S.GENERIC_DEFAULTS), edited);
});

test("Leica Original carries the JPEG source through edits, not into unrelated RAW presets", () => {
  assert.equal(S.PARAM.look.control, null, "look is internal and switched automatically");
  const original = S.fullParams({profile: "leica-original", look: "linear", sharpen: {amount: 0}});
  const edited = {...original, exposure: -0.5};
  const raw = S.withTreatment(edited, S.GENERIC_DEFAULTS);
  assert.equal(raw.profile, "auto");
  assert.equal(raw.look, "standard");
  assert.equal(raw.sharpen.amount, 40);
  assert.deepEqual(S.canonical(raw), {v: 1, exposure: -0.5});
  const bw = S.withTreatment(raw, S.CAMERA_BW);
  assert.equal(bw.look, "standard");
  assert.equal(bw.saturation, -100);
  assert.deepEqual(S.withTreatment(bw, original), edited);
  assert.equal(S.withTreatment(bw, original).look, "linear");
  assert.deepEqual(S.fullParams(S.canonical(edited)), edited);
  assert.equal(S.pasteGroups(raw, edited, ["all"]).profile, "auto");
  assert.equal(S.pasteGroups(raw, edited, ["all"]).look, "standard");
});

// ---- filmstrip multi-selection ------------------------------------------------------------------

test("filmstrip selection: Ctrl/Cmd toggle, Shift range (forward/backward) and plain click keep first-selected source", () => {
  const order = [10, 20, 30, 40, 50];
  const sel = createStripSelection();
  sel.setOrder(order);
  sel.syncRoute(10, {scope: '{"folder":"1"}', routeIds: []});
  assert.deepEqual(sel.ids, [10]);
  assert.equal(sel.active, 10);
  assert.deepEqual(sel.others(), []);

  // Ctrl/Cmd+click toggles individual photos while keeping first-selected active source.
  let r = sel.click(30, {mod: true});
  assert.equal(r.activeChanged, false);
  assert.equal(sel.active, 10);
  assert.deepEqual(sel.ids, [10, 30]);
  assert.deepEqual(sel.others(), [30]);

  r = sel.click(50, {mod: true});
  assert.equal(r.activeChanged, false);
  assert.equal(sel.active, 10);
  assert.deepEqual(sel.ids, [10, 30, 50]);
  assert.deepEqual(sel.others(), [30, 50]);

  // Ctrl/Cmd+click toggles a non-active selected photo back off.
  r = sel.click(30, {mod: true});
  assert.equal(r.activeChanged, false);
  assert.equal(sel.active, 10);
  assert.deepEqual(sel.ids, [10, 50]);

  // Plain click switches to single selection and changes active source.
  r = sel.click(20, {});
  assert.equal(r.activeChanged, true);
  assert.equal(sel.active, 20);
  assert.equal(sel.anchor, 20);
  assert.deepEqual(sel.ids, [20]);
  assert.deepEqual(sel.others(), []);

  // Shift+click selects a range from anchor forward and keeps anchor/active source.
  r = sel.click(40, {shift: true});
  assert.equal(r.activeChanged, false);
  assert.equal(sel.active, 20);
  assert.equal(sel.anchor, 20);
  assert.deepEqual(sel.ids, [20, 30, 40]);
  assert.deepEqual(sel.others(), [30, 40]);

  // Adjusting the Shift+click endpoint updates the range from the same anchor.
  r = sel.click(50, {shift: true});
  assert.equal(sel.active, 20);
  assert.deepEqual(sel.ids, [20, 30, 40, 50]);
  r = sel.click(30, {shift: true});
  assert.equal(sel.active, 20);
  assert.deepEqual(sel.ids, [20, 30]);

  // Backward Shift+click keeps the first-selected photo as active source.
  sel.click(40, {});
  r = sel.click(20, {shift: true});
  assert.equal(r.activeChanged, false);
  assert.equal(sel.active, 40);
  assert.deepEqual(sel.ids, [20, 30, 40]);
  assert.deepEqual(sel.others(), [20, 30]);

  // Mod+Shift+click unions a range with the existing selection while keeping active source.
  sel.click(10, {});
  sel.click(30, {mod: true});
  r = sel.click(50, {shift: true, mod: true});
  assert.equal(r.activeChanged, false);
  assert.equal(sel.active, 10);
  assert.deepEqual(sel.ids, [10, 30, 40, 50]);
  assert.deepEqual(sel.others(), [30, 40, 50]);
});

test("filmstrip selection: deselecting active source promotes next selected; last photo stays selected", () => {
  const order = [10, 20, 30, 40, 50];
  const sel = createStripSelection();
  sel.setOrder(order);
  sel.syncRoute(10, {scope: '{"folder":"1"}', routeIds: []});
  sel.click(40, {mod: true});
  sel.click(20, {mod: true});
  assert.deepEqual(sel.ids, [10, 40, 20]);
  assert.equal(sel.active, 10);

  // Deselecting active promotes the next earliest selected photo (40).
  let r = sel.click(10, {mod: true});
  assert.equal(r.activeChanged, true);
  assert.equal(sel.active, 40);
  assert.equal(sel.anchor, 40);
  assert.deepEqual(sel.ids, [40, 20]);
  assert.deepEqual(sel.others(), [20]);

  // Deselecting again promotes 20.
  r = sel.click(40, {mod: true});
  assert.equal(r.activeChanged, true);
  assert.equal(sel.active, 20);
  assert.deepEqual(sel.ids, [20]);
  assert.deepEqual(sel.others(), []);

  // Deselecting the sole remaining selected photo is a no-op.
  r = sel.click(20, {mod: true});
  assert.equal(r.activeChanged, false);
  assert.equal(r.changed, false);
  assert.equal(sel.active, 20);
  assert.deepEqual(sel.ids, [20]);

  // Plain Shift+click from a non-active anchor that drops the old active promotes the anchor.
  sel.click(10, {});
  sel.click(30, {mod: true});
  r = sel.click(50, {shift: true});
  assert.equal(r.activeChanged, true);
  assert.equal(sel.active, 30);
  assert.deepEqual(sel.ids, [30, 40, 50]);
});

test("filmstrip selection: stays independent of available strip list and preserves Library sync workflow", () => {
  const sel = createStripSelection();
  const libIds = [175, 638, 1595, 1619, 2146];
  sel.setOrder(libIds);
  sel.syncRoute(175, {scope: JSON.stringify(libIds), routeIds: libIds});
  assert.deepEqual(sel.ids, libIds);
  assert.equal(sel.active, 175);
  assert.deepEqual(sel.others(), [638, 1595, 1619, 2146]);

  // Arrow-key stepping inside a Library selection keeps the selection and updates the active source.
  sel.stepTo(638);
  sel.syncRoute(638, {scope: JSON.stringify(libIds), routeIds: libIds});
  assert.equal(sel.active, 638);
  assert.deepEqual(sel.ids, libIds);
  assert.deepEqual(sel.others(), [175, 1595, 1619, 2146]);

  // Plain click inside the same Library strip collapses to single selection without changing available items.
  sel.click(1595, {});
  sel.syncRoute(1595, {scope: JSON.stringify(libIds), routeIds: libIds});
  assert.equal(sel.active, 1595);
  assert.deepEqual(sel.ids, [1595]);
  assert.deepEqual(sel.order, libIds);

  // Toggling a subset selects only those photos while strip order remains all 5.
  sel.click(2146, {mod: true});
  assert.deepEqual(sel.ids, [1595, 2146]);
  assert.deepEqual(sel.others(), [2146]);
  assert.deepEqual(sel.order, libIds);

  // Updating available order (e.g. windowed strip reload) never alters the current selection.
  sel.setOrder([175, 638, 1595, 1619, 2146, 3000]);
  assert.deepEqual(sel.ids, [1595, 2146]);
  assert.equal(sel.active, 1595);

  // Stepping onto an unselected item collapses to single selection; ensureActive preserves in-selection ids.
  sel.stepTo(1619);
  assert.deepEqual(sel.ids, [1619]);
  assert.equal(sel.active, 1619);
  sel.click(2146, {mod: true});
  sel.ensureActive(2146);
  assert.deepEqual(sel.ids, [1619, 2146]);
  sel.ensureActive(175);
  assert.deepEqual(sel.ids, [175]);

  // A new scope re-initializes selection cleanly.
  sel.syncRoute(175, {scope: '{"folder":"9"}', routeIds: []});
  assert.deepEqual(sel.ids, [175]);
  assert.equal(sel.active, 175);
});

test("filmstrip selection: Shift+click first to last and selectAll cover entire large collection (>96 items)", () => {
  const order = Array.from({length: 2500}, (_, i) => i + 1001);
  const sel = createStripSelection();
  sel.setOrder(order);
  sel.syncRoute(order[0], {scope: '{"collection":"7"}', routeIds: []});
  assert.equal(sel.size, 1);

  // Shift+click from first item to last item selects ALL 2,500 items, keeping first as active source.
  const r = sel.click(order.at(-1), {shift: true});
  assert.equal(r.activeChanged, false);
  assert.equal(sel.active, order[0]);
  assert.equal(sel.size, order.length);
  assert.equal(sel.ids[0], order[0]);
  assert.equal(sel.ids.at(-1), order.at(-1));
  assert.equal(sel.others().length, order.length - 1);

  // Plain click on middle item collapses to 1, then selectAll selects all 2,500 keeping middle active.
  sel.click(order[1234], {});
  assert.equal(sel.size, 1);
  assert.equal(sel.active, order[1234]);
  const all = sel.selectAll();
  assert.equal(all.activeChanged, false);
  assert.equal(sel.active, order[1234]);
  assert.equal(sel.size, order.length);
  assert.equal(sel.has(order[0]), true);
  assert.equal(sel.has(order.at(-1)), true);
});

// ---- flicker-free thumbnail replacement, direction-aware strip loader & preview preloader -------

function makeThumbSlotHarness() {
  const started = [];
  const detached = [];
  const replacements = [];
  const stateChanges = [];
  const stats = {replacements: 0, replacementCompleted: 0, replacementFailed: 0, replacementStale: 0};
  let imgSeq = 0;
  const makeImg = () => ({id: `img-${++imgSeq}`, src: null, hidden: false, naturalWidth: 120});
  const sched = createImageScheduler({
    maxConcurrent: 3,
    attach: (target, url, {fetchPriority, onLoad, onError}) => {
      target.src = url;
      started.push({target, url, fetchPriority, onLoad, onError});
    },
    detach: (target) => {
      detached.push({target, prevSrc: target.src});
      target.src = null;
    },
  });
  let displayed = makeImg();
  const decodeQueue = new Map(); // img -> Promise<boolean> | resolver
  const slot = createThumbSlot({
    images: sched,
    initialImg: displayed,
    createImage: makeImg,
    replaceImage: (prev, next) => {
      replacements.push({prev, next, prevSrc: prev.src, nextSrc: next.src});
      displayed = next;
    },
    decodeImage: (img) => {
      const hook = decodeQueue.get(img.src);
      if (hook) return hook();
      return Promise.resolve(true);
    },
    onStateChange: (st) => stateChanges.push({...st}),
    stats,
  });
  return {
    started, detached, replacements, stateChanges, stats, sched, slot, decodeQueue,
    get displayed() { return displayed; },
  };
}

const flushMicro = () => new Promise((r) => setImmediate(r));

test("createThumbSlot: slow replacement keeps prior bitmap until decoded, then swaps atomically", async () => {
  const h = makeThumbSlotHarness();
  h.slot.bind(10);
  h.slot.setUrl("/img/thumb/aaa/0", {priority: 0, order: 0});
  assert.equal(h.started.length, 1);
  const initialImg = h.displayed;
  h.started[0].onLoad();
  await flushMicro();
  assert.equal(h.slot.loadedUrl, "/img/thumb/aaa/0");
  assert.equal(h.displayed, initialImg);
  assert.equal(h.displayed.src, "/img/thumb/aaa/0");

  // Edit rev 0 -> 1 with a slow decode gate: prior bitmap must stay untouched and never detached.
  const decodeGate = Promise.withResolvers();
  h.decodeQueue.set("/img/thumb/aaa/1", () => decodeGate.promise);
  h.slot.setUrl("/img/thumb/aaa/1", {priority: 0, order: 0});
  assert.equal(h.started.length, 2);
  assert.notEqual(h.started[1].target, initialImg, "replacement loads in off-DOM staging image");
  assert.equal(h.displayed, initialImg, "prior bitmap stays displayed while loading");
  assert.equal(h.displayed.src, "/img/thumb/aaa/0", "prior src untouched while loading");
  assert.equal(h.detached.length, 0, "prior image not detached before replacement decodes");

  // onload fires, but decode() has not resolved yet -> still showing prior bitmap!
  h.started[1].onLoad();
  await flushMicro();
  assert.equal(h.displayed, initialImg, "prior bitmap stays displayed until decode() resolves");
  assert.equal(h.displayed.src, "/img/thumb/aaa/0");
  assert.equal(h.replacements.length, 0);

  // decode() resolves -> atomic swap to decoded staging image, old detached only after swap!
  decodeGate.resolve(true);
  await flushMicro();
  assert.equal(h.replacements.length, 1);
  assert.equal(h.displayed.src, "/img/thumb/aaa/1");
  assert.equal(h.slot.loadedUrl, "/img/thumb/aaa/1");
  assert.equal(h.detached.length, 1);
  assert.equal(h.detached[0].target, initialImg);
  assert.equal(h.stats.replacements, 1);
  assert.equal(h.stats.replacementCompleted, 1);
  assert.equal(h.stateChanges.some((s) => s.empty), false, "never flashed empty state");
});

test("createThumbSlot: failed load or failed decode keeps prior bitmap visible without flashing empty", async () => {
  const h = makeThumbSlotHarness();
  h.slot.bind(20);
  h.slot.setUrl("/img/thumb/bbb/0", {priority: 0, order: 0});
  const initialImg = h.displayed;
  h.started[0].onLoad();
  await flushMicro();
  assert.equal(h.slot.loadedUrl, "/img/thumb/bbb/0");

  // Network/HTTP error on replacement rev 1 -> prior bitmap stays displayed!
  h.slot.setUrl("/img/thumb/bbb/1", {priority: 0, order: 0});
  h.started[1].onError();
  await flushMicro();
  assert.equal(h.displayed, initialImg);
  assert.equal(h.displayed.src, "/img/thumb/bbb/0");
  assert.equal(h.slot.loadedUrl, "/img/thumb/bbb/0");
  assert.equal(h.slot.failedUrl, "/img/thumb/bbb/1");
  assert.equal(h.stats.replacementFailed, 1);
  assert.equal(h.stateChanges.some((s) => s.empty), false, "failed replacement must not show empty/noimg");

  // Re-scheduling the same failed URL does not retry-loop until clearFailure().
  h.slot.setUrl("/img/thumb/bbb/1", {priority: 0, order: 0});
  assert.equal(h.started.length, 2, "does not infinite-retry failed URL");

  // Explicit clearFailure() retries; decode failure also keeps prior bitmap visible!
  h.slot.clearFailure();
  h.decodeQueue.set("/img/thumb/bbb/1", () => Promise.resolve(false));
  h.slot.setUrl("/img/thumb/bbb/1", {priority: 0, order: 0});
  assert.equal(h.started.length, 3);
  h.started[2].onLoad();
  await flushMicro();
  assert.equal(h.displayed, initialImg);
  assert.equal(h.displayed.src, "/img/thumb/bbb/0");
  assert.equal(h.stats.replacementFailed, 2);
  assert.equal(h.stateChanges.some((s) => s.empty), false);
});

test("createThumbSlot: rapid edits cancel superseded staging loads and ignore late stale decodes", async () => {
  const h = makeThumbSlotHarness();
  h.slot.bind(30);
  h.slot.setUrl("/img/thumb/ccc/0", {priority: 0, order: 0});
  const img0 = h.displayed;
  h.started[0].onLoad();
  await flushMicro();

  // Rev 1 starts and enters slow decode.
  const slowDecode1 = Promise.withResolvers();
  h.decodeQueue.set("/img/thumb/ccc/1", () => slowDecode1.promise);
  h.slot.setUrl("/img/thumb/ccc/1", {priority: 0, order: 0});
  h.started[1].onLoad();

  // Before rev 1 decodes, rev 2 arrives and finishes quickly!
  h.slot.setUrl("/img/thumb/ccc/2", {priority: 0, order: 0});
  assert.equal(h.displayed, img0, "prior bitmap rev 0 stays visible during rapid edit");
  h.started[2].onLoad();
  await flushMicro();
  assert.equal(h.displayed.src, "/img/thumb/ccc/2");
  assert.equal(h.slot.loadedUrl, "/img/thumb/ccc/2");

  // Late decode from rev 1 resolves -> MUST be ignored, never overwriting rev 2!
  slowDecode1.resolve(true);
  await flushMicro();
  assert.equal(h.displayed.src, "/img/thumb/ccc/2", "stale rev 1 did not clobber rev 2");
  assert.equal(h.stats.replacementStale, 1);
  assert.equal(h.stateChanges.some((s) => s.empty), false);
});

test("createThumbSlot: cell recycle clears old asset immediately and rejects stale replacement", async () => {
  const h = makeThumbSlotHarness();
  h.slot.bind(40);
  h.slot.setUrl("/img/thumb/ddd/0", {priority: 0, order: 0});
  h.started[0].onLoad();
  await flushMicro();

  const slowDecode = Promise.withResolvers();
  h.decodeQueue.set("/img/thumb/ddd/1", () => slowDecode.promise);
  h.slot.setUrl("/img/thumb/ddd/1", {priority: 0, order: 0});
  h.started[1].onLoad();

  // Recycle cell to a completely different asset 41!
  h.slot.bind(41);
  assert.equal(h.slot.assetId, 41);
  assert.equal(h.slot.loadedUrl, null, "old asset bitmap cleared on recycle");
  h.slot.setUrl("/img/thumb/eee/0", {priority: 0, order: 0});

  // Late decode of asset 40 rev 1 resolves -> MUST be rejected!
  slowDecode.resolve(true);
  await flushMicro();
  assert.equal(h.slot.assetId, 41);
  assert.notEqual(h.slot.loadedUrl, "/img/thumb/ddd/1");
  assert.equal(h.stats.replacementStale, 1);

  h.started[2].onLoad();
  await flushMicro();
  assert.equal(h.slot.loadedUrl, "/img/thumb/eee/0");
  assert.equal(h.displayed.src, "/img/thumb/eee/0");
});

test("createStripLoader: direction-aware full-window prefetch, non-RAW skipping on summary arrival, and busy deferral", async (t) => {
  t.mock.timers.enable({apis: ["setTimeout"]});
  const calls = [];
  const upcomingEvents = [];
  const cache = new Map();
  let busy = false;
  const strip = {
    setOrder() {},
    set() {},
    setCurrent() {},
    get: (id) => cache.get(id) || null,
  };
  const api = {
    query: () => "",
    get: async () => ({ids: [10, 20, 30, 40, 50, 60]}),
    post: async () => ({items: []}),
    raw: async (...args) => { calls.push(args); return new Response(null, {status: 204}); },
  };
  const loader = createStripLoader(api, strip, {
    onUpcoming: (ids, info) => upcomingEvents.push({ids: ids.slice(), dir: info.dir}),
    isBusy: () => busy,
  });

  // 1. Busy (active slider drag) defers prefetch until idle.
  busy = true;
  await loader.load(20, [10, 20, 30, 40, 50, 60]);
  loader.painted();
  t.mock.timers.tick(150);
  assert.equal(calls.length, 0, "prefetch deferred while busy");
  busy = false;
  t.mock.timers.tick(150);
  t.mock.timers.tick(150);
  await flushMicro();
  assert.equal(calls.length, 1);
  assert.deepEqual(calls[0][2].asset_ids, [30, 40, 50]);
  assert.equal(calls[0][3].priority, "low");

  // 2. Summaries arrive showing 30 is a JPEG (undevelopable) -> refresh() skips 30 and sends [40, 50, 60].
  cache.set(30, {id: 30, kind: "jpeg", develop: {ok: false, reason: "jpeg"}});
  loader.refresh();
  t.mock.timers.tick(150);
  await flushMicro();
  assert.equal(calls.length, 2);
  assert.deepEqual(calls[1][2].asset_ids, [40, 50, 60]);

  // 3. Stepping backward (40 -> 30 or 50 -> 40) reverses lookahead direction to backward RAWs!
  loader.cancel();
  await loader.load(50, [10, 20, 30, 40, 50, 60]);
  loader.painted();
  t.mock.timers.tick(150);
  await flushMicro();
  loader.cancel();
  await loader.load(40, [10, 20, 30, 40, 50, 60]);
  loader.painted();
  t.mock.timers.tick(150);
  await flushMicro();
  assert.equal(loader.direction, -1);
  // Looking backward from 40 skips JPEG 30 and picks [20, 10]!
  assert.deepEqual(calls.at(-1)[2].asset_ids, [20, 10]);
  assert.ok(upcomingEvents.length >= 2);
  loader.cancel();
});

test("createPreviewPreloader: bounds concurrency, decodes into LRU, preserves selected on pause, drops decode failures", async (t) => {
  t.mock.timers.enable({apis: ["setTimeout"]});
  const created = new Map();
  const removed = [];
  globalThis.Image = class {
    set src(url) { this.url = url; created.set(url, this); }
    removeAttribute() { removed.push(this.url); }
  };
  t.after(() => delete globalThis.Image);

  let failDecode = new Set(["/img/preview/bad/0"]);
  const pre = createPreviewPreloader({
    delayMs: 50,
    max: 2,
    readyMax: 2,
    decodeImage: (img) => Promise.resolve(!failDecode.has(img.url)),
  });

  pre.update(["/img/preview/p1/0", "/img/preview/p2/0", "/img/preview/p3/0"]);
  t.mock.timers.tick(60);
  assert.equal(pre.isLoading("/img/preview/p1/0"), true);
  assert.equal(pre.isLoading("/img/preview/p2/0"), true);
  assert.equal(pre.isLoading("/img/preview/p3/0"), false, "bounded to max=2");

  // Pause preserving p2 (user clicked photo 2 while p1 & p2 were warming): aborts p1, keeps p2!
  pre.pause({preserve: "/img/preview/p2/0"});
  assert.equal(pre.isLoading("/img/preview/p1/0"), false);
  assert.equal(pre.isLoading("/img/preview/p2/0"), true);
  assert.ok(removed.includes("/img/preview/p1/0"));

  created.get("/img/preview/p2/0").onload();
  await flushMicro();
  assert.equal(pre.isReady("/img/preview/p2/0"), true);

  // Decode failure does not enter ready LRU.
  pre.update(["/img/preview/bad/0"]);
  t.mock.timers.tick(60);
  created.get("/img/preview/bad/0").onload();
  await flushMicro();
  assert.equal(pre.isReady("/img/preview/bad/0"), false);
  assert.equal(pre.stats().errors, 1);

  pre.clear();
  assert.equal(pre.isReady("/img/preview/p2/0"), false);
});

// ---- histogram normalisation and transition interpolation --------------------------------------

test("normalizeHistogram scales by tallest inner bin with sqrt response and clamps clipped ends", () => {
  const mk = (fill) => Array.from({length: 256}, (_, i) => fill(i));
  const raw = {
    bins: 256,
    pixels: 10000,
    // End bin 0 has a massive clip spike (5000); tallest inner bin is 100 at index 100.
    r: mk((i) => (i === 0 ? 5000 : i === 100 ? 100 : i === 50 ? 25 : 0)),
    g: mk((i) => (i === 255 ? 4000 : i === 128 ? 64 : 0)),
    b: mk(() => 0),
  };
  const n = H.normalizeHistogram(raw);
  assert.equal(n.bins, 256);
  assert.equal(n.r[0], 1, "clipped shadow end bin clamps to 1 without crushing inner bins");
  assert.ok(Math.abs(n.r[100] - 1) < 1e-6, "tallest inner bin normalises to 1");
  assert.ok(Math.abs(n.r[50] - 0.5) < 1e-6, "sqrt(25/100) == 0.5");
  assert.ok(Math.abs(n.g[128] - 0.8) < 1e-6, "sqrt(64/100) == 0.8");
  assert.equal(n.g[255], 1, "clipped highlight end bin clamps to 1");
  assert.equal(H.normalizeHistogram(null), null);
  assert.deepEqual(H.clipState(raw), {shadows: ["r"], highlights: ["g"]});
});

test("interpolateHistogram and easeOutCubic produce exact endpoints, smooth midpoints, and handle bin mismatches", () => {
  assert.equal(H.easeOutCubic(0), 0);
  assert.equal(H.easeOutCubic(1), 1);
  assert.ok(H.easeOutCubic(0.5) > 0.5 && H.easeOutCubic(0.5) < 1);

  const a = {bins: 4, r: new Float32Array([0, 0.2, 0.8, 1]), g: new Float32Array([1, 0, 0, 0]), b: new Float32Array([0, 0, 0, 0])};
  const b = {bins: 4, r: new Float32Array([1, 0.6, 0.2, 0]), g: new Float32Array([0, 0.5, 1, 0.5]), b: new Float32Array([0.4, 0.4, 0.4, 0.4])};
  const scratch = {bins: 4, r: new Float32Array(4), g: new Float32Array(4), b: new Float32Array(4)};

  const at0 = H.interpolateHistogram(a, b, 0, scratch);
  assert.equal(at0, scratch, "reuses matching output buffer");
  assert.equal(H.sameNormalized(at0, a), true);

  const atMid = H.interpolateHistogram(a, b, 0.5, scratch);
  assert.ok(Math.abs(atMid.r[0] - 0.5) < 1e-6);
  assert.ok(Math.abs(atMid.r[1] - 0.4) < 1e-6);
  assert.ok(Math.abs(atMid.g[2] - 0.5) < 1e-6);
  assert.ok(Math.abs(atMid.b[3] - 0.2) < 1e-6);
  assert.equal(H.sameNormalized(atMid, a), false);
  assert.equal(H.sameNormalized(atMid, b), false);

  const at1 = H.interpolateHistogram(a, b, 1, scratch);
  assert.equal(H.sameNormalized(at1, b), true);

  // Different bin counts resample cleanly without throwing.
  const narrow = {bins: 2, r: new Float32Array([0, 1]), g: new Float32Array([0, 0]), b: new Float32Array([1, 1])};
  const resampled = H.interpolateHistogram(narrow, b, 0.5);
  assert.equal(resampled.bins, 4);
  assert.ok(Math.abs(resampled.r[0] - 0.5) < 1e-6);
  assert.ok(Math.abs(resampled.r[3] - 0.5) < 1e-6);
});
