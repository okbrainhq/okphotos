// mock/render.js - synthetic frames for the mock Develop endpoints (API.md 6.3, 6.4) and the
// WP-00 test chart. A procedural scene (sky, sun, ground, colour patches, grey ramp and an
// orientation marker) is developed with a crude pipeline that visibly honours white balance,
// exposure, tone sliders, curves, texture/clarity/dehaze, saturation/vibrance, HSL, crop (with
// angle), rotate, flip_h and the view rectangle. It is a lightweight representative stand-in for
// the C core (not visual parity with the real pixel engine).
import {clamp} from "./util.js";
import {computeAffineGrid, rasterizeStrokes} from "../modules/develop/mask.js";

const PATCHES = [[1, 0, 0], [1, 0.5, 0], [1, 1, 0], [0, 1, 0], [0, 1, 1], [0, 0, 1], [0.5, 0, 1], [1, 0, 1]]
  .map((c) => c.map((v) => 0.04 + v * 0.36));

// Linear scene radiance at upright coordinates (u, v) in [0,1], aspect = W / H. Writes to out.
function scene(u, v, aspect, variant, out) {
  if (u < 0 || u > 1 || v < 0 || v > 1) { out[0] = out[1] = out[2] = 0; return; }
  // orientation marker: an "F" in the top-left corner
  if ((u > 0.04 && u < 0.055 && v > 0.05 && v < 0.2) || (v > 0.05 && v < 0.065 && u > 0.04 && u < 0.11) ||
      (v > 0.115 && v < 0.13 && u > 0.04 && u < 0.09)) { out[0] = 0.9; out[1] = 0.9; out[2] = 0.9; return; }
  // grey ramp: 2^-8 .. 2^2 times middle grey
  if (v > 0.82 && v < 0.9 && u > 0.05 && u < 0.95) {
    const step = Math.floor(((u - 0.05) / 0.9) * 11);
    const g = 0.18 * Math.pow(2, step - 8);
    out[0] = out[1] = out[2] = g;
    return;
  }
  // colour patches
  if (v > 0.64 && v < 0.75 && u > 0.05 && u < 0.95) {
    const k = Math.floor(((u - 0.05) / 0.9) * 8);
    const p = PATCHES[k];
    const edge = ((u - 0.05) / 0.9) * 8 - k;
    if (edge < 0.06 || edge > 0.94) { out[0] = out[1] = out[2] = 0.01; return; }
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
    return;
  }
  const horizon = 0.56 + 0.04 * Math.sin(u * 6 + variant);
  if (v < horizon) {
    const dx = (u - 0.74) * aspect;
    const dy = v - 0.24;
    const d = Math.sqrt(dx * dx + dy * dy);
    if (d < 0.07) { out[0] = 4.0; out[1] = 3.6; out[2] = 2.9; return; }
    const t = v / horizon;
    const glow = Math.max(0, 0.25 - d) * 1.6;
    out[0] = 0.12 + 0.5 * t + glow;
    out[1] = 0.22 + 0.45 * t + glow * 0.9;
    out[2] = 0.55 + 0.25 * t + glow * 0.7;
    return;
  }
  const t = (v - horizon) / (1 - horizon);
  const stripe = 0.03 * Math.sin(u * 40 + v * 13);
  out[0] = 0.10 + 0.08 * (1 - t) + stripe;
  out[1] = 0.13 + 0.10 * (1 - t) + stripe;
  out[2] = 0.05 + 0.03 * (1 - t);
}

const WB_PRESETS = {daylight: [5500, 10], cloudy: [6500, 10], shade: [7500, 10], tungsten: [2850, 0],
  fluorescent: [3800, 21], flash: [5500, 0]};
export const AS_SHOT = {temp: 5150, tint: 6};

function wbGains(wb) {
  let temp = AS_SHOT.temp;
  let tint = AS_SHOT.tint;
  if (wb.mode === "custom") { temp = wb.temp; tint = wb.tint; }
  else if (WB_PRESETS[wb.mode]) [temp, tint] = WB_PRESETS[wb.mode];
  else if (wb.mode === "auto") { temp = 5400; tint = 4; }
  const k = Math.log2(temp / AS_SHOT.temp);
  const t = (tint - AS_SHOT.tint) / 150;
  return [Math.pow(2, 0.35 * k), Math.pow(2, -0.4 * t), Math.pow(2, -0.45 * k)];
}

