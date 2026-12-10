// mock/params.js - develop params version 1 (docs/PARAMS.md): strict validation with dotted
// `field` names, normalisation, canonical form and the parameter groups of API.md 6.5.
import {fail} from "./util.js";

export const DEFAULTS = Object.freeze({
  v: 1, profile: "auto", look: "standard",
  wb: {mode: "as_shot", temp: 5500, tint: 0},
  exposure: 0, contrast: 0, highlights: 0, shadows: 0, whites: 0, blacks: 0,
  curve: {rgb: [[0, 0], [1, 1]], r: null, g: null, b: null},
  vibrance: 0, saturation: 0,
  hsl: {h: [0, 0, 0, 0, 0, 0, 0, 0], s: [0, 0, 0, 0, 0, 0, 0, 0], l: [0, 0, 0, 0, 0, 0, 0, 0]},
  crop: {x: 0, y: 0, w: 1, h: 1, angle: 0},
  rotate: 0, flip_h: false,
  lens: {distortion: true, vignette: true, ca: true},
  sharpen: {amount: 40, radius: 1},
});
const KEYS = Object.keys(DEFAULTS);
export const GROUPS = {
  profile: ["profile", "look"], wb: ["wb"], tone: ["exposure", "contrast", "highlights", "shadows", "whites", "blacks"],
  curve: ["curve"], color: ["vibrance", "saturation"], hsl: ["hsl"], crop: ["crop", "rotate", "flip_h"],
  lens: ["lens"], sharpen: ["sharpen"],
};
const WB_MODES = ["as_shot", "auto", "custom", "daylight", "cloudy", "shade", "tungsten", "fluorescent", "flash"];
const SLIDERS = ["contrast", "highlights", "shadows", "whites", "blacks", "vibrance", "saturation"];

export const clone = (v) => JSON.parse(JSON.stringify(v));
const bad = (field, message) => fail(400, "bad_params", message, {field});

// Shortest decimal that reads back as the same 32-bit float (PARAMS.md 5).
export function f32(x) {
  const f = Math.fround(x);
  for (let p = 1; p <= 9; p++) {
    const s = Number(f.toPrecision(p));
    if (Math.fround(s) === f) return s;
  }
  return f;
}

function num(v, field, lo, hi) {
  if (typeof v !== "number" || !Number.isFinite(v)) throw bad(field, `${field} must be a number`);
  if (v < lo || v > hi) throw bad(field, `${field} must be between ${lo} and ${hi}`);
  return f32(v);
}
function bool(v, field) {
  if (typeof v !== "boolean") throw bad(field, `${field} must be true or false`);
  return v;
}
function obj(v, field) {
  if (!v || typeof v !== "object" || Array.isArray(v)) throw bad(field, `${field} must be an object`);
  for (const k of Object.keys(v)) if (!(k in DEFAULTS[field])) throw bad(`${field}.${k}`, `unknown key ${field}.${k}`);
  return v;
}
function curve(v, field, allowNull = true) {
  if (v === null && allowNull) return null;
  if (!Array.isArray(v) || v.length < 2 || v.length > 16) throw bad(field, `${field} must be 2 to 16 points`);
  let lastX = -1;
  const out = v.map((p, i) => {
    if (!Array.isArray(p) || p.length !== 2) throw bad(`${field}[${i}]`, "a curve point is [x, y]");
    const x = num(p[0], `${field}[${i}]`, 0, 1);
    const y = num(p[1], `${field}[${i}]`, 0, 1);
    if (x <= lastX) throw bad(`${field}[${i}]`, "curve x values must increase strictly");
    lastX = x;
    return [x, y];
  });
  const identity = out.length === 2 && out[0][0] === 0 && out[0][1] === 0 && out[1][0] === 1 && out[1][1] === 1;
  return identity ? null : out;
}

