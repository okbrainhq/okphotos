// tests/ui/layers.test.mjs - unit tests for non-destructive selective Develop editing under Node:
//   - exact shared wire contract: `layers` LAST, omitted when empty even in full form, bottom-first,
//     max 8, exact layer/stroke/adjustments key ordering, UTF-8 byte-length name validation (1..63),
//     sparse adjustments (no `v`, 11 local keys, neutral defaults incl. as_shot = inherit), stroke
//     limits (256 strokes, 8192 points total), cross-checked between schema.js and mock/params.js;
//   - geometry alignment (developedToUpright / uprightToDeveloped) across crop, straighten angle,
//     rotate 0/90/180/270 and flip_h, verified against mock/render.js geometry();
//   - brush mask maths: single dabs, connected segments, shorter uncropped upright side sizing,
//     smoothstep feather (0 hard, 1 full soft, intermediate), max coverage within stroke, sequential
//     max paint and *(1 - alpha) erase, fast affine bbox rasteriser vs exact point evaluator, and
//     RDP path simplification under tight point budgets;
//   - photo-local rules: copy/paste/sync/presets never copy layers and preserve target layers;
//   - mock renderer, edit persistence, history/undo roundtrip, beforeParams & old-doc compatibility.
// Run: node --test tests/ui/layers.test.mjs
import {test} from "node:test";
import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const DEV = join(STATIC, "modules", "develop");

const S = await import(join(DEV, "schema.js"));
const G = await import(join(DEV, "geometry.js"));
const M = await import(join(DEV, "mask.js"));
const MP = await import(join(STATIC, "mock", "params.js"));
const MR = await import(join(STATIC, "mock", "render.js"));
const {createMock} = await import(join(STATIC, "mock", "index.js"));
const H = await import(join(STATIC, "lib", "history.js"));

function rng(seed = 42) {
  let s = seed >>> 0;
  return () => { s = (s * 1664525 + 1013904223) >>> 0; return s / 4294967296; };
}

// ---- 1. Wire contract: key ordering, omission when empty, canonicalization & validation -------

test("wire contract: layers omitted when empty even in full form, LAST when non-empty", () => {
  const empty1 = S.fullParams({v: 1});
  const empty2 = S.fullParams({v: 1, layers: []});
  assert.equal("layers" in empty1, false, "fullParams omits layers when absent");
  assert.equal("layers" in empty2, false, "fullParams omits layers when empty array");
  assert.deepEqual(S.canonical(empty2), {v: 1});
  assert.equal("layers" in MP.parseParams({v: 1, layers: []}), false, "mock parseParams omits empty layers");
  assert.deepEqual(MP.normalise({v: 1, layers: []}), {v: 1});

  const doc = S.fullParams({
    layers: [{
      strokes: [{points: [[0.5, 0.4]], feather: 0.5, size: 0.1, erase: false}],
      adjustments: {saturation: 20, exposure: 1.25, wb: {mode: "custom", temp: 6400, tint: 5}},
      visible: true,
      name: "Sky",
    }],
    exposure: 0.5,
    sharpen: {amount: 55, radius: 1.2},
  });
  const canon = S.canonical(doc);
  assert.deepEqual(Object.keys(doc).at(-1), "layers", "layers is LAST in full form");
  assert.deepEqual(Object.keys(canon), ["v", "exposure", "sharpen", "layers"], "layers is LAST in canonical form");
  assert.deepEqual(Object.keys(canon.layers[0]), ["name", "visible", "adjustments", "strokes"], "exact layer key order");
  assert.deepEqual(Object.keys(canon.layers[0].adjustments), ["wb", "exposure", "saturation"], "exact sparse adjustment key order (no v)");
  assert.equal("v" in canon.layers[0].adjustments, false, "no v in layer adjustments");
  assert.deepEqual(Object.keys(canon.layers[0].strokes[0]), ["erase", "size", "feather", "points"], "exact stroke key order");

  // Byte-for-byte match with mock/params.js canonicalizer.
  const mockCanon = MP.normalise(canon);
  assert.equal(JSON.stringify(canon), JSON.stringify(mockCanon));
  assert.equal(S.check(doc), null);
  assert.equal(S.check(canon), null);
});