function curveLut(points) {
  const lut = new Float32Array(256);
  if (!points) { for (let i = 0; i < 256; i++) lut[i] = i / 255; return lut; }
  for (let i = 0; i < 256; i++) {
    const x = i / 255;
    let y;
    if (x <= points[0][0]) y = points[0][1];
    else if (x >= points.at(-1)[0]) y = points.at(-1)[1];
    else {
      let k = 0;
      while (points[k + 1][0] < x) k++;
      const [x0, y0] = points[k];
      const [x1, y1] = points[k + 1];
      y = y0 + ((x - x0) / (x1 - x0)) * (y1 - y0);
    }
    lut[i] = y;
  }
  return lut;
}

// A 4096-entry LUT from tone-mapped value (0..1.25) to 8-bit display value: tone sliders,
// contrast, look, sRGB encoding and the rgb curve.
function toneLut(p) {
  const rgb = curveLut(p.curve.rgb);
  const lut = new Uint8ClampedArray(4096);
  const c = 1 + p.contrast / 100;
  for (let i = 0; i < 4096; i++) {
    let y = (i / 4095) * 1.25;
    y += (p.whites / 400) * y;
    y += (p.blacks / 400) * (1 - Math.min(1, y)) * 0.25;
    if (y > 0.5) y += (p.highlights / 100) * 0.3 * (y - 0.5);
    else y += (p.shadows / 100) * 0.35 * (0.5 - y) * (y * 2);
    y = clamp(y, 0, 1);
    let d = Math.pow(y, 1 / 2.2);
    d = 0.5 + (d - 0.5) * c;
    d = clamp(d, 0, 1);
    d = rgb[Math.round(d * 255)];
    lut[i] = Math.round(d * 255);
  }
  return lut;
}

// The developed-image geometry: maps developed coordinates (dx, dy) in [0,1] to upright scene
// coordinates. Returns a function (dx, dy, out2).
export function geometry(p, W, H, {noCrop = false} = {}) {
  const crop = noCrop ? {x: 0, y: 0, w: 1, h: 1, angle: 0} : p.crop;
  const rot = p.rotate;
  const ang = (crop.angle * Math.PI) / 180;
  const cos = Math.cos(ang);
  const sin = Math.sin(ang);
  const cxp = (crop.x + crop.w / 2) * W;
  const cyp = (crop.y + crop.h / 2) * H;
  return (dx, dy, out) => {
    if (p.flip_h) dx = 1 - dx;
    let cx;
    let cy;
    if (rot === 90) { cx = dy; cy = 1 - dx; }
    else if (rot === 180) { cx = 1 - dx; cy = 1 - dy; }
    else if (rot === 270) { cx = 1 - dy; cy = dx; }
    else { cx = dx; cy = dy; }
    const ox = (cx - 0.5) * crop.w * W;
    const oy = (cy - 0.5) * crop.h * H;
    out[0] = (cxp + ox * cos + oy * sin) / W;
    out[1] = (cyp - ox * sin + oy * cos) / H;
  };
}

// Size of the developed image for an upright size W x H (PARAMS.md 6).
export function developedSize(p, W, H, {noCrop = false} = {}) {
  const crop = noCrop ? {w: 1, h: 1} : p.crop;
  let w = Math.max(1, Math.round(crop.w * W));
  let h = Math.max(1, Math.round(crop.h * H));
  if (p.rotate === 90 || p.rotate === 270) [w, h] = [h, w];
  return {width: w, height: h};
}