// Parses a params document (strict) into the full normalised form. Throws 400 bad_params.
export function parseParams(p) {
  if (!p || typeof p !== "object" || Array.isArray(p)) throw bad("", "params must be an object");
  for (const k of Object.keys(p)) if (!KEYS.includes(k)) throw bad(k, `unknown key ${k}`);
  const out = clone(DEFAULTS);
  if (p.v !== undefined && p.v !== 1) throw bad("v", "v must be 1");
  if (p.profile !== undefined) {
    if (typeof p.profile !== "string" || !/^[a-z0-9_.-]{1,31}$/.test(p.profile)) throw bad("profile", "profile is 1 to 31 characters of a-z 0-9 _ - .");
    out.profile = p.profile;
  }
  if (p.look !== undefined) {
    if (!["standard", "neutral", "linear"].includes(p.look)) throw bad("look", "look must be standard, neutral or linear");
    out.look = p.look;
  }
  if (p.wb !== undefined) {
    const w = obj(p.wb, "wb");
    if (w.mode !== undefined) {
      if (!WB_MODES.includes(w.mode)) throw bad("wb.mode", `wb.mode must be one of ${WB_MODES.join(", ")}`);
      out.wb.mode = w.mode;
    }
    if (w.temp !== undefined) out.wb.temp = num(w.temp, "wb.temp", 2000, 50000);
    if (w.tint !== undefined) out.wb.tint = num(w.tint, "wb.tint", -150, 150);
    if (out.wb.mode !== "custom") { out.wb.temp = 5500; out.wb.tint = 0; }
  }
  if (p.exposure !== undefined) out.exposure = num(p.exposure, "exposure", -5, 5);
  for (const k of SLIDERS) if (p[k] !== undefined) out[k] = num(p[k], k, -100, 100);
  if (p.curve !== undefined) {
    const c = obj(p.curve, "curve");
    if (c.rgb !== undefined) out.curve.rgb = curve(c.rgb, "curve.rgb") ?? [[0, 0], [1, 1]];
    for (const ch of ["r", "g", "b"]) if (c[ch] !== undefined) out.curve[ch] = curve(c[ch], `curve.${ch}`);
  }
  if (p.hsl !== undefined) {
    const h = obj(p.hsl, "hsl");
    for (const k of ["h", "s", "l"]) {
      if (h[k] === undefined) continue;
      if (!Array.isArray(h[k]) || h[k].length !== 8) throw bad(`hsl.${k}`, `hsl.${k} must be 8 numbers`);
      out.hsl[k] = h[k].map((v, i) => num(v, `hsl.${k}[${i}]`, -100, 100));
    }
  }
  if (p.crop !== undefined) {
    const c = obj(p.crop, "crop");
    if (c.x !== undefined) out.crop.x = num(c.x, "crop.x", 0, 1);
    if (c.y !== undefined) out.crop.y = num(c.y, "crop.y", 0, 1);
    if (c.w !== undefined) out.crop.w = num(c.w, "crop.w", 0.01, 1);
    if (c.h !== undefined) out.crop.h = num(c.h, "crop.h", 0.01, 1);
    if (c.angle !== undefined) out.crop.angle = num(c.angle, "crop.angle", -45, 45);
    if (out.crop.x + out.crop.w > 1 + 1e-6) throw bad("crop.w", "crop.x + crop.w must be at most 1");
    if (out.crop.y + out.crop.h > 1 + 1e-6) throw bad("crop.h", "crop.y + crop.h must be at most 1");
  }
  if (p.rotate !== undefined) {
    if (![0, 90, 180, 270].includes(p.rotate)) throw bad("rotate", "rotate must be 0, 90, 180 or 270");
    out.rotate = p.rotate;
  }
  if (p.flip_h !== undefined) out.flip_h = bool(p.flip_h, "flip_h");
  if (p.lens !== undefined) {
    const l = obj(p.lens, "lens");
    for (const k of ["distortion", "vignette", "ca"]) if (l[k] !== undefined) out.lens[k] = bool(l[k], `lens.${k}`);
  }
  if (p.sharpen !== undefined) {
    const s = obj(p.sharpen, "sharpen");
    if (s.amount !== undefined) out.sharpen.amount = num(s.amount, "sharpen.amount", 0, 150);
    if (s.radius !== undefined) out.sharpen.radius = num(s.radius, "sharpen.radius", 0.5, 3);
  }
  return out;
}

const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
const NESTED = ["wb", "curve", "hsl", "crop", "lens", "sharpen"];

// Canonical form of a full params object: defaults omitted, nested objects whole or not at all.
export function canonicalParams(full) {
  const out = {v: 1};
  for (const k of KEYS) {
    if (k === "v") continue;
    if (NESTED.includes(k)) {
      const d = k === "curve" ? {rgb: [[0, 0], [1, 1]], r: null, g: null, b: null} : DEFAULTS[k];
      if (!same(full[k], d)) out[k] = clone(full[k]);
    } else if (full[k] !== DEFAULTS[k]) {
      out[k] = full[k];
    }
  }
  return out;
}
export const normalise = (p) => canonicalParams(parseParams(p));
export const fullParams = (p) => parseParams(p ?? {});

// Copies the fields of `groups` from source (full) over target (full); returns a new full object.
export function pasteGroups(target, source, groups) {
  const out = clone(target);
  for (const g of groups) for (const k of GROUPS[g]) out[k] = clone(source[k]);
  return out;
}
export function checkGroups(groups, {allowAll = true} = {}) {
  if (!Array.isArray(groups) || !groups.length) throw fail(400, "bad_request", "groups must be a non-empty list", {param: "groups"});
  if (allowAll && groups.length === 1 && groups[0] === "all") return Object.keys(GROUPS);
  for (const g of groups) {
    if (!(g in GROUPS)) throw fail(400, "bad_request", `unknown group ${g}`, {param: "groups"});
  }
  return [...new Set(groups)];
}