test("wire contract: sparse layer adjustments honour neutral defaults incl. as_shot = inherit", () => {
  const layer = {
    name: "Layer 1",
    visible: true,
    adjustments: {
      wb: {mode: "as_shot", temp: 7200, tint: 15}, // non-custom resets to 5500/0 -> neutral -> omitted
      exposure: 0,
      contrast: 0,
      curve: {rgb: [[0, 0], [1, 1]], r: null, g: null, b: null},
      hsl: {h: [0, 0, 0, 0, 0, 0, 0, 0], s: [0, 0, 0, 0, 0, 0, 0, 0], l: [0, 0, 0, 0, 0, 0, 0, 0]},
    },
    strokes: [],
  };
  const canon = S.canonical(S.fullParams({layers: [layer]}));
  assert.deepEqual(canon.layers[0].adjustments, {}, "all neutral defaults collapse to {}");
  assert.equal(JSON.stringify(canon), JSON.stringify(MP.normalise({layers: [layer]})));

  // Non-default nested objects written whole; non-custom WB drops temp/tint.
  const l2 = {
    name: "Tint sky",
    visible: false,
    adjustments: {
      wb: {mode: "daylight", temp: 9000, tint: 30},
      curve: {r: [[0, 0], [0.5, 0.7], [1, 1]]},
      hsl: {l: [0, 0, 0, 0, 0, -35, 0, 0]},
    },
    strokes: [{erase: false, size: 0.05, feather: 0.25, points: [[0.2, 0.3], [0.8, 0.3]]}],
  };
  const c2 = S.canonical(S.fullParams({layers: [l2]}));
  assert.deepEqual(c2.layers[0].adjustments.wb, {mode: "daylight", temp: 5500, tint: 0});
  assert.deepEqual(c2.layers[0].adjustments.curve, {rgb: [[0, 0], [1, 1]], r: [[0, 0], [0.5, 0.7], [1, 1]], g: null, b: null});
  assert.deepEqual(c2.layers[0].adjustments.hsl, {h: [0, 0, 0, 0, 0, 0, 0, 0], s: [0, 0, 0, 0, 0, 0, 0, 0], l: [0, 0, 0, 0, 0, -35, 0, 0]});
  assert.deepEqual(Object.keys(c2.layers[0].adjustments), ["wb", "curve", "hsl"]);
  assert.equal(JSON.stringify(c2), JSON.stringify(MP.normalise({layers: [l2]})));
});

test("wire contract: schema.js canonical() matches mock/params.js normalise() across random multi-layer docs", () => {
  const r = rng(2026);
  const pick = (a) => a[Math.floor(r() * a.length)];
  for (let n = 0; n < 150; n++) {
    const p = S.genericDefaults();
    if (r() < 0.5) p.exposure = (r() - 0.5) * 4;
    if (r() < 0.4) p.rotate = pick([0, 90, 180, 270]);
    const layerCount = Math.floor(r() * 5);
    if (layerCount > 0) {
      p.layers = [];
      for (let i = 0; i < layerCount; i++) {
        const adj = S.layerNeutralDefaults();
        if (r() < 0.5) {
          const mode = pick(S.WB_MODES);
          adj.wb = {mode, temp: 2500 + r() * 8000, tint: -50 + r() * 100};
        }
        if (r() < 0.6) adj.exposure = (r() - 0.5) * 6;
        if (r() < 0.4) adj.contrast = Math.round((r() - 0.5) * 200);
        if (r() < 0.4) adj.highlights = Math.round((r() - 0.5) * 200);
        if (r() < 0.4) adj.shadows = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.whites = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.blacks = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.texture = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.clarity = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.dehaze = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.vibrance = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.saturation = Math.round((r() - 0.5) * 200);
        if (r() < 0.3) adj.curve.rgb = [[0, r() * 0.1], [0.5, r()], [1, 0.9 + r() * 0.1]];
        if (r() < 0.3) adj.hsl.s = Array.from({length: 8}, () => Math.round((r() - 0.5) * 200));
        const strokeCount = Math.floor(r() * 4);
        const strokes = [];
        for (let j = 0; j < strokeCount; j++) {
          const ptCount = 1 + Math.floor(r() * 6);
          const points = Array.from({length: ptCount}, () => [r(), r()]);
          strokes.push({erase: r() < 0.3, size: 0.001 + r() * 0.999, feather: r(), points});
        }
        p.layers.push({name: `Layer ${i + 1}`, visible: r() < 0.8, adjustments: adj, strokes});
      }
    }
    assert.equal(S.check(p), null, JSON.stringify(S.check(p)));
    const mine = S.canonical(p);
    const theirs = MP.normalise(mine);
    assert.equal(JSON.stringify(mine), JSON.stringify(theirs), `doc ${n}`);
    assert.equal(JSON.stringify(S.canonical(S.fullParams(mine))), JSON.stringify(mine), `roundtrip ${n}`);
    assert.equal(H.sameEditDoc(mine, theirs), true);
  }
});