// The scene sampled once per session at a capped resolution (linear RGB, Float32), so renders
// only resample it: this keeps a 1024 x 683 frame within a few tens of milliseconds.
export function buildBase(W, H, variant = 0, maxEdge = 1280) {
  const k = Math.min(1, maxEdge / Math.max(W, H));
  const bw = Math.max(1, Math.round(W * k));
  const bh = Math.max(1, Math.round(H * k));
  const data = new Float32Array(bw * bh * 3);
  const c = [0, 0, 0];
  const aspect = W / H;
  let o = 0;
  for (let j = 0; j < bh; j++) {
    for (let i = 0; i < bw; i++) {
      scene((i + 0.5) / bw, (j + 0.5) / bh, aspect, variant, c);
      data[o++] = c[0]; data[o++] = c[1]; data[o++] = c[2];
    }
  }
  return {data, bw, bh};
}

// Tone LUT indexed by sqrt(linear / 16): base curve of the look, tone sliders, sRGB, rgb curve.
function linearLut(p) {
  const tone = toneLut(p);
  const look = p.look;
  const lut = new Uint8ClampedArray(4096);
  for (let k = 0; k < 4096; k++) {
    const x = (k / 4095) * (k / 4095) * 16;
    let y;
    if (look === "linear") y = Math.min(1.25, x);
    else if (look === "neutral") y = Math.min(1.25, (x / (1 + 0.7 * x)) * 1.2);
    else y = Math.min(1.25, (x * 1.15) / (1 + x * 0.92));
    lut[k] = tone[Math.min(4095, (y / 1.25) * 4095) | 0];
  }
  return lut;
}

function hasHsl(hsl) {
  if (!hsl) return false;
  for (const ch of ["h", "s", "l"]) {
    const arr = hsl[ch];
    if (Array.isArray(arr) && arr.some((v) => v !== 0)) return true;
  }
  return false;
}

const isIdCurve = (c) => !c || (c.length === 2 && c[0][0] === 0 && c[0][1] === 0 && c[1][0] === 1 && c[1][1] === 1);

function layerHasEffect(layer) {
  if (!layer || !layer.visible || !Array.isArray(layer.strokes) || !layer.strokes.length) return false;
  const a = layer.adjustments;
  if (!a) return false;
  return (a.wb && a.wb.mode !== "as_shot") || a.exposure !== 0 || a.contrast !== 0 || a.highlights !== 0
    || a.shadows !== 0 || a.whites !== 0 || a.blacks !== 0 || a.texture !== 0 || a.clarity !== 0 || a.dehaze !== 0
    || a.vibrance !== 0 || a.saturation !== 0
    || !isIdCurve(a.curve?.rgb) || !!a.curve?.r || !!a.curve?.g || !!a.curve?.b || hasHsl(a.hsl);
}

// Fast 1D separable 3-tap blur [0.25, 0.5, 0.25] for lightweight mock Texture detail scale.
function blur3Tap(src, w, h) {
  const tmp = new Float32Array(w * h);
  const out = new Float32Array(w * h);
  for (let y = 0; y < h; y++) {
    const row = y * w;
    for (let x = 0; x < w; x++) {
      const xm = x > 0 ? x - 1 : 0;
      const xp = x + 1 < w ? x + 1 : w - 1;
      tmp[row + x] = 0.25 * src[row + xm] + 0.5 * src[row + x] + 0.25 * src[row + xp];
    }
  }
  for (let y = 0; y < h; y++) {
    const ym = (y > 0 ? y - 1 : 0) * w;
    const y0 = y * w;
    const yp = (y + 1 < h ? y + 1 : h - 1) * w;
    for (let x = 0; x < w; x++) {
      out[y0 + x] = 0.25 * tmp[ym + x] + 0.5 * tmp[y0 + x] + 0.25 * tmp[yp + x];
    }
  }
  return out;
}

