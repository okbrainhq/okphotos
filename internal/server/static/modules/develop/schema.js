// modules/develop/schema.js - the develop parameters of docs/PARAMS.md as data, plus the pure
// helpers the Develop module needs to hold, compare and send them. No DOM: unit-tested under
// Node (tests/ui/develop.test.mjs), which also checks every row below against the table of
// PARAMS.md section 2 and the document of section 1, so the two cannot drift apart.
//
// The right-hand panels are generated from PARAMS: each row names its panel and section, its
// control (slider, select, checkbox, curve, bands, crop) and its display metadata. A row that is
// added here appears in the UI without further code, as long as its control kind exists.

// ---- the table ------------------------------------------------------------------------------

export const WB_MODES = ["as_shot", "auto", "custom", "daylight", "cloudy", "shade", "tungsten", "fluorescent", "flash"];
export const WB_LABELS = {as_shot: "As shot", auto: "Auto", custom: "Custom", daylight: "Daylight", cloudy: "Cloudy", shade: "Shade", tungsten: "Tungsten", fluorescent: "Fluorescent", flash: "Flash"};
// PARAMS.md section 3: the fixed presets, [temp, tint].
export const WB_PRESETS = {daylight: [5500, 10], cloudy: [6500, 10], shade: [7500, 10], tungsten: [2850, 0], fluorescent: [3800, 21], flash: [5500, 0]};
export const LOOKS = ["standard", "neutral", "linear"];
// PARAMS.md section 4.
export const HSL_BANDS = ["red", "orange", "yellow", "green", "aqua", "blue", "purple", "magenta"];
export const HSL_SWATCH = ["#ff0000", "#ff8000", "#ffff00", "#00ff00", "#00ffff", "#0000ff", "#8000ff", "#ff00ff"];

const signed = (digits) => (v) => {
  const s = Number(v).toFixed(digits);
  return Number(s) > 0 ? `+${s}` : Number(s) === 0 ? (0).toFixed(digits) : s;
};
const plain = (digits) => (v) => Number(v).toFixed(digits);