test("wire contract validation: UTF-8 name bytes, limits, disallowed adjustment keys, stroke bounds", () => {
  const validLayer = (over = {}) => ({
    name: "Layer 1", visible: true, adjustments: {},
    strokes: [{erase: false, size: 0.1, feather: 0.5, points: [[0.5, 0.5]]}],
    ...over,
  });
  const expectBad = (doc, wantField) => {
    const err = S.check(doc);
    assert.ok(err, `schema.check should reject ${wantField}`);
    assert.equal(err.field, wantField, `schema.check field: got ${err.field}, want ${wantField}`);
    assert.throws(() => MP.parseParams(doc), (e) => e.code === "bad_params" && e.extra?.field === wantField, `mock should reject ${wantField}`);
  };

  // UTF-8 byte length boundary: 63 bytes allowed, 64 rejected; multi-byte UTF-8 measured in bytes!
  const ascii63 = "a".repeat(63);
  const cjk21 = "空".repeat(21); // 21 * 3 = 63 UTF-8 bytes
  assert.equal(S.utf8ByteLength(cjk21), 63);
  assert.equal(S.check({...S.genericDefaults(), layers: [validLayer({name: ascii63})]}), null);
  assert.equal(S.check({...S.genericDefaults(), layers: [validLayer({name: cjk21})]}), null);
  assert.doesNotThrow(() => MP.parseParams({v: 1, layers: [validLayer({name: cjk21})]}));

  expectBad({...S.genericDefaults(), layers: [validLayer({name: ""})]}, "layers[0].name");
  expectBad({...S.genericDefaults(), layers: [validLayer({name: "a".repeat(64)})]}, "layers[0].name");
  expectBad({...S.genericDefaults(), layers: [validLayer({name: "空".repeat(22)})]}, "layers[0].name"); // 66 UTF-8 bytes
  expectBad({...S.genericDefaults(), layers: [validLayer({name: "🎨".repeat(16)})]}, "layers[0].name"); // 64 UTF-8 bytes
  expectBad({...S.genericDefaults(), layers: [validLayer({visible: 1})]}, "layers[0].visible");

  // Disallowed keys inside layer.adjustments (no `v`, no global-only keys!).
  for (const forbidden of ["v", "profile", "look", "crop", "rotate", "flip_h", "lens", "sharpen", "layers"]) {
    expectBad({...S.genericDefaults(), layers: [validLayer({adjustments: {[forbidden]: 1}})]}, `layers[0].adjustments.${forbidden}`);
  }

  // Max 8 layers
  const eight = Array.from({length: 8}, (_, i) => validLayer({name: `L${i + 1}`, strokes: []}));
  assert.equal(S.check({...S.genericDefaults(), layers: eight}), null);
  expectBad({...S.genericDefaults(), layers: [...eight, validLayer({name: "L9", strokes: []})]}, "layers");

  // Stroke bounds
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: "no", size: 0.1, feather: 0.5, points: [[0.5, 0.5]]}]})]}, "layers[0].strokes[0].erase");
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: false, size: 0.0005, feather: 0.5, points: [[0.5, 0.5]]}]})]}, "layers[0].strokes[0].size");
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: false, size: 1.1, feather: 0.5, points: [[0.5, 0.5]]}]})]}, "layers[0].strokes[0].size");
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: false, size: 0.1, feather: -0.1, points: [[0.5, 0.5]]}]})]}, "layers[0].strokes[0].feather");
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: false, size: 0.1, feather: 1.1, points: [[0.5, 0.5]]}]})]}, "layers[0].strokes[0].feather");
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: false, size: 0.1, feather: 0.5, points: []}]})]}, "layers[0].strokes[0].points");
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: false, size: 0.1, feather: 0.5, points: [[-0.01, 0.5]]}]})]}, "layers[0].strokes[0].points[0]");
  expectBad({...S.genericDefaults(), layers: [validLayer({strokes: [{erase: false, size: 0.1, feather: 0.5, points: [[0.5, 1.01]]}]})]}, "layers[0].strokes[0].points[0]");

  // Document-wide stroke (256) and point (8192) limits across multiple layers
  const s128 = Array.from({length: 128}, () => ({erase: false, size: 0.1, feather: 0, points: [[0.5, 0.5]]}));
  assert.equal(S.check({...S.genericDefaults(), layers: [validLayer({strokes: s128}), validLayer({name: "L2", strokes: s128})]}), null);
  expectBad(
    {...S.genericDefaults(), layers: [validLayer({strokes: s128}), validLayer({name: "L2", strokes: [...s128, {erase: false, size: 0.1, feather: 0, points: [[0.5, 0.5]]}]})]},
    "layers[1].strokes",
  );

  const pts4096 = Array.from({length: 4096}, (_, i) => [i / 4096, 0.5]);
  assert.equal(S.check({...S.genericDefaults(), layers: [
    validLayer({strokes: [{erase: false, size: 0.1, feather: 0, points: pts4096}]}),
    validLayer({name: "L2", strokes: [{erase: false, size: 0.1, feather: 0, points: pts4096}]}),
  ]}), null);
  expectBad({...S.genericDefaults(), layers: [
    validLayer({strokes: [{erase: false, size: 0.1, feather: 0, points: pts4096}]}),
    validLayer({name: "L2", strokes: [{erase: false, size: 0.1, feather: 0, points: [...pts4096, [1, 0.5]]}]}),
  ]}, "layers[1].strokes[0].points");
});

test("edit labels from long UTF-8/emoji layer names and undo stay <= 60 code points without lone surrogates", () => {
  const loneSurrogate = /[\uD800-\uDBFF](?![\uDC00-\uDFFF])|(?<![\uD800-\uDBFF])[\uDC00-\uDFFF]/;
  const maxAscii = "a".repeat(63);
  const emojiBoundary = "a".repeat(45) + "🎨"; // "Rename layer: " (14) + 45 + 2 UTF-16 units = 61 UTF-16 units, 60 code points
  const emojiOver = "a".repeat(46) + "🎨";     // 61 code points: must drop whole emoji cleanly
  const cjk63 = "空".repeat(21);               // 63 UTF-8 bytes, 21 code points
  const samples = [
    "",
    `Rename layer: ${maxAscii}`,
    `Rename layer: ${emojiBoundary}`,
    `Rename layer: ${emojiOver}`,
    `Undo: Rename layer: ${emojiBoundary}`,
    `Redo: ${maxAscii}: White balance picker`,
    `Delete ${cjk63}`,
    `${"a".repeat(59)}🎨: Exposure`,
  ];
  for (const s of samples) {
    const got = S.clampEditLabel(s);
    assert.ok(got.length > 0, `label must be non-empty for ${JSON.stringify(s)}`);
    assert.ok(Array.from(got).length <= 60, `exceeded 60 code points: ${Array.from(got).length}`);
    assert.equal(loneSurrogate.test(got), false, `lone surrogate in ${JSON.stringify(got)}`);
  }
  assert.equal(S.clampEditLabel(`Rename layer: ${emojiBoundary}`), `Rename layer: ${emojiBoundary}`, "60 code points incl. emoji kept intact");
  assert.equal(S.clampEditLabel(`Rename layer: ${emojiOver}`), `Rename layer: ${"a".repeat(46)}`, "61st emoji dropped without splitting surrogate");
});