// Fast O(W*H) separable box blur for lightweight mock Clarity medium local-contrast scale.
function blurBox(src, w, h, radius) {
  const r = Math.max(1, radius | 0);
  const tmp = new Float32Array(w * h);
  const out = new Float32Array(w * h);
  const span = 2 * r + 1;
  const invSpan = 1 / span;
  for (let y = 0; y < h; y++) {
    const row = y * w;
    let sum = src[row] * (r + 1);
    for (let k = 1; k <= r; k++) sum += src[row + Math.min(w - 1, k)];
    for (let x = 0; x < w; x++) {
      tmp[row + x] = sum * invSpan;
      const addX = Math.min(w - 1, x + r + 1);
      const subX = Math.max(0, x - r);
      sum += src[row + addX] - src[row + subX];
    }
  }
  for (let x = 0; x < w; x++) {
    let sum = tmp[x] * (r + 1);
    for (let k = 1; k <= r; k++) sum += tmp[Math.min(h - 1, k) * w + x];
    for (let y = 0; y < h; y++) {
      out[y * w + x] = sum * invSpan;
      const addY = Math.min(h - 1, y + r + 1);
      const subY = Math.max(0, y - r);
      sum += tmp[addY * w + x] - tmp[subY * w + x];
    }
  }
  return out;
}

// Lightweight representative mock Presence pass (Texture, Clarity, Dehaze) — NOT C-core parity.
// Reads from `srcPx` and writes/blends into `dstPx` (strictly where `maskBuf[k] > 0` when masked).
function applyPresence(dstPx, srcPx, w, h, p, maskBuf = null) {
  const tex = (p.texture || 0) / 100;
  const clr = (p.clarity || 0) / 100;
  const dh = (p.dehaze || 0) / 100;
  if (tex === 0 && clr === 0 && dh === 0) return;

  const n = w * h;
  const needSpatial = tex !== 0 || clr !== 0;
  let luma = null;
  let fine = null;
  let med = null;
  if (needSpatial) {
    luma = new Float32Array(n);
    for (let k = 0, o = 0; k < n; k++, o += 4) {
      luma[k] = (0.2126 * srcPx[o] + 0.7152 * srcPx[o + 1] + 0.0722 * srcPx[o + 2]) / 255;
    }
    if (tex !== 0) fine = blur3Tap(luma, w, h);
    if (clr !== 0) med = blurBox(luma, w, h, Math.max(2, Math.min(8, Math.round(Math.min(w, h) * 0.015))));
  }

  const dhGamma = dh > 0 ? 1 + 0.35 * dh : 1;
  const dhContrast = dh > 0 ? 1 + 0.15 * dh : 1;
  const dhSat = dh > 0 ? 1 + 0.2 * dh : 1;
  const hazeAmt = dh < 0 ? -dh * 0.48 : 0;
  const hazeAir = 0.84 * 255;

  for (let k = 0, o = 0; k < n; k++, o += 4) {
    const m = maskBuf ? maskBuf[k] : 1;
    if (m <= 0) continue;
    let r = srcPx[o];
    let g = srcPx[o + 1];
    let b = srcPx[o + 2];

    if (dh > 0) {
      let rn = Math.pow(r / 255, dhGamma);
      let gn = Math.pow(g / 255, dhGamma);
      let bn = Math.pow(b / 255, dhGamma);
      rn = clamp(0.5 + (rn - 0.5) * dhContrast, 0, 1) * 255;
      gn = clamp(0.5 + (gn - 0.5) * dhContrast, 0, 1) * 255;
      bn = clamp(0.5 + (bn - 0.5) * dhContrast, 0, 1) * 255;
      const lm = 0.2126 * rn + 0.7152 * gn + 0.0722 * bn;
      r = lm + (rn - lm) * dhSat;
      g = lm + (gn - lm) * dhSat;
      b = lm + (bn - lm) * dhSat;
    } else if (dh < 0) {
      const keep = 1 - hazeAmt;
      r = r * keep + hazeAir * hazeAmt;
      g = g * keep + hazeAir * hazeAmt;
      b = b * keep + hazeAir * hazeAmt;
    }

    if (needSpatial) {
      const l = luma[k];
      let delta = 0;
      if (fine) delta += tex * 1.8 * (l - fine[k]);
      if (med) delta += clr * 0.85 * (0.25 + 3 * l * (1 - l)) * (l - med[k]);
      if (delta !== 0) {
        const d255 = delta * 255;
        r += d255;
        g += d255;
        b += d255;
      }
    }

    const cr = clamp(r, 0, 255);
    const cg = clamp(g, 0, 255);
    const cb = clamp(b, 0, 255);
    if (maskBuf && m < 1) {
      dstPx[o] = dstPx[o] + (cr - dstPx[o]) * m;
      dstPx[o + 1] = dstPx[o + 1] + (cg - dstPx[o + 1]) * m;
      dstPx[o + 2] = dstPx[o + 2] + (cb - dstPx[o + 2]) * m;
    } else {
      dstPx[o] = cr;
      dstPx[o + 1] = cg;
      dstPx[o + 2] = cb;
    }
  }
}

