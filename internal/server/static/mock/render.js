// mock/render.js - synthetic frames for the mock Develop endpoints (API.md 6.3, 6.4) and the
// WP-00 test chart. A procedural scene (sky, sun, ground, colour patches, grey ramp and an
// orientation marker) is developed with a crude pipeline that visibly honours white balance,
// exposure, tone sliders, curves, saturation/vibrance, crop (with angle), rotate, flip_h and the
// view rectangle. It is a stand-in for the C core, not an imitation of its maths.
import {clamp} from "./util.js";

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
      if (chR) r = chR[clamp(r | 0, 0, 255)] * 255;
      if (chG) g = chG[clamp(g | 0, 0, 255)] * 255;
      if (chB) bb = chB[clamp(bb | 0, 0, 255)] * 255;
      px[o] = r; px[o + 1] = g; px[o + 2] = bb; px[o + 3] = 255;
      o += 4;
    }
  }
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