// ---- 2. Geometry alignment across crop + straighten + rotate + flip ----------------------------

test("geometry: developedToUpright ↔ uprightToDeveloped roundtrip & match mock/render geometry across crop/straighten/rotate/flip", () => {
  const sizes = [[6000, 4000], [4000, 6000]];
  const crops = [
    {x: 0, y: 0, w: 1, h: 1, angle: 0},
    {x: 0.15, y: 0.1, w: 0.55, h: 0.65, angle: 12.5},
    {x: 0.2, y: 0.25, w: 0.4, h: 0.5, angle: -18.2},
  ];
  for (const [W, H] of sizes) {
    for (const crop of crops) {
      for (const rotate of [0, 90, 180, 270]) {
        for (const flip_h of [false, true]) {
          const p = S.fullParams({crop, rotate, flip_h});
          const geo = MR.geometry(p, W, H);
          for (const [dx, dy] of [[0, 0], [0.5, 0.5], [0.23, 0.71], [0.9, 0.12], [1, 1]]) {
            const up = G.developedToUpright(dx, dy, p, W, H);
            const out = [0, 0];
            geo(dx, dy, out);
            assert.ok(Math.abs(up.u - out[0]) < 1e-12 && Math.abs(up.v - out[1]) < 1e-12, `mismatch vs render geometry`);
            const back = G.uprightToDeveloped(up.u, up.v, p, W, H);
            assert.ok(Math.abs(back.x - dx) < 1e-11 && Math.abs(back.y - dy) < 1e-11, `inverse mismatch`);
          }
        }
      }
    }
  }
});

// ---- 3. Mask maths, feather smoothstep, sequential paint/erase, simplification ----------------

test("mask maths: shorter uncropped upright side, smoothstep feather, max within stroke, paint/erase sequence", () => {
  // Landscape 6000×4000 -> shorter side is 4000, size=0.2 -> diameter 800px, radius 400px.
  // Horizontally 400px = 400/6000 = 1/15; vertically 400px = 400/4000 = 0.1.
  const hardDab = [{erase: false, size: 0.2, feather: 0, points: [[0.5, 0.5]]}];
  assert.equal(M.evaluateMaskAtUpright(hardDab, 0.5, 0.5, 6000, 4000), 1);
  assert.equal(M.evaluateMaskAtUpright(hardDab, 0.5 + 399 / 6000, 0.5, 6000, 4000), 1);
  assert.equal(M.evaluateMaskAtUpright(hardDab, 0.5 + 401 / 6000, 0.5, 6000, 4000), 0);
  assert.equal(M.evaluateMaskAtUpright(hardDab, 0.5, 0.5 + 399 / 4000, 6000, 4000), 1);
  assert.equal(M.evaluateMaskAtUpright(hardDab, 0.5, 0.5 + 401 / 4000, 6000, 4000), 0);

  // Portrait 4000×6000 -> shorter side is STILL 4000 (radius 400px -> 0.1 horizontally, 1/15 vertically).
  assert.equal(M.evaluateMaskAtUpright(hardDab, 0.5 + 399 / 4000, 0.5, 4000, 6000), 1);
  assert.equal(M.evaluateMaskAtUpright(hardDab, 0.5, 0.5 + 401 / 6000, 4000, 6000), 0);

  // Feather = 1: soft all the way from r=0 (alpha=1) to r=1 (alpha=0), smoothstep(0.5) = 0.5.
  const softDab = [{erase: false, size: 0.2, feather: 1, points: [[0.5, 0.5]]}];
  assert.equal(M.evaluateMaskAtUpright(softDab, 0.5, 0.5, 4000, 4000), 1);
  assert.ok(Math.abs(M.evaluateMaskAtUpright(softDab, 0.5 + 0.05, 0.5, 4000, 4000) - 0.5) < 1e-6, "half-radius smoothstep = 0.5");
  // At r = 0.25: 1 - (0.25^2 * (3 - 0.5)) = 1 - 0.15625 = 0.84375.
  assert.ok(Math.abs(M.evaluateMaskAtUpright(softDab, 0.5 + 0.025, 0.5, 4000, 4000) - 0.84375) < 1e-6);

  // Feather = 0.5: solid core up to r = 0.5, smoothstep from r = 0.5 to r = 1.0 (midpoint r=0.75 -> 0.5).
  const midDab = [{erase: false, size: 0.2, feather: 0.5, points: [[0.5, 0.5]]}];
  assert.equal(M.evaluateMaskAtUpright(midDab, 0.5 + 0.05, 0.5, 4000, 4000), 1);
  assert.ok(Math.abs(M.evaluateMaskAtUpright(midDab, 0.5 + 0.075, 0.5, 4000, 4000) - 0.5) < 1e-6);

  // Connected segment & max coverage within stroke (self-overlapping stroke stays at max, never sums).
  const cross = [{erase: false, size: 0.2, feather: 1, points: [[0.2, 0.5], [0.8, 0.5], [0.2, 0.5]]}];
  const atMidOff = M.evaluateMaskAtUpright(cross, 0.5, 0.5 + 0.05, 4000, 4000);
  assert.ok(Math.abs(atMidOff - 0.5) < 1e-6, "overlapping segments take max, not sum");

  // Sequential paint -> erase *(1 - alpha) -> re-paint max.
  const seq = [
    {erase: false, size: 0.4, feather: 0, points: [[0.5, 0.5]]},       // covers 0.5,0.5 with 1.0
    {erase: true, size: 0.2, feather: 1, points: [[0.5, 0.5]]},        // at r=0.5 (0.55,0.5) erase alpha=0.5 -> 1*(1-0.5)=0.5; at center -> 0
    {erase: false, size: 0.05, feather: 0, points: [[0.5, 0.5]]},      // re-paints center back to 1.0
  ];
  assert.equal(M.evaluateMaskAtUpright(seq, 0.5, 0.5, 4000, 4000), 1, "re-paint restores erased center");
  assert.ok(Math.abs(M.evaluateMaskAtUpright(seq, 0.5 + 0.05, 0.5, 4000, 4000) - 0.5) < 1e-6, "feathered erase multiplies by 1 - alpha");
  assert.equal(M.evaluateMaskAtUpright(seq, 0.5 + 0.15, 0.5, 4000, 4000), 1, "outside erase radius stays 1");
});