// 8-band approximate HSL shift on sRGB 0..255 pixel for mock local rendering.
const BAND_HUES = [0, 30, 60, 120, 180, 240, 275, 315];
function applyHslPixel(r, g, b, hsl) {
  const rn = r / 255;
  const gn = g / 255;
  const bn = b / 255;
  const max = Math.max(rn, gn, bn);
  const min = Math.min(rn, gn, bn);
  const d = max - min;
  const l = (max + min) * 0.5;
  if (d < 1e-5) return [r, g, b];
  const s = d / (1 - Math.abs(2 * l - 1));
  let h;
  if (max === rn) h = ((gn - bn) / d + (gn < bn ? 6 : 0)) * 60;
  else if (max === gn) h = ((bn - rn) / d + 2) * 60;
  else h = ((rn - gn) / d + 4) * 60;
  let dh = 0;
  let ds = 0;
  let dl = 0;
  let wSum = 0;
  for (let i = 0; i < 8; i++) {
    let dist = Math.abs(h - BAND_HUES[i]);
    if (dist > 180) dist = 360 - dist;
    const w = Math.max(0, 1 - dist / 60);
    if (w > 0) {
      dh += w * hsl.h[i];
      ds += w * hsl.s[i];
      dl += w * hsl.l[i];
      wSum += w;
    }
  }
  if (wSum > 0) { dh /= wSum; ds /= wSum; dl /= wSum; }
  const h2 = (h + (dh / 100) * 30 + 360) % 360;
  const s2 = clamp(s * (1 + ds / 100), 0, 1);
  const l2 = clamp(l + (dl / 100) * 0.35 * s, 0, 1);
  const c = (1 - Math.abs(2 * l2 - 1)) * s2;
  const x = c * (1 - Math.abs(((h2 / 60) % 2) - 1));
  const m = l2 - c * 0.5;
  let r1 = 0;
  let g1 = 0;
  let b1 = 0;
  if (h2 < 60) [r1, g1, b1] = [c, x, 0];
  else if (h2 < 120) [r1, g1, b1] = [x, c, 0];
  else if (h2 < 180) [r1, g1, b1] = [0, c, x];
  else if (h2 < 240) [r1, g1, b1] = [0, x, c];
  else if (h2 < 300) [r1, g1, b1] = [x, 0, c];
  else [r1, g1, b1] = [c, 0, x];
  return [clamp((r1 + m) * 255, 0, 255), clamp((g1 + m) * 255, 0, 255), clamp((b1 + m) * 255, 0, 255)];
}

