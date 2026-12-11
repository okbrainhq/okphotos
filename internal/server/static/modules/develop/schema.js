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
  {key: "look", type: "enum", values: LOOKS, def: "standard", control: "segmented", panel: "basic", section: "Profile", label: "Look", group: "profile"},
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
  curve: ["curve"], color: ["vibrance", "saturation"], hsl: ["hsl"], crop: ["crop", "rotate", "flip_h"],
  lens: ["lens"], sharpen: ["sharpen"],
};
export const GROUP_LABELS = {profile: "Profile and look", wb: "White balance", tone: "Tone", curve: "Tone curve", color: "Presence", hsl: "HSL", crop: "Crop, rotate and flip", lens: "Lens corrections", sharpen: "Sharpening"};
export const GROUP_NAMES = Object.keys(GROUPS);
export const groupOfTop = (top) => GROUP_NAMES.find((g) => GROUPS[g].includes(top)) || null;
export const groupOf = (key) => groupOfTop(String(key).split(".")[0]);

const TOP_KEYS = ["v", "profile", "look", "wb", "exposure", "contrast", "highlights", "shadows", "whites", "blacks", "curve", "vibrance", "saturation", "hsl", "crop", "rotate", "flip_h", "lens", "sharpen"];
const NESTED = new Set(["wb", "curve", "hsl", "crop", "lens", "sharpen"]);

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

// The generic defaults: PARAMS.md section 1, key order included.
export const GENERIC_DEFAULTS = deepFreeze(buildDefaults());
export const genericDefaults = () => clone(GENERIC_DEFAULTS);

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

// A params document (canonical, partial or full; from the server, a preset or the clipboard) →
// the full form, every key present. Lenient on purpose: it fills what is missing with generic
// defaults and applies the normalisations of PARAMS.md 5. Validation is the server's.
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
  return normaliseFull(out);
}

export function normaliseFull(full) {
  if (full.wb.mode !== "custom") { full.wb.temp = 5500; full.wb.tint = 0; }
  if (full.curve.rgb == null || isIdentity(full.curve.rgb)) full.curve.rgb = [[0, 0], [1, 1]];
  for (const ch of ["r", "g", "b"]) if (full.curve[ch] && isIdentity(full.curve[ch])) full.curve[ch] = null;
  full.v = 1;
  return full;
}

function roundDeep(v) {
  if (typeof v === "number") return f32(v);
  if (Array.isArray(v)) return v.map(roundDeep);
  if (isObj(v)) return Object.fromEntries(Object.entries(v).map(([k, x]) => [k, roundDeep(x)]));
  return v;
}

const sameJSON = (a, b) => JSON.stringify(a) === JSON.stringify(b);

// Camera B&W is the calibrated RAW approximation, not another pass over the JPEG.
export const CAMERA_BW = fullParams({saturation: -100, curve: {rgb:
  [[0, 0], [0.06, 0.087], [0.25, 0.39], [0.5, 0.65], [0.75, 0.84], [1, 1]],
}});
export const isOriginal = (p) => p.profile === "leica-original";

export function sameTreatment(p, source) {
  return p.profile === source.profile && p.look === source.look && p.saturation === source.saturation && sameJSON(p.curve.rgb, source.curve.rgb);
}

export function withTreatment(p, source) {
  // Preserve manual sharpening, but don't sharpen the finished JPEG a second time.
  const sharpen = {...p.sharpen};
  if (isOriginal(p) !== isOriginal(source) && sharpen.amount === (isOriginal(p) ? 0 : 40)) {
    sharpen.amount = source.sharpen.amount;
  }
  return {...p, profile: source.profile, look: source.look, saturation: source.saturation, sharpen,
    curve: {...p.curve, rgb: clone(source.curve.rgb)}};
}

// Canonical form (PARAMS.md 5): keys in section-1 order, top-level scalars at their generic
// default omitted, nested objects omitted when entirely default and otherwise written whole.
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
  return out;
}

export const canonicalJSON = (full) => JSON.stringify(canonical(full));
export const sameParams = (a, b) => canonicalJSON(a) === canonicalJSON(b);

// Every key of a full document that differs from `base` (dotted, for history labels and tests).
export function diffKeys(a, b) {
  const out = [];
  for (const p of PARAMS) if (!sameJSON(getPath(a, p.key), getPath(b, p.key))) out.push(p.key);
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

// Returns null when `full` satisfies PARAMS.md 2 and 5, else {field, message}. The UI never
// sends a document that fails this (tests assert it); the server's check stays authoritative.
export function check(full) {
  const bad = (field, message) => ({field, message});
  if (!isObj(full)) return bad("", "not an object");
  for (const k of Object.keys(full)) if (!TOP_KEYS.includes(k)) return bad(k, "unknown key");
  for (const p of PARAMS) {
    const v = getPath(full, p.key);
    if (v === undefined) continue;
    if (p.type === "number") {
      if (typeof v !== "number" || !Number.isFinite(v)) return bad(p.key, "not a number");
      if (v < p.min || v > p.max) return bad(p.key, `outside ${p.min}..${p.max}`);
    } else if (p.type === "bool") {
      if (typeof v !== "boolean") return bad(p.key, "not a boolean");
    } else if (p.type === "enum" || p.type === "int") {
      if (!p.values.includes(v)) return bad(p.key, "not an allowed value");
    } else if (p.type === "string") {
      if (typeof v !== "string" || !/^[a-z0-9_.-]{1,31}$/.test(v)) return bad(p.key, "bad profile id");
    } else if (p.type === "bands") {
      if (!Array.isArray(v) || v.length !== p.length) return bad(p.key, "wrong length");
      for (let i = 0; i < v.length; i++) if (typeof v[i] !== "number" || v[i] < p.min || v[i] > p.max) return bad(`${p.key}[${i}]`, "outside range");
    } else if (p.type === "curve") {
      if (v === null) { if (!p.nullable && p.key !== "curve.rgb") return bad(p.key, "null"); continue; }
      if (!Array.isArray(v) || v.length < 2 || v.length > 16) return bad(p.key, "2 to 16 points");
      let last = -1;
      for (let i = 0; i < v.length; i++) {
        const pt = v[i];
        if (!Array.isArray(pt) || pt.length !== 2 || pt.some((n) => typeof n !== "number" || n < 0 || n > 1)) return bad(`${p.key}[${i}]`, "bad point");
        if (pt[0] <= last) return bad(`${p.key}[${i}]`, "x must increase");
        last = pt[0];
      }
    }
  }
  const c = full.crop;
  if (c) {
    if (c.x + c.w > 1 + 1e-6) return bad("crop.w", "x + w > 1");
    if (c.y + c.h > 1 + 1e-6) return bad("crop.h", "y + h > 1");
  }
  return null;
}