test("affine bbox rasteriser agrees with point-by-point evaluateMaskAtUpright under crop + straighten + rotate + flip", () => {
  const W = 600;
  const H = 400;
  const p = S.fullParams({crop: {x: 0.1, y: 0.12, w: 0.65, h: 0.7, angle: 11}, rotate: 90, flip_h: true});
  const strokes = [
    {erase: false, size: 0.25, feather: 0.6, points: [[0.25, 0.3], [0.55, 0.45], [0.7, 0.7]]},
    {erase: true, size: 0.12, feather: 0.4, points: [[0.5, 0.45]]},
  ];
  const gw = 64;
  const gh = 48;
  const affine = M.computeAffineGrid(gw, gh, (gx, gy) => {
    const u = G.developedToUpright(gx / gw, gy / gh, p, W, H);
    return [u.u * W, u.v * H];
  });
  const grid = M.rasterizeStrokes(strokes, affine, W, H);
  let maxErr = 0;
  let nonZero = 0;
  for (let j = 0; j < gh; j++) {
    for (let i = 0; i < gw; i++) {
      const u = G.developedToUpright((i + 0.5) / gw, (j + 0.5) / gh, p, W, H);
      const exact = M.evaluateMaskAtUpright(strokes, u.u, u.v, W, H);
      const got = grid[j * gw + i];
      if (exact > 0) nonZero++;
      const err = Math.abs(got - exact);
      if (err > maxErr) maxErr = err;
    }
  }
  assert.ok(nonZero > 50, `expected painted pixels, got ${nonZero}`);
  assert.ok(maxErr < 1e-5, `rasteriser drifted from exact evaluator by ${maxErr}`);
});

test("path simplification: reduces dense curves, preserves dabs, clamps to [0,1] and obeys tight point budgets", () => {
  // Single dab and tiny jitter collapse to 1 point.
  assert.deepEqual(M.simplifyStrokePoints([[0.5, 0.5]], {W: 4000, H: 3000, size: 0.1}), [[0.5, 0.5]]);
  assert.equal(M.simplifyStrokePoints([[0.5, 0.5], [0.50001, 0.50001]], {W: 4000, H: 3000, size: 0.1}).length, 1);

  // Dense 300-point gentle arc simplifies dramatically while keeping endpoints and shape.
  const arc = Array.from({length: 300}, (_, i) => {
    const t = i / 299;
    return [0.1 + 0.8 * t, 0.5 + 0.2 * Math.sin(t * Math.PI)];
  });
  const simp = M.simplifyStrokePoints(arc, {W: 4000, H: 3000, size: 0.08});
  assert.ok(simp.length >= 4 && simp.length < 30, `expected compact polyline, got ${simp.length}`);
  assert.deepEqual(simp[0], [S.f32(arc[0][0]), S.f32(arc[0][1])]);
  assert.deepEqual(simp.at(-1), [S.f32(arc.at(-1)[0]), S.f32(arc.at(-1)[1])]);

  // Tight remaining point budget forces adaptive simplification cleanly within cap.
  for (const cap of [1, 2, 5, 12]) {
    const capped = M.simplifyStrokePoints(arc, {W: 4000, H: 3000, size: 0.01, maxPoints: cap});
    assert.ok(capped.length >= 1 && capped.length <= cap, `cap ${cap}: got ${capped.length}`);
  }

  // Out-of-bounds raw coordinates clamp strictly into [0, 1].
  const clamped = M.simplifyStrokePoints([[-0.2, 1.3], [0.5, 0.5], [1.4, -0.1]], {W: 1000, H: 1000, size: 0.1});
  for (const [x, y] of clamped) assert.ok(x >= 0 && x <= 1 && y >= 0 && y <= 1);
});