function applyLayers(px, p, {W, H, view, noCrop}) {
  const active = (p.layers || []).filter(layerHasEffect);
  if (!active.length) return;
  const {x: vx, y: vy, w: vw, h: vh, out_w: ow, out_h: oh} = view;
  const geo = geometry(p, W, H, {noCrop});
  const uv = [0, 0];
  const affine = computeAffineGrid(ow, oh, (gx, gy) => {
    geo(vx + (gx / ow) * vw, vy + (gy / oh) * vh, uv);
    return [uv[0] * W, uv[1] * H];
  });
  const [baseGr, baseGg, baseGb] = wbGains(p.wb);
  const maskBuf = new Float32Array(ow * oh);
  const scratchBuf = new Float32Array(ow * oh);

  for (const layer of active) {
    rasterizeStrokes(layer.strokes, affine, W, H, {outBuf: maskBuf, scratchBuf});
    const a = layer.adjustments;
    let gr = 1;
    let gg = 1;
    let gb = 1;
    if (a.wb && a.wb.mode !== "as_shot") {
      const [lr, lg, lb] = wbGains(a.wb);
      gr = lr / baseGr;
      gg = lg / baseGg;
      gb = lb / baseGb;
    }
    const exp = Math.pow(2, a.exposure || 0);
    gr *= exp;
    gg *= exp;
    gb *= exp;
    const doGain = gr !== 1 || gg !== 1 || gb !== 1;
    const doTone = a.contrast !== 0 || a.highlights !== 0 || a.shadows !== 0 || a.whites !== 0 || a.blacks !== 0 || !isIdCurve(a.curve?.rgb);
    const tone = doTone ? toneLut(a) : null;
    const sat = 1 + (a.saturation || 0) / 100;
    const vib = (a.vibrance || 0) / 100;
    const doSat = sat !== 1 || vib !== 0;
    const doHsl = hasHsl(a.hsl);
    const doPresence = (a.texture || 0) !== 0 || (a.clarity || 0) !== 0 || (a.dehaze || 0) !== 0;
    const chR = a.curve?.r ? curveLut(a.curve.r) : null;
    const chG = a.curve?.g ? curveLut(a.curve.g) : null;
    const chB = a.curve?.b ? curveLut(a.curve.b) : null;
    const doPixel = doGain || doTone || doSat || doHsl || !!chR || !!chG || !!chB;

    if (doPresence && !doPixel) {
      applyPresence(px, px, ow, oh, a, maskBuf);
      continue;
    }

    const outBuf = doPresence ? new Uint8ClampedArray(px) : px;
    for (let k = 0, o = 0; k < maskBuf.length; k++, o += 4) {
      const m = maskBuf[k];
      if (m <= 0) continue;
      let r = px[o];
      let g = px[o + 1];
      let bb = px[o + 2];
      if (doGain || doTone) {
        let lr = Math.pow(r / 255, 2.2) * gr;
        let lg = Math.pow(g / 255, 2.2) * gg;
        let lb = Math.pow(bb / 255, 2.2) * gb;
        if (tone) {
          r = tone[Math.min(4095, Math.max(0, (lr / 1.25) * 4095) | 0)];
          g = tone[Math.min(4095, Math.max(0, (lg / 1.25) * 4095) | 0)];
          bb = tone[Math.min(4095, Math.max(0, (lb / 1.25) * 4095) | 0)];
        } else {
          r = Math.pow(clamp(lr, 0, 1), 1 / 2.2) * 255;
          g = Math.pow(clamp(lg, 0, 1), 1 / 2.2) * 255;
          bb = Math.pow(clamp(lb, 0, 1), 1 / 2.2) * 255;
        }
      }
      if (doSat) {
        const l = 0.2126 * r + 0.7152 * g + 0.0722 * bb;
        const mx = r > g ? (r > bb ? r : bb) : (g > bb ? g : bb);
        const mn = r < g ? (r < bb ? r : bb) : (g < bb ? g : bb);
        const s0 = mx > 0 ? (mx - mn) / mx : 0;
        const f = sat * (1 + vib * (1 - s0));
        r = l + (r - l) * f;
        g = l + (g - l) * f;
        bb = l + (bb - l) * f;
      }
      if (doHsl) [r, g, bb] = applyHslPixel(clamp(r, 0, 255), clamp(g, 0, 255), clamp(bb, 0, 255), a.hsl);
      if (chR) r = chR[clamp(r | 0, 0, 255)] * 255;
      if (chG) g = chG[clamp(g | 0, 0, 255)] * 255;
      if (chB) bb = chB[clamp(bb | 0, 0, 255)] * 255;
      if (doPresence) {
        outBuf[o] = clamp(r, 0, 255);
        outBuf[o + 1] = clamp(g, 0, 255);
        outBuf[o + 2] = clamp(bb, 0, 255);
      } else {
        px[o] = px[o] + (clamp(r, 0, 255) - px[o]) * m;
        px[o + 1] = px[o + 1] + (clamp(g, 0, 255) - px[o + 1]) * m;
        px[o + 2] = px[o + 2] + (clamp(bb, 0, 255) - px[o + 2]) * m;
      }
    }
    if (doPresence) applyPresence(px, outBuf, ow, oh, a, maskBuf);
  }
}