// One row per field of PARAMS.md section 2. `def` is the generic default; min/max the inclusive
// range. UI metadata: panel, section, label, control, step (drag resolution), nudge (arrow key;
// Shift+arrow is 10 nudges), fmt (number shown), scale ("mired" for temperature).
export const PARAMS = [
  {key: "v", type: "int", values: [1], def: 1, control: null},
  {key: "profile", type: "string", def: "auto", control: null, panel: "basic", label: "Profile"},
  {key: "look", type: "enum", values: LOOKS, def: "standard", control: null, panel: "basic", label: "Look", group: "profile"},
  {key: "wb.mode", type: "enum", values: WB_MODES, def: "as_shot", control: "wb-mode", panel: "basic", section: "White balance", label: "WB"},
  {key: "wb.temp", type: "number", min: 2000, max: 50000, def: 5500, control: "slider", panel: "basic", section: "White balance", label: "Temp", step: 10, nudge: 50, fmt: (v) => `${Math.round(v)} K`, scale: "mired", track: "temp"},
  {key: "wb.tint", type: "number", min: -150, max: 150, def: 0, control: "slider", panel: "basic", section: "White balance", label: "Tint", step: 1, nudge: 1, fmt: signed(0), track: "tint"},
  {key: "exposure", type: "number", min: -5, max: 5, def: 0, control: "slider", panel: "basic", section: "Tone", label: "Exposure", step: 0.01, nudge: 0.05, fmt: signed(2)},
  {key: "contrast", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Tone", label: "Contrast", step: 1, nudge: 1, fmt: signed(0)},
  {key: "highlights", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Tone", label: "Highlights", step: 1, nudge: 1, fmt: signed(0)},
  {key: "shadows", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Tone", label: "Shadows", step: 1, nudge: 1, fmt: signed(0)},
  {key: "whites", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Tone", label: "Whites", step: 1, nudge: 1, fmt: signed(0)},
  {key: "blacks", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Tone", label: "Blacks", step: 1, nudge: 1, fmt: signed(0)},
  {key: "curve.rgb", type: "curve", def: [[0, 0], [1, 1]], control: "curve", panel: "curve", label: "RGB"},
  {key: "curve.r", type: "curve", nullable: true, def: null, control: "curve", panel: "curve", label: "Red"},
  {key: "curve.g", type: "curve", nullable: true, def: null, control: "curve", panel: "curve", label: "Green"},
  {key: "curve.b", type: "curve", nullable: true, def: null, control: "curve", panel: "curve", label: "Blue"},
  {key: "texture", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Presence", label: "Texture", step: 1, nudge: 1, fmt: signed(0)},
  {key: "clarity", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Presence", label: "Clarity", step: 1, nudge: 1, fmt: signed(0)},
  {key: "dehaze", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Presence", label: "Dehaze", step: 1, nudge: 1, fmt: signed(0)},
  {key: "vibrance", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Presence", label: "Vibrance", step: 1, nudge: 1, fmt: signed(0)},
  {key: "saturation", type: "number", min: -100, max: 100, def: 0, control: "slider", panel: "basic", section: "Presence", label: "Saturation", step: 1, nudge: 1, fmt: signed(0)},
  {key: "hsl.h", type: "bands", length: 8, min: -100, max: 100, def: [0, 0, 0, 0, 0, 0, 0, 0], control: "bands", panel: "hsl", label: "Hue", step: 1, nudge: 1, fmt: signed(0)},
  {key: "hsl.s", type: "bands", length: 8, min: -100, max: 100, def: [0, 0, 0, 0, 0, 0, 0, 0], control: "bands", panel: "hsl", label: "Saturation", step: 1, nudge: 1, fmt: signed(0)},
  {key: "hsl.l", type: "bands", length: 8, min: -100, max: 100, def: [0, 0, 0, 0, 0, 0, 0, 0], control: "bands", panel: "hsl", label: "Luminance", step: 1, nudge: 1, fmt: signed(0)},
  {key: "crop.x", type: "number", min: 0, max: 1, def: 0, control: "crop", panel: "crop"},
  {key: "crop.y", type: "number", min: 0, max: 1, def: 0, control: "crop", panel: "crop"},
  {key: "crop.w", type: "number", min: 0.01, max: 1, def: 1, control: "crop", panel: "crop"},
  {key: "crop.h", type: "number", min: 0.01, max: 1, def: 1, control: "crop", panel: "crop"},
  {key: "crop.angle", type: "number", min: -45, max: 45, def: 0, control: "slider", panel: "crop", section: "Straighten", label: "Angle", step: 0.1, nudge: 0.1, fmt: (v) => `${signed(1)(v)}°`},
  {key: "rotate", type: "enum", values: [0, 90, 180, 270], def: 0, control: "crop", panel: "crop"},
  {key: "flip_h", type: "bool", def: false, control: "crop", panel: "crop"},
  {key: "lens.distortion", type: "bool", def: true, control: "lens", panel: "lens", label: "Distortion"},
  {key: "lens.vignette", type: "bool", def: true, control: "lens", panel: "lens", label: "Vignetting"},
  {key: "lens.ca", type: "bool", def: true, control: "lens", panel: "lens", label: "Chromatic aberration"},
  {key: "sharpen.amount", type: "number", min: 0, max: 150, def: 40, control: "slider", panel: "detail", section: "Sharpening", label: "Amount", step: 1, nudge: 1, fmt: plain(0)},
  {key: "sharpen.radius", type: "number", min: 0.5, max: 3, def: 1, control: "slider", panel: "detail", section: "Sharpening", label: "Radius", step: 0.1, nudge: 0.1, fmt: plain(1)},
];
export const PARAM = Object.fromEntries(PARAMS.map((p) => [p.key, p]));

// The right-hand panels, in order. Their content is the PARAMS rows that name them.
export const PANELS = [
  {id: "basic", title: "Basic"},
  {id: "curve", title: "Tone Curve"},
  {id: "hsl", title: "HSL"},
  {id: "crop", title: "Crop"},
  {id: "lens", title: "Lens Corrections"},
  {id: "detail", title: "Detail"},
];

// API.md 6.5: every top-level key belongs to exactly one group.
export const GROUPS = {
  profile: ["profile", "look"], wb: ["wb"], tone: ["exposure", "contrast", "highlights", "shadows", "whites", "blacks"],
  curve: ["curve"], presence: ["texture", "clarity", "dehaze"], color: ["vibrance", "saturation"], hsl: ["hsl"], crop: ["crop", "rotate", "flip_h"],
  lens: ["lens"], sharpen: ["sharpen"],
};
export const GROUP_LABELS = {
  profile: "Profile", wb: "White balance", tone: "Tone", curve: "Tone curve",
  presence: "Presence", color: "Color", hsl: "HSL", crop: "Crop, rotate and flip",
  lens: "Lens corrections", sharpen: "Sharpening",
};
export const GROUP_HINTS = {
  presence: "Texture, Clarity, Dehaze",
  color: "Vibrance, Saturation",
};
export const GROUP_NAMES = Object.keys(GROUPS);
export const groupOfTop = (top) => GROUP_NAMES.find((g) => GROUPS[g].includes(top)) || null;
export const groupOf = (key) => groupOfTop(String(key).split(".")[0]);

const TOP_KEYS = ["v", "profile", "look", "wb", "exposure", "contrast", "highlights", "shadows", "whites", "blacks", "curve", "texture", "clarity", "dehaze", "vibrance", "saturation", "hsl", "crop", "rotate", "flip_h", "lens", "sharpen"];
const NESTED = new Set(["wb", "curve", "hsl", "crop", "lens", "sharpen"]);
const NESTED_SUBKEYS = {
  wb: new Set(["mode", "temp", "tint"]),
  curve: new Set(["rgb", "r", "g", "b"]),
  hsl: new Set(["h", "s", "l"]),
  crop: new Set(["x", "y", "w", "h", "angle"]),
  lens: new Set(["distortion", "vignette", "ca"]),
  sharpen: new Set(["amount", "radius"]),
};

// Selective Develop layers (shared wire contract): optional top-level `layers` array LAST
// (omitted when empty, even in full form), bottom-first, max 8.
export const LAYER_LIMITS = Object.freeze({
  maxLayers: 8,
  maxNameBytes: 63,
  maxStrokes: 256,
  maxPoints: 8192,
  minSize: 0.001,
  maxSize: 1,
  minFeather: 0,
  maxFeather: 1,
});
export const LAYER_KEYS = ["name", "visible", "adjustments", "strokes"];
export const STROKE_KEYS = ["erase", "size", "feather", "points"];
export const LAYER_ADJ_KEYS = ["wb", "exposure", "contrast", "highlights", "shadows", "whites", "blacks", "curve", "texture", "clarity", "dehaze", "vibrance", "saturation", "hsl"];
export const LAYER_ADJ_SET = new Set(LAYER_ADJ_KEYS);
const LAYER_NESTED = new Set(["wb", "curve", "hsl"]);
const LAYER_PARAMS = PARAMS.filter((p) => LAYER_ADJ_SET.has(p.key.split(".")[0]));
export const isLocalParamKey = (key) => LAYER_ADJ_SET.has(String(key).split(".")[0]);

const utf8Encoder = new TextEncoder();
export const utf8ByteLength = (str) => utf8Encoder.encode(String(str)).length;

// Edit history labels in PUT /api/assets/{id}/edit are capped at 60 Unicode code points (runes)
// and must be non-empty. Slice by code points so astral characters (emoji) are never split into
// invalid lone surrogates.
export const MAX_EDIT_LABEL_CHARS = 60;
export function clampEditLabel(label, max = MAX_EDIT_LABEL_CHARS) {
  const s = String(label || "Edit");
  const chars = Array.from(s);
  const out = chars.length > max ? chars.slice(0, max).join("") : s;
  return out || "Edit";
}

// ---- defaults --------------------------------------------------------------------------------

export const clone = (v) => (v === undefined ? undefined : JSON.parse(JSON.stringify(v)));

function deepFreeze(o) {
  if (o && typeof o === "object") { Object.values(o).forEach(deepFreeze); Object.freeze(o); }
  return o;
}

function buildDefaults() {
  const out = {};
  for (const p of PARAMS) setPath(out, p.key, clone(p.def));
  const ordered = {};
  for (const k of TOP_KEYS) ordered[k] = out[k];
  return ordered;
}

function buildLayerDefaults() {
  const out = {};
  for (const p of LAYER_PARAMS) setPath(out, p.key, clone(p.def));
  const ordered = {};
  for (const k of LAYER_ADJ_KEYS) ordered[k] = out[k];
  return ordered;
}

// The generic defaults: PARAMS.md section 1, key order included. `layers` is omitted when empty.
export const GENERIC_DEFAULTS = deepFreeze(buildDefaults());
export const genericDefaults = () => clone(GENERIC_DEFAULTS);

// Neutral defaults for a selective layer's adjustments (no `v`, `wb.mode = "as_shot"` means inherit).
export const LAYER_NEUTRAL_DEFAULTS = deepFreeze(buildLayerDefaults());
export const layerNeutralDefaults = () => clone(LAYER_NEUTRAL_DEFAULTS);

export const layersOf = (p) => (Array.isArray(p?.layers) ? p.layers : []);

export function nextLayerName(p) {
  const used = new Set(layersOf(p).map((l) => String(l?.name || "")));
  for (let n = 1; n <= 99; n++) {
    const candidate = `Layer ${n}`;
    if (!used.has(candidate)) return candidate;
  }
  return `Layer ${layersOf(p).length + 1}`;
}

export function createLayer(name = "Layer 1") {
  return {
    name,
    visible: true,
    adjustments: layerNeutralDefaults(),
    strokes: [],
  };
}

// ---- paths ----------------------------------------------------------------------------------

export function getPath(obj, key) {
  let cur = obj;
  for (const part of String(key).split(".")) {
    if (cur == null) return undefined;
    cur = cur[part];
  }
  return cur;
}

export function setPath(obj, key, value) {
  const parts = String(key).split(".");
  let cur = obj;
  for (let i = 0; i < parts.length - 1; i++) {
    if (cur[parts[i]] == null || typeof cur[parts[i]] !== "object") cur[parts[i]] = {};
    cur = cur[parts[i]];
  }
  cur[parts[parts.length - 1]] = value;
  return obj;
}

// ---- numbers -----------------------------------------------------------------------------------

// The shortest decimal that reads back as the same 32-bit float (PARAMS.md 5): the server holds
// numbers as float32, so the client rounds the same way to compare documents byte for byte.
export function f32(x) {
  const f = Math.fround(x);
  if (f === 0) return 0;
  for (let p = 1; p <= 9; p++) {
    const s = Number(f.toPrecision(p));
    if (Math.fround(s) === f) return s;
  }
  return f;
}

export function clampTo(p, v) {
  const row = typeof p === "string" ? PARAM[p] : p;
  return Math.min(row.max, Math.max(row.min, v));
}

// Round to the control's resolution (and keep it in range). Used for dragged values only;
// typed values are kept as typed.
export function quantise(row, v) {
  const step = row.step || 0;
  let q = step ? Math.round(v / step) * step : v;
  q = Number(q.toFixed(6));
  return clampTo(row, q);
}

// ---- documents ----------------------------------------------------------------------------------

const isObj = (v) => v && typeof v === "object" && !Array.isArray(v);
const isIdentity = (c) => Array.isArray(c) && c.length === 2 && c[0][0] === 0 && c[0][1] === 0 && c[1][0] === 1 && c[1][1] === 1;

export function normaliseLayerAdjustments(adj) {
  if (adj.wb.mode !== "custom") { adj.wb.temp = 5500; adj.wb.tint = 0; }
  if (adj.curve.rgb == null || isIdentity(adj.curve.rgb)) adj.curve.rgb = [[0, 0], [1, 1]];
  for (const ch of ["r", "g", "b"]) if (adj.curve[ch] && isIdentity(adj.curve[ch])) adj.curve[ch] = null;
  return adj;
}

export function fullLayerAdjustments(adj) {
  const out = layerNeutralDefaults();
  if (!isObj(adj)) return out;
  for (const k of LAYER_ADJ_KEYS) {
    if (!(k in adj) || adj[k] === undefined) continue;
    if (LAYER_NESTED.has(k)) {
      if (!isObj(adj[k])) continue;
      for (const [sub, v] of Object.entries(adj[k])) if (sub in out[k] && v !== undefined) out[k][sub] = clone(v);
    } else {
      out[k] = clone(adj[k]);
    }
  }
  return normaliseLayerAdjustments(out);
}

function fullStroke(st) {
  const s = isObj(st) ? st : {};
  const pts = Array.isArray(s.points)
    ? s.points.filter((pt) => Array.isArray(pt) && pt.length === 2).map(([x, y]) => [x, y])
    : [];
  return {
    erase: !!s.erase,
    size: typeof s.size === "number" ? s.size : 0.1,
    feather: typeof s.feather === "number" ? s.feather : 0.5,
    points: pts,
  };
}

export function fullLayer(raw, index = 0) {
  const l = isObj(raw) ? raw : {};
  return {
    name: typeof l.name === "string" ? l.name : `Layer ${index + 1}`,
    visible: typeof l.visible === "boolean" ? l.visible : true,
    adjustments: fullLayerAdjustments(l.adjustments),
    strokes: Array.isArray(l.strokes) ? l.strokes.map(fullStroke) : [],
  };
}

// A params document (canonical, partial or full; from the server, a preset or the clipboard) →
// the full form, every v1 key present (`layers` omitted when empty, LAST when present).
// Lenient on purpose: it fills what is missing with generic defaults and applies the
// normalisations of PARAMS.md 5. Validation is the server's.
export function fullParams(p) {
  const out = genericDefaults();
  if (!isObj(p)) return out;
  for (const k of TOP_KEYS) {
    if (!(k in p) || p[k] === undefined) continue;
    if (NESTED.has(k)) {
      if (!isObj(p[k])) continue;
      for (const [sub, v] of Object.entries(p[k])) if (sub in out[k] && v !== undefined) out[k][sub] = clone(v);
    } else {
      out[k] = clone(p[k]);
    }
  }
  if (Array.isArray(p.layers) && p.layers.length > 0) {
    out.layers = p.layers.map((l, i) => fullLayer(l, i));
  }
  return normaliseFull(out);
}

export function normaliseFull(full) {
  if (full.wb.mode !== "custom") { full.wb.temp = 5500; full.wb.tint = 0; }
  if (full.curve.rgb == null || isIdentity(full.curve.rgb)) full.curve.rgb = [[0, 0], [1, 1]];
  for (const ch of ["r", "g", "b"]) if (full.curve[ch] && isIdentity(full.curve[ch])) full.curve[ch] = null;
  full.v = 1;
  if (Array.isArray(full.layers) && full.layers.length > 0) {
    const norm = full.layers.map((l, i) => fullLayer(l, i));
    delete full.layers;
    full.layers = norm;
  } else {
    delete full.layers;
  }
  return full;
}

function roundDeep(v) {
  if (typeof v === "number") return f32(v);
  if (Array.isArray(v)) return v.map(roundDeep);
  if (isObj(v)) return Object.fromEntries(Object.entries(v).map(([k, x]) => [k, roundDeep(x)]));
  return v;
}

const sameJSON = (a, b) => JSON.stringify(a) === JSON.stringify(b);

export function canonicalLayerAdjustments(adj) {
  const f = normaliseLayerAdjustments(roundDeep(fullLayerAdjustments(adj)));
  const out = {};
  for (const k of LAYER_ADJ_KEYS) {
    if (LAYER_NESTED.has(k)) {
      if (!sameJSON(f[k], LAYER_NEUTRAL_DEFAULTS[k])) out[k] = f[k];
    } else if (f[k] !== LAYER_NEUTRAL_DEFAULTS[k]) {
      out[k] = f[k];
    }
  }
  return out;
}

export const hasLayerAdjustments = (adj) => Object.keys(canonicalLayerAdjustments(adj)).length > 0;

function canonicalLayer(raw, index = 0) {
  const l = fullLayer(raw, index);
  return {
    name: l.name,
    visible: !!l.visible,
    adjustments: canonicalLayerAdjustments(l.adjustments),
    strokes: l.strokes.map((st) => ({
      erase: !!st.erase,
      size: f32(st.size),
      feather: f32(st.feather),
      points: st.points.map(([x, y]) => [f32(x), f32(y)]),
    })),
  };
}

// Camera B&W is the calibrated RAW approximation, not another pass over the JPEG.
export const CAMERA_BW = fullParams({saturation: -100, curve: {rgb:
  [[0, 0], [0.06, 0.087], [0.25, 0.39], [0.5, 0.65], [0.75, 0.84], [1, 1]],
}});
// Q2 Camera Color: Leica Q2 Color profile (Stage 7 ForwardMatrix + chroma-weighted
// Oklab colour look in the C core) paired with the editable Q2 RGB tone curve.
const LEGACY_CAMERA_COLOR_HSL = {
  h: [34, -5, -12, 34, 6, 3, -2, 76],
  s: [6, 13, -4, 0, 0, -6, -8, -14],
  l: [7, 0, -2, -3, 4, 16, 12, 9],
};
export const CAMERA_COLOR = fullParams({
  profile: "leica-q2-color",
  curve: {rgb: [[0, 0], [0.04, 0.048], [0.1, 0.118], [0.2, 0.3], [0.35, 0.517], [0.5, 0.662], [0.75, 0.843], [1, 1]]},
});
export const isOriginal = (p) => p.profile === "leica-original";

// Swap the untouched camera mix in and out with the treatment. A customised
// mixer (including a B&W mix) belongs to the user, just like the channel curves.
function treatmentHSL(p, source) {
  if (sameJSON(p.hsl, GENERIC_DEFAULTS.hsl) || sameJSON(p.hsl, CAMERA_COLOR.hsl)
      || sameJSON(p.hsl, LEGACY_CAMERA_COLOR_HSL)) return source.hsl;
  return p.hsl;
}

export function sameTreatment(p, source) {
  return p.profile === source.profile && p.look === source.look && p.saturation === source.saturation &&
    sameJSON(p.curve.rgb, source.curve.rgb) && sameJSON(p.hsl, treatmentHSL(p, source));
}

export function withTreatment(p, source) {
  // Preserve manual sharpening, but don't sharpen the finished JPEG a second time.
  const sharpen = {...p.sharpen};
  if (isOriginal(p) !== isOriginal(source) && sharpen.amount === (isOriginal(p) ? 0 : 40)) {
    sharpen.amount = source.sharpen.amount;
  }
  const out = {...p, profile: source.profile, look: source.look, saturation: source.saturation, sharpen,
    curve: {...p.curve, rgb: clone(source.curve.rgb)}, hsl: clone(treatmentHSL(p, source))};
  if (Array.isArray(p.layers) && p.layers.length > 0) {
    delete out.layers;
    out.layers = clone(p.layers);
  } else {
    delete out.layers;
  }
  return out;
}

// Canonical form (PARAMS.md 5 + selective layers wire contract): keys in section-1 order,
// top-level scalars at their generic default omitted, nested objects omitted when entirely
// default and otherwise written whole, optional `layers` LAST and omitted when empty.
export function canonical(full) {
  const f = normaliseFull(roundDeep(fullParams(full)));
  const out = {v: 1};
  for (const k of TOP_KEYS) {
    if (k === "v") continue;
    if (NESTED.has(k)) {
      if (!sameJSON(f[k], GENERIC_DEFAULTS[k])) out[k] = f[k];
    } else if (f[k] !== GENERIC_DEFAULTS[k]) {
      out[k] = f[k];
    }
  }
  if (Array.isArray(f.layers) && f.layers.length > 0) {
    out.layers = f.layers.map((l, i) => canonicalLayer(l, i));
  }
  return out;
}

// Canonical form without photo-local layers (for clipboard, Sync and Presets).
export function stripLayers(full) {
  const c = canonical(full);
  delete c.layers;
  return c;
}

export const canonicalJSON = (full) => JSON.stringify(canonical(full));
export const sameParams = (a, b) => canonicalJSON(a) === canonicalJSON(b);

// Every key of a full document that differs from `base` (dotted, for history labels and tests).
export function diffKeys(a, b) {
  const out = [];
  for (const p of PARAMS) if (!sameJSON(getPath(a, p.key), getPath(b, p.key))) out.push(p.key);
  if (!sameJSON(layersOf(a), layersOf(b))) out.push("layers");
  return out;
}

// API.md 6.5: copy the fields of `groups` from source over target (both full); a group is copied
// whole, a field the source omits counting as its generic default.
export function pasteGroups(target, source, groups) {
  const out = clone(fullParams(target));
  const src = fullParams(source);
  if (isOriginal(src) && !isOriginal(out)) { src.profile = out.profile; src.look = out.look; }
  const list = groups.includes("all") ? GROUP_NAMES : groups;
  for (const g of list) for (const k of GROUPS[g] || []) out[k] = clone(src[k]);
  return normaliseFull(out);
}

// Only the fields of `groups` (what a preset stores).
export function pickGroups(full, groups) {
  const f = fullParams(full);
  const out = {v: 1};
  for (const g of groups) for (const k of GROUPS[g] || []) out[k] = clone(f[k]);
  return out;
}

// Groups in which two full documents differ.
export function changedGroups(a, b) {
  return GROUP_NAMES.filter((g) => GROUPS[g].some((k) => !sameJSON(a[k], b[k])));
}

// ---- white balance ------------------------------------------------------------------------------

// The temperature and tint a mode stands for, for the sliders (PARAMS.md 3). `asShot` is
// capabilities.wb_as_shot; "auto" has no known value on the client and shows as-shot.
export function wbValues(wb, asShot) {
  if (wb.mode === "custom") return {temp: wb.temp, tint: wb.tint};
  if (WB_PRESETS[wb.mode]) return {temp: WB_PRESETS[wb.mode][0], tint: WB_PRESETS[wb.mode][1]};
  return {temp: asShot?.temp ?? 5500, tint: asShot?.tint ?? 0};
}

// Temperature slider scale: linear in mired (1e6 / K) so equal moves look like equal shifts.
export const MIRED = {min: 1e6 / 50000, max: 1e6 / 2000};
export const tempToPos = (k) => (MIRED.max - 1e6 / k) / (MIRED.max - MIRED.min); // 0..1
export const posToTemp = (t) => 1e6 / (MIRED.max - t * (MIRED.max - MIRED.min));

// ---- before / after --------------------------------------------------------------------------

// The "before" picture: the image defaults with the current geometry, so the view rectangle
// and the crop stay where they are when the user flips between the two.
export function beforeParams(current, imageDefaults) {
  const out = fullParams(imageDefaults);
  for (const k of GROUPS.crop) out[k] = clone(current[k]);
  return out;
}

// ---- client-side check -----------------------------------------------------------------------

function checkNestedSubkeys(obj, allowedNested, prefix, bad) {
  for (const k of allowedNested) {
    if (!(k in obj) || obj[k] === undefined) continue;
    if (!isObj(obj[k])) return bad(`${prefix}${k}`, "must be an object");
    const sub = NESTED_SUBKEYS[k];
    for (const sk of Object.keys(obj[k])) {
      if (!sub.has(sk)) return bad(`${prefix}${k}.${sk}`, "unknown key");
    }
  }
  return null;
}

function checkParamRows(obj, rows, prefix, bad) {
  for (const p of rows) {
    const v = getPath(obj, p.key);
    if (v === undefined) continue;
    const field = `${prefix}${p.key}`;
    if (p.type === "number") {
      if (typeof v !== "number" || !Number.isFinite(v)) return bad(field, "not a number");
      if (v < p.min || v > p.max) return bad(field, `outside ${p.min}..${p.max}`);
    } else if (p.type === "bool") {
      if (typeof v !== "boolean") return bad(field, "not a boolean");
    } else if (p.type === "enum" || p.type === "int") {
      if (!p.values.includes(v)) return bad(field, "not an allowed value");
    } else if (p.type === "string") {
      if (typeof v !== "string" || !/^[a-z0-9_.-]{1,31}$/.test(v)) return bad(field, "bad profile id");
    } else if (p.type === "bands") {
      if (!Array.isArray(v) || v.length !== p.length) return bad(field, "wrong length");
      for (let i = 0; i < v.length; i++) if (typeof v[i] !== "number" || !Number.isFinite(v[i]) || v[i] < p.min || v[i] > p.max) return bad(`${field}[${i}]`, "outside range");
    } else if (p.type === "curve") {
      if (v === null) { if (!p.nullable && p.key !== "curve.rgb") return bad(field, "null"); continue; }
      if (!Array.isArray(v) || v.length < 2 || v.length > 16) return bad(field, "2 to 16 points");
      let last = -1;
      for (let i = 0; i < v.length; i++) {
        const pt = v[i];
        if (!Array.isArray(pt) || pt.length !== 2 || pt.some((n) => typeof n !== "number" || !Number.isFinite(n) || n < 0 || n > 1)) return bad(`${field}[${i}]`, "bad point");
        if (f32(pt[0]) <= last) return bad(`${field}[${i}]`, "x must increase");
        last = f32(pt[0]);
      }
    }
  }
  return null;
}

// Returns null when `full` satisfies PARAMS.md 2 and 5 and the selective layers wire contract,
// else {field, message}. The UI never sends a document that fails this (tests assert it); the
// server's check stays authoritative.
export function check(full) {
  const bad = (field, message) => ({field, message});
  if (!isObj(full)) return bad("", "not an object");
  for (const k of Object.keys(full)) if (!TOP_KEYS.includes(k) && k !== "layers") return bad(k, "unknown key");
  const subErr = checkNestedSubkeys(full, NESTED, "", bad);
  if (subErr) return subErr;
  const rowErr = checkParamRows(full, PARAMS, "", bad);
  if (rowErr) return rowErr;
  const c = full.crop;
  if (c) {
    if (c.x + c.w > 1 + 1e-6) return bad("crop.w", "x + w > 1");
    if (c.y + c.h > 1 + 1e-6) return bad("crop.h", "y + h > 1");
  }
  if (full.layers !== undefined) {
    if (!Array.isArray(full.layers)) return bad("layers", "must be an array");
    if (full.layers.length > LAYER_LIMITS.maxLayers) return bad("layers", `at most ${LAYER_LIMITS.maxLayers} layers`);
    let totalStrokes = 0;
    let totalPoints = 0;
    for (let i = 0; i < full.layers.length; i++) {
      const lp = `layers[${i}]`;
      const layer = full.layers[i];
      if (!isObj(layer)) return bad(lp, "must be an object");
      for (const k of Object.keys(layer)) if (!LAYER_KEYS.includes(k)) return bad(`${lp}.${k}`, "unknown key");
      if (typeof layer.name !== "string" || layer.name.includes("\0")) return bad(`${lp}.name`, "must be a string");
      const nb = utf8ByteLength(layer.name);
      if (nb < 1 || nb > LAYER_LIMITS.maxNameBytes) return bad(`${lp}.name`, `1 to ${LAYER_LIMITS.maxNameBytes} UTF-8 bytes`);
      if (typeof layer.visible !== "boolean") return bad(`${lp}.visible`, "must be a boolean");
      if (!isObj(layer.adjustments)) return bad(`${lp}.adjustments`, "must be an object");
      for (const k of Object.keys(layer.adjustments)) {
        if (!LAYER_ADJ_SET.has(k)) return bad(`${lp}.adjustments.${k}`, "unknown key");
      }
      const adjSubErr = checkNestedSubkeys(layer.adjustments, LAYER_NESTED, `${lp}.adjustments.`, bad);
      if (adjSubErr) return adjSubErr;
      const adjErr = checkParamRows(layer.adjustments, LAYER_PARAMS, `${lp}.adjustments.`, bad);
      if (adjErr) return adjErr;
      if (!Array.isArray(layer.strokes)) return bad(`${lp}.strokes`, "must be an array");
      totalStrokes += layer.strokes.length;
      if (totalStrokes > LAYER_LIMITS.maxStrokes) return bad(`${lp}.strokes`, `at most ${LAYER_LIMITS.maxStrokes} strokes total`);
      for (let j = 0; j < layer.strokes.length; j++) {
        const sp = `${lp}.strokes[${j}]`;
        const st = layer.strokes[j];
        if (!isObj(st)) return bad(sp, "must be an object");
        for (const k of Object.keys(st)) if (!STROKE_KEYS.includes(k)) return bad(`${sp}.${k}`, "unknown key");
        if (typeof st.erase !== "boolean") return bad(`${sp}.erase`, "must be a boolean");
        if (typeof st.size !== "number" || !Number.isFinite(st.size) || st.size < LAYER_LIMITS.minSize || st.size > LAYER_LIMITS.maxSize) {
          return bad(`${sp}.size`, `outside ${LAYER_LIMITS.minSize}..${LAYER_LIMITS.maxSize}`);
        }
        if (typeof st.feather !== "number" || !Number.isFinite(st.feather) || st.feather < LAYER_LIMITS.minFeather || st.feather > LAYER_LIMITS.maxFeather) {
          return bad(`${sp}.feather`, `outside ${LAYER_LIMITS.minFeather}..${LAYER_LIMITS.maxFeather}`);
        }
        if (!Array.isArray(st.points) || st.points.length < 1) return bad(`${sp}.points`, "must have at least 1 point");
        totalPoints += st.points.length;
        if (totalPoints > LAYER_LIMITS.maxPoints) return bad(`${sp}.points`, `at most ${LAYER_LIMITS.maxPoints} points total`);
        for (let k = 0; k < st.points.length; k++) {
          const pt = st.points[k];
          if (!Array.isArray(pt) || pt.length !== 2 || pt.some((n) => typeof n !== "number" || !Number.isFinite(n) || n < 0 || n > 1)) {
            return bad(`${sp}.points[${k}]`, "bad point");
          }
        }
      }
    }
  }
  return null;
}