// ---- 4. Photo-local rules & edit storage / mock renderer roundtrip -----------------------------

test("layers are photo-local: pasteGroups, pickGroups, stripLayers, Sync and Presets never copy layers and preserve target layers", async () => {
  const srcLayer = {name: "Source Sky", visible: true, adjustments: S.fullLayerAdjustments({exposure: -1.5}), strokes: [{erase: false, size: 0.2, feather: 0.5, points: [[0.5, 0.2]]}]};
  const dstLayer = {name: "Target Face", visible: true, adjustments: S.fullLayerAdjustments({shadows: 40}), strokes: [{erase: false, size: 0.15, feather: 0.7, points: [[0.4, 0.6]]}]};

  const src = S.fullParams({exposure: 1.2, contrast: 30, layers: [srcLayer]});
  const dst = S.fullParams({exposure: -0.4, saturation: 15, layers: [dstLayer]});

  const pasted = S.pasteGroups(dst, src, ["tone"]);
  assert.equal(pasted.exposure, 1.2);
  assert.equal(pasted.contrast, 30);
  assert.equal(pasted.saturation, 15);
  assert.deepEqual(S.canonical(pasted).layers, S.canonical(dst).layers, "pasteGroups preserves target layers and drops source layers");

  const picked = S.pickGroups(src, ["tone", "color"]);
  assert.equal("layers" in picked, false, "pickGroups never includes layers");
  assert.equal("layers" in S.stripLayers(src), false, "stripLayers omits layers");

  // beforeParams omits layers while preserving geometry.
  const cropped = S.fullParams({exposure: 1.5, crop: {x: 0.1, y: 0.1, w: 0.7, h: 0.7, angle: 5}, rotate: 90, layers: [srcLayer]});
  const before = S.beforeParams(cropped, S.GENERIC_DEFAULTS);
  assert.equal("layers" in before, false, "beforeParams omits layers");
  assert.equal(before.rotate, 90);
  assert.equal(before.crop.angle, 5);

  // withTreatment preserves layers LAST.
  for (const treatment of [S.CAMERA_BW, S.CAMERA_COLOR]) {
    const treated = S.withTreatment(src, treatment);
    assert.equal(treated.saturation, treatment.saturation);
    assert.equal(Object.keys(treated).at(-1), "layers");
    assert.deepEqual(S.canonical(treated).layers, S.canonical(src).layers);
  }

  // Mock API: PUT/GET edit roundtrip, POST /api/edits/paste (Sync), POST /api/presets.
  const mock = await createMock({assets: 30, speed: 50});
  const req = async (method, path, body) => {
    const r = await mock.fetch(path, {method, headers: {"X-OKPhotos": "1", "Content-Type": "application/json"}, body: body ? JSON.stringify(body) : undefined});
    const data = await r.json();
    assert.equal(r.status, 200, `${method} ${path}: ${r.status} ${JSON.stringify(data)}`);
    return data;
  };
  try {
    const rawIds = (await req("GET", "/api/assets/ids?kind=raw")).ids.slice(0, 2);
    const [aId, bId] = rawIds;
    const srcCanon = S.canonical(src);
    const dstCanon = S.canonical(dst);
    await req("PUT", `/api/assets/${aId}/edit`, {params: srcCanon, label: "Source layer"});
    await req("PUT", `/api/assets/${bId}/edit`, {params: dstCanon, label: "Target layer"});
    const gotA = await req("GET", `/api/assets/${aId}/edit`);
    assert.equal(JSON.stringify(gotA.params), JSON.stringify(srcCanon), "GET/PUT roundtrip exact");

    // Sync tone from aId to bId: updates bId's tone, preserves bId's Target Face layer, never copies Source Sky!
    await req("POST", "/api/edits/paste", {from: aId, to: [bId], groups: ["tone"]});
    const gotB = await req("GET", `/api/assets/${bId}/edit`);
    assert.equal(gotB.params.exposure, 1.2);
    assert.equal(gotB.params.contrast, 30);
    assert.deepEqual(gotB.params.layers, dstCanon.layers, "Sync preserves target layers");

    // Save preset from document with layers: preset never stores layers.
    const pr = await req("POST", "/api/presets", {name: "Layer test preset", groups: ["tone"], params: srcCanon});
    assert.equal("layers" in pr.preset.params, false, "Preset never stores layers");
  } finally {
    mock.control.dispose();
  }
});