// Renders out_w x out_h RGBA8 pixels of the view rectangle. p is a full params object; base is
// buildBase(W, H, variant) (built on the fly when omitted).
export function renderFrame(p, {W, H, variant = 0, view, base}) {
  const {x: vx, y: vy, w: vw, h: vh, out_w: ow, out_h: oh} = view;
  const noCrop = (view.flags || []).includes("no_crop");
  const b = base || buildBase(W, H, variant);
  const {data, bw, bh} = b;
  const crop = noCrop ? {x: 0, y: 0, w: 1, h: 1, angle: 0} : p.crop;
  const rot = p.rotate;
  const flip = p.flip_h;
  const ang = (crop.angle * Math.PI) / 180;
  const cos = Math.cos(ang);
  const sin = Math.sin(ang);
  const cxp = (crop.x + crop.w / 2) * W;
  const cyp = (crop.y + crop.h / 2) * H;
  const cwW = crop.w * W;
  const chH = crop.h * H;
  const [gr0, gg0, gb0] = wbGains(p.wb);
  const exp = Math.pow(2, p.exposure);
  const gr = gr0 * exp / 16;
  const gg = gg0 * exp / 16;
  const gb = gb0 * exp / 16;
  const lut = linearLut(p);
  const sat = 1 + p.saturation / 100;
  const vib = p.vibrance / 100;
  const doSat = sat !== 1 || vib !== 0;
  const doHsl = hasHsl(p.hsl);
  const chR = p.curve.r ? curveLut(p.curve.r) : null;
  const chG = p.curve.g ? curveLut(p.curve.g) : null;
  const chB = p.curve.b ? curveLut(p.curve.b) : null;
  const vignette = p.lens.vignette ? 0 : 0.25;
  const px = new Uint8ClampedArray(ow * oh * 4);
  const idx = (v) => (v >= 1 ? 4095 : (Math.sqrt(v) * 4095) | 0);
  let o = 0;
  for (let j = 0; j < oh; j++) {
    const dyy = vy + ((j + 0.5) / oh) * vh;
    for (let i = 0; i < ow; i++) {
      let dx = vx + ((i + 0.5) / ow) * vw;
      const dy = dyy;
      if (flip) dx = 1 - dx;
      let cx;
      let cy;
      if (rot === 0) { cx = dx; cy = dy; }
      else if (rot === 90) { cx = dy; cy = 1 - dx; }
      else if (rot === 180) { cx = 1 - dx; cy = 1 - dy; }
      else { cx = 1 - dy; cy = dx; }
      const ox = (cx - 0.5) * cwW;
      const oy = (cy - 0.5) * chH;
      const u = (cxp + ox * cos + oy * sin) / W;
      const v = (cyp - ox * sin + oy * cos) / H;
      if (u < 0 || u >= 1 || v < 0 || v >= 1) { px[o + 3] = 255; o += 4; continue; }
      const q = (((v * bh) | 0) * bw + ((u * bw) | 0)) * 3;
      let fr = data[q] * gr;
      let fg = data[q + 1] * gg;
      let fb = data[q + 2] * gb;
      if (vignette) {
        const ddx = u - 0.5;
        const ddy = v - 0.5;
        const f = 1 - vignette * (ddx * ddx + ddy * ddy) * 2;
        fr *= f; fg *= f; fb *= f;
      }
      let r = lut[idx(fr)];
      let g = lut[idx(fg)];
      let bb = lut[idx(fb)];
      if (doSat) {
        const l = 0.2126 * r + 0.7152 * g + 0.0722 * bb;
        const mx = r > g ? (r > bb ? r : bb) : (g > bb ? g : bb);
        const mn = r < g ? (r < bb ? r : bb) : (g < bb ? g : bb);
        const s0 = mx > 0 ? (mx - mn) / mx : 0;
        const f = sat * (1 + vib * (1 - s0));
        r = l + (r - l) * f; g = l + (g - l) * f; bb = l + (bb - l) * f;
      }
      if (doHsl) [r, g, bb] = applyHslPixel(clamp(r, 0, 255), clamp(g, 0, 255), clamp(bb, 0, 255), p.hsl);
      if (chR) r = chR[clamp(r | 0, 0, 255)] * 255;
      if (chG) g = chG[clamp(g | 0, 0, 255)] * 255;
      if (chB) bb = chB[clamp(bb | 0, 0, 255)] * 255;
      px[o] = r; px[o + 1] = g; px[o + 2] = bb; px[o + 3] = 255;
      o += 4;
    }
  }
  applyPresence(px, px, ow, oh, p);
  if (Array.isArray(p.layers) && p.layers.length > 0) applyLayers(px, p, {W, H, view, noCrop});
  return px;
}