test("mock renderer: visible layer modifies only masked region, respects visibility, erase, feather, stacking and crop/rotate/flip alignment", () => {
  const W = 400;
  const H = 300;
  const base = MR.buildBase(W, H, 0);
  const view = {x: 0, y: 0, w: 1, h: 1, out_w: 100, out_h: 75, flags: []};
  const pxAt = (buf, i, j, ow = 100) => {
    const o = (j * ow + i) * 4;
    return [buf[o], buf[o + 1], buf[o + 2]];
  };

  const plain = MR.renderFrame(S.genericDefaults(), {W, H, view, base});
  const withLayer = S.fullParams({
    layers: [{
      name: "Bright Spot",
      visible: true,
      adjustments: {exposure: 2.0},
      strokes: [{erase: false, size: 0.25, feather: 0.5, points: [[0.25, 0.35]]}],
    }],
  });
  const rendered = MR.renderFrame(withLayer, {W, H, view, base});

  // Inside painted spot (u=0.25, v=0.35 -> i=25, j=26): visibly brighter!
  const insidePlain = pxAt(plain, 25, 26);
  const insideLayer = pxAt(rendered, 25, 26);
  assert.ok(insideLayer[0] > insidePlain[0] + 20, `expected brightened masked pixel: ${insidePlain} -> ${insideLayer}`);

  // Outside painted spot (u=0.8, v=0.8 -> i=80, j=60): bit-identical to Base!
  assert.deepEqual(pxAt(rendered, 80, 60), pxAt(plain, 80, 60), "unmasked pixel untouched");

  // Hidden layer (visible: false): entire frame identical to Base!
  const hidden = S.fullParams({...withLayer, layers: [{...withLayer.layers[0], visible: false}]});
  assert.deepEqual(MR.renderFrame(hidden, {W, H, view, base}), plain, "hidden layer renders identical to Base");

  // Erase stroke over center removes effect at center!
  const erased = S.fullParams({
    layers: [{
      ...withLayer.layers[0],
      strokes: [
        ...withLayer.layers[0].strokes,
        {erase: true, size: 0.12, feather: 0, points: [[0.25, 0.35]]},
      ],
    }],
  });
  const erasedBuf = MR.renderFrame(erased, {W, H, view, base});
  assert.deepEqual(pxAt(erasedBuf, 25, 26), insidePlain, "erased center matches Base");

  // After crop + straighten + rotate 90 + flip_h: upright point (0.25, 0.35) moves to a new developed coordinate;
  // verify the rendered brightening follows that exact transformed coordinate!
  const geomEdit = S.fullParams({
    crop: {x: 0.1, y: 0.1, w: 0.6, h: 0.6, angle: 10},
    rotate: 90,
    flip_h: true,
    layers: withLayer.layers,
  });
  const geomPlain = S.fullParams({crop: geomEdit.crop, rotate: 90, flip_h: true});
  const devPt = G.uprightToDeveloped(0.25, 0.35, geomEdit, W, H);
  const gView = {x: 0, y: 0, w: 1, h: 1, out_w: 90, out_h: 120, flags: []};
  const gPlainBuf = MR.renderFrame(geomPlain, {W, H, view: gView, base});
  const gLayerBuf = MR.renderFrame(geomEdit, {W, H, view: gView, base});
  const ti = Math.min(89, Math.max(0, Math.floor(devPt.x * 90)));
  const tj = Math.min(119, Math.max(0, Math.floor(devPt.y * 120)));
  const gp = pxAt(gPlainBuf, ti, tj, 90);
  const gl = pxAt(gLayerBuf, ti, tj, 90);
  assert.ok(gl[0] > gp[0] + 20, `mask stayed aligned after crop+angle+rotate+flip: ${gp} -> ${gl}`);
});

test("local brush layer presence (texture, clarity, dehaze): schema order, validation, masked rendering, visibility, erase & photo-local sync", async () => {
  // Sparse canonical key ordering: curve -> texture -> clarity -> dehaze -> vibrance
  const orderedDoc = S.fullParams({
    layers: [{
      name: "Detail mask",
      visible: true,
      adjustments: {
        vibrance: 10,
        dehaze: -25,
        clarity: 40,
        texture: 60,
        curve: {rgb: [[0, 0], [0.5, 0.55], [1, 1]]},
      },
      strokes: [{erase: false, size: 0.35, feather: 0.2, points: [[0.5, 0.7]]}],
    }],
  });
  const canon = S.canonical(orderedDoc);
  assert.deepEqual(Object.keys(canon.layers[0].adjustments), ["curve", "texture", "clarity", "dehaze", "vibrance"]);
  assert.equal(JSON.stringify(canon), JSON.stringify(MP.normalise(canon)));
  assert.equal(S.hasLayerAdjustments(S.fullLayerAdjustments({texture: 10})), true);
  assert.equal(S.hasLayerAdjustments(S.fullLayerAdjustments({clarity: -5})), true);
  assert.equal(S.hasLayerAdjustments(S.fullLayerAdjustments({dehaze: 20})), true);
  assert.equal(S.hasLayerAdjustments(S.fullLayerAdjustments({texture: 0, clarity: 0, dehaze: 0})), false);

  // Validation rejects out-of-range layer presence values identically in schema.js and mock/params.js.
  for (const key of ["texture", "clarity", "dehaze"]) {
    const badDoc = {...S.genericDefaults(), layers: [{name: "L1", visible: true, adjustments: {[key]: 120}, strokes: []}]};
    assert.equal(S.check(badDoc).field, `layers[0].adjustments.${key}`);
    assert.throws(() => MP.parseParams(badDoc), (e) => e.code === "bad_params" && e.extra?.field === `layers[0].adjustments.${key}`);
  }

  // Mock rendering: each local presence control modifies masked pixels while leaving unmasked pixels bit-identical.
  const W = 400;
  const H = 300;
  const base = MR.buildBase(W, H, 0);
  const view = {x: 0, y: 0, w: 1, h: 1, out_w: 120, out_h: 90, flags: []};
  const plain = MR.renderFrame(S.genericDefaults(), {W, H, view, base});
  const regionDiff = (a, b, x0, y0, x1, y1) => {
    let sum = 0;
    let count = 0;
    for (let j = y0; j <= y1; j++) {
      for (let i = x0; i <= x1; i++) {
        const o = (j * view.out_w + i) * 4;
        sum += Math.abs(a[o] - b[o]) + Math.abs(a[o + 1] - b[o + 1]) + Math.abs(a[o + 2] - b[o + 2]);
        count += 3;
      }
    }
    return sum / count;
  };
  // Mask over colour patches + striped ground around (0.45, 0.72), leaving top-right sky (0.85, 0.15) unmasked.
  for (const adj of [{texture: 90}, {clarity: 90}, {dehaze: 80}, {dehaze: -80}, {exposure: 0.5, clarity: 60, dehaze: 40}]) {
    const doc = S.fullParams({
      layers: [{
        name: "Presence layer",
        visible: true,
        adjustments: adj,
        strokes: [{erase: false, size: 0.35, feather: 0.25, points: [[0.45, 0.72]]}],
      }],
    });
    const out = MR.renderFrame(doc, {W, H, view, base});
    const inside = regionDiff(out, plain, 38, 56, 68, 74);
    const outside = regionDiff(out, plain, 96, 6, 114, 22);
    assert.ok(inside > 0.5, `layer ${JSON.stringify(adj)} modified masked region (diff=${inside})`);
    assert.equal(outside, 0, `layer ${JSON.stringify(adj)} left unmasked pixels bit-identical`);

    const hidden = S.fullParams({...doc, layers: [{...doc.layers[0], visible: false}]});
    assert.deepEqual(MR.renderFrame(hidden, {W, H, view, base}), plain, `hidden layer ${JSON.stringify(adj)} matches Base`);
  }

  // Mock API: syncing presence group copies texture/clarity/dehaze without touching vibrance/saturation or target layers.
  const mock = await createMock({assets: 20, speed: 50});
  const req = async (method, path, body) => {
    const r = await mock.fetch(path, {method, headers: {"X-OKPhotos": "1", "Content-Type": "application/json"}, body: body ? JSON.stringify(body) : undefined});
    const data = await r.json();
    assert.equal(r.status, 200, `${method} ${path}: ${r.status} ${JSON.stringify(data)}`);
    return data;
  };
  try {
    const [aId, bId] = (await req("GET", "/api/assets/ids?kind=raw")).ids.slice(0, 2);
    const srcEdit = S.canonical(S.fullParams({texture: 25, clarity: 30, dehaze: 15, vibrance: 50, layers: orderedDoc.layers}));
    const dstLayer = {name: "Keep me", visible: true, adjustments: {dehaze: -20}, strokes: [{erase: false, size: 0.2, feather: 0.5, points: [[0.3, 0.3]]}]};
    const dstEdit = S.canonical(S.fullParams({vibrance: -40, saturation: 12, layers: [dstLayer]}));
    await req("PUT", `/api/assets/${aId}/edit`, {params: srcEdit, label: "Presence edit"});
    await req("PUT", `/api/assets/${bId}/edit`, {params: dstEdit, label: "Target edit"});
    await req("POST", "/api/edits/paste", {from: aId, to: [bId], groups: ["presence"]});
    const gotB = await req("GET", `/api/assets/${bId}/edit`);
    assert.equal(gotB.params.texture, 25);
    assert.equal(gotB.params.clarity, 30);
    assert.equal(gotB.params.dehaze, 15);
    assert.equal(gotB.params.vibrance, -40, "presence sync preserved target vibrance");
    assert.equal(gotB.params.saturation, 12, "presence sync preserved target saturation");
    assert.deepEqual(gotB.params.layers, dstEdit.layers, "presence sync preserved target layers");

    const pr = await req("POST", "/api/presets", {name: "Crisp presence", groups: ["presence"], params: srcEdit});
    assert.deepEqual(pr.preset.params, {v: 1, texture: 25, clarity: 30, dehaze: 15});
  } finally {
    mock.control.dispose();
  }
});

test("new selective-editing modules stay CSP-clean (no eval, innerHTML, or style attribute injection)", () => {
  for (const rel of [
    "modules/develop/schema.js",
    "modules/develop/geometry.js",
    "modules/develop/mask.js",
    "modules/develop/brush-tool.js",
    "modules/develop/layers.js",
    "modules/develop/panels.js",
    "modules/develop.js",
  ]) {
    const src = readFileSync(join(STATIC, rel), "utf8");
    assert.ok(!/\beval\(|new Function\(|setTimeout\(\s*["'`]|innerHTML\s*=|setAttribute\(\s*["']style/.test(src), `CSP-unsafe construct in ${rel}`);
  }
});