export function histogram(pixels, pixelCount) {
  const r = new Array(256).fill(0);
  const g = new Array(256).fill(0);
  const b = new Array(256).fill(0);
  const luma = new Array(256).fill(0);
  const n = pixels.length / 4;
  for (let k = 0; k < pixels.length; k += 4) {
    r[pixels[k]]++; g[pixels[k + 1]]++; b[pixels[k + 2]]++;
    luma[Math.round(0.2126 * pixels[k] + 0.7152 * pixels[k + 1] + 0.0722 * pixels[k + 2])]++;
  }
  // scale the sample counts to the reported pixel count
  const s = pixelCount / n;
  const sc = (a) => a.map((v) => Math.round(v * s));
  return {bins: 256, pixels: pixelCount, r: sc(r), g: sc(g), b: sc(b), luma: sc(luma)};
}

// The white balance that makes the scene point neutral (before any user white balance).
export function wbPick(p, {W, H, variant = 0}, x, y, noCrop) {
  const geo = geometry(p, W, H, {noCrop});
  const uv = [0, 0];
  const c = [0, 0, 0];
  let r = 0;
  let g = 0;
  let b = 0;
  for (let dy = -2; dy <= 2; dy++) {
    for (let dx = -2; dx <= 2; dx++) {
      geo(clamp(x + dx / 1000, 0, 1), clamp(y + dy / 1000, 0, 1), uv);
      scene(uv[0], uv[1], W / H, variant, c);
      r += c[0]; g += c[1]; b += c[2];
    }
  }
  r /= 25; g /= 25; b /= 25;
  if (Math.max(r, g, b) >= 1) return {wb: null, reason: "clipped"};
  if (0.2126 * r + 0.7152 * g + 0.0722 * b < 0.005 || Math.min(r, g, b) <= 0) return {wb: null, reason: "too_dark"};
  const k = -Math.log2(r / b) / 0.8;
  const temp = clamp(Math.round(AS_SHOT.temp * Math.pow(2, k)), 2000, 50000);
  const rg = Math.pow(2, 0.35 * k);
  const bg = Math.pow(2, -0.45 * k);
  const gGain = ((r * rg + b * bg) / 2) / g;
  const tint = clamp(Math.round(AS_SHOT.tint - (Math.log2(gGain) / 0.4) * 150), -150, 150);
  return {wb: {mode: "custom", temp, tint}, reason: null};
}

// The WP-00 diagnostic chart: hue bars over a grey step wedge, with an exposure gain.
export function chart(w, h, exposure) {
  const px = new Uint8ClampedArray(w * h * 4);
  const gain = Math.pow(2, exposure);
  const enc = (v) => 255 * Math.pow(clamp(v, 0, 1), 1 / 2.2);
  let o = 0;
  for (let j = 0; j < h; j++) {
    for (let i = 0; i < w; i++) {
      const u = i / w;
      const v = j / h;
      let r;
      let g;
      let b;
      if (v < 0.5) {
        const p = PATCHES[Math.min(7, Math.floor(u * 8))];
        [r, g, b] = p.map((x) => x * 1.6);
      } else if (v < 0.75) {
        r = g = b = 0.18 * Math.pow(2, Math.floor(u * 11) - 8);
      } else {
        r = g = b = Math.pow(u, 2.2);
      }
      px[o] = enc(r * gain); px[o + 1] = enc(g * gain); px[o + 2] = enc(b * gain); px[o + 3] = 255;
      o += 4;
    }
  }
  return px;
}
