// modules/develop/geometry.js - the Develop canvas and crop-tool maths. Pure; unit-tested.
//
// Coordinates:
//   canvas    device pixels of the stage canvas, origin top-left
//   developed normalised [0,1]² of the developed image (after crop, rotate, flip): what a render
//             view rectangle is made of (API.md 6.3). With the crop tool open the frames are
//             rendered with the "no_crop" flag and "developed" means the uncropped picture.
//   upright   pixels of the upright image (EXIF orientation applied, nothing else): the space of
//             crop.x/y/w/h (PARAMS.md 6). W × H is its full-resolution size.
//
// A view is {s, cx, cy}: s device pixels per developed pixel (1 = 1:1) and the developed point
// (cx, cy) shown at the centre of the canvas. C = {w, h} is the canvas size, D = {w, h} the
// developed size in pixels at full resolution.

const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));

// ---- sizes ------------------------------------------------------------------------------------

// The upright size from the open response's `full` (developed size without crop, which is
// rotated when the stored rotate is 90 or 270).
export function uprightSize(full, rotate) {
  return rotate === 90 || rotate === 270 ? {w: full.height, h: full.width} : {w: full.width, h: full.height};
}

// PARAMS.md 6: round(crop.w × W) × round(crop.h × H), each at least 1, exchanged for 90/270.
export function developedSize(p, W, H, {noCrop = false} = {}) {
  const cw = noCrop ? 1 : p.crop.w;
  const ch = noCrop ? 1 : p.crop.h;
  const w = Math.max(1, Math.round(cw * W));
  const h = Math.max(1, Math.round(ch * H));
  return p.rotate === 90 || p.rotate === 270 ? {w: h, h: w} : {w, h};
}

// ---- views ------------------------------------------------------------------------------------

export const fitScale = (C, D) => Math.min(C.w / D.w, C.h / D.h);
export const fillScale = (C, D) => Math.max(C.w / D.w, C.h / D.h);

export function scaleFor(mode, C, D, s = 1) {
  if (mode === "fit") return fitScale(C, D);
  if (mode === "fill") return fillScale(C, D);
  if (mode === "1:1") return 1;
  return s;
}

// Keep the view inside the image: when the image is wider than the canvas the centre may move
// so that the image edge reaches the canvas edge, no further; otherwise it is centred.
export function clampView(view, C, D) {
  const vw = C.w / (view.s * D.w);
  const vh = C.h / (view.s * D.h);
  return {
    ...view,
    cx: vw >= 1 ? 0.5 : clamp(view.cx, vw / 2, 1 - vw / 2),
    cy: vh >= 1 ? 0.5 : clamp(view.cy, vh / 2, 1 - vh / 2),
  };
}

// Where the whole developed image lands on the canvas: top-left and drawn size.
export function placement(view, C, D) {
  const iw = D.w * view.s;
  const ih = D.h * view.s;
  return {ox: C.w / 2 - view.cx * iw, oy: C.h / 2 - view.cy * ih, iw, ih};
}

// The render request for a view: the visible rectangle of the developed image and an output
// size that fills it at the canvas's pixel density (times `quality`, < 1 while dragging).
export function visibleRect(view, C, D, quality = 1) {
  let w = Math.min(1, C.w / (view.s * D.w));
  let h = Math.min(1, C.h / (view.s * D.h));
  let x = clamp(view.cx - w / 2, 0, 1 - w);
  let y = clamp(view.cy - h / 2, 0, 1 - h);
  // Floating point must never make x + w exceed 1 (API.md 6.3 rejects it).
  if (x + w > 1) x = Math.max(0, 1 - w);
  if (y + h > 1) y = Math.max(0, 1 - h);
  w = Math.min(w, 1 - x);
  h = Math.min(h, 1 - y);
  const q = clamp(quality, 0.05, 1);
  const out_w = clamp(Math.round(w * D.w * view.s * q), 1, 8192);
  const out_h = clamp(Math.round(h * D.h * view.s * q), 1, 8192);
  return {x, y, w, h, out_w, out_h};
}

// Canvas rectangle a frame of developed rectangle `r` covers under `view`.
export function destRect(r, view, C, D) {
  const {ox, oy, iw, ih} = placement(view, C, D);
  return {x: ox + r.x * iw, y: oy + r.y * ih, w: r.w * iw, h: r.h * ih};
}

export function canvasToDeveloped(px, py, view, C, D) {
  const {ox, oy, iw, ih} = placement(view, C, D);
  return {x: (px - ox) / iw, y: (py - oy) / ih};
}

export function developedToCanvas(x, y, view, C, D) {
  const {ox, oy, iw, ih} = placement(view, C, D);
  return {x: ox + x * iw, y: oy + y * ih};
}

export const MAX_SCALE = 8;
export const minScale = (C, D) => Math.min(fitScale(C, D), 1) * 0.5;

// Zoom to scale s so that the developed point under canvas point (px, py) stays there.
export function zoomAt(view, s, px, py, C, D) {
  const ns = clamp(s, minScale(C, D), MAX_SCALE);
  const p = canvasToDeveloped(px, py, view, C, D);
  const iw = D.w * ns;
  const ih = D.h * ns;
  return clampView({...view, s: ns, cx: p.x - (px - C.w / 2) / iw, cy: p.y - (py - C.h / 2) / ih, mode: null}, C, D);
}

export function panBy(view, dx, dy, C, D) {
  return clampView({...view, cx: view.cx - dx / (D.w * view.s), cy: view.cy - dy / (D.h * view.s)}, C, D);
}

// ---- upright ↔ developed-without-crop (crop tool) --------------------------------------------

// PARAMS.md 6 / PIPELINE.md 6 with the crop left out: rotate (clockwise quarter turns), then flip.
export function uprightToDisplay(u, v, rotate, flip) {
  let a;
  let b;
  if (rotate === 90) { a = 1 - v; b = u; }
  else if (rotate === 180) { a = 1 - u; b = 1 - v; }
  else if (rotate === 270) { a = v; b = 1 - u; }
  else { a = u; b = v; }
  return {x: flip ? 1 - a : a, y: b};
}

export function displayToUpright(x, y, rotate, flip) {
  const a = flip ? 1 - x : x;
  if (rotate === 90) return {u: y, v: 1 - a};
  if (rotate === 180) return {u: 1 - a, v: 1 - y};
  if (rotate === 270) return {u: 1 - y, v: a};
  return {u: a, v: y};
}

// ---- upright ↔ developed (full geometry: crop + straighten angle + rotate + flip_h) ----------
// Matches core/src/geometry/developed.c (okp__geom_dev_to_base) and mock/render.js geometry().

export function developedToUpright(dx, dy, p, W, H, {noCrop = false} = {}) {
  const crop = noCrop ? {x: 0, y: 0, w: 1, h: 1, angle: 0} : p.crop;
  const ax = p.flip_h ? 1 - dx : dx;
  let sx;
  let sy;
  if (p.rotate === 90) { sx = dy; sy = 1 - ax; }
  else if (p.rotate === 180) { sx = 1 - ax; sy = 1 - dy; }
  else if (p.rotate === 270) { sx = 1 - dy; sy = ax; }
  else { sx = ax; sy = dy; }
  const cw = crop.w * W;
  const ch = crop.h * H;
  const cx = (crop.x + crop.w / 2) * W;
  const cy = (crop.y + crop.h / 2) * H;
  const rad = (crop.angle * Math.PI) / 180;
  const cos = Math.cos(rad);
  const sin = Math.sin(rad);
  const lx = (sx - 0.5) * cw;
  const ly = (sy - 0.5) * ch;
  return {
    u: (cx + lx * cos + ly * sin) / W,
    v: (cy - lx * sin + ly * cos) / H,
  };
}

export function uprightToDeveloped(u, v, p, W, H, {noCrop = false} = {}) {
  const crop = noCrop ? {x: 0, y: 0, w: 1, h: 1, angle: 0} : p.crop;
  const cw = crop.w * W;
  const ch = crop.h * H;
  const cx = (crop.x + crop.w / 2) * W;
  const cy = (crop.y + crop.h / 2) * H;
  const ox = u * W - cx;
  const oy = v * H - cy;
  const rad = (crop.angle * Math.PI) / 180;
  const cos = Math.cos(rad);
  const sin = Math.sin(rad);
  const lx = ox * cos - oy * sin;
  const ly = ox * sin + oy * cos;
  const sx = lx / cw + 0.5;
  const sy = ly / ch + 0.5;
  let ax;
  let ay;
  if (p.rotate === 90) { ax = 1 - sy; ay = sx; }
  else if (p.rotate === 180) { ax = 1 - sx; ay = 1 - sy; }
  else if (p.rotate === 270) { ax = sy; ay = 1 - sx; }
  else { ax = sx; ay = sy; }
  return {x: p.flip_h ? 1 - ax : ax, y: ay};
}

// Brush radius in canvas device pixels: diameter `size` is a fraction of the shorter UNCROPPED
// upright side min(W, H), and one developed pixel equals one upright pixel (up to integer rounding).
export function brushRadiusCanvas(size, W, H, view) {
  return (size * Math.min(W, H) * view.s) / 2;
}

// ---- crop frames ------------------------------------------------------------------------------

// A frame is the crop in upright pixels: centre, size and angle (degrees, PARAMS.md 2).
export function cropToFrame(crop, W, H) {
  return {cx: (crop.x + crop.w / 2) * W, cy: (crop.y + crop.h / 2) * H, w: crop.w * W, h: crop.h * H, angle: crop.angle};
}

const r6 = (v) => Math.round(v * 1e6) / 1e6;

export function frameToCrop(f, W, H) {
  let w = clamp(r6(f.w / W), 0.01, 1);
  let h = clamp(r6(f.h / H), 0.01, 1);
  let x = clamp(r6(f.cx / W - w / 2), 0, 1);
  let y = clamp(r6(f.cy / H - h / 2), 0, 1);
  if (x + w > 1) x = r6(1 - w);
  if (y + h > 1) y = r6(1 - h);
  if (x + w > 1) w = r6(1 - x);
  if (y + h > 1) h = r6(1 - y);
  return {x, y, w, h, angle: r6(clamp(f.angle, -45, 45))};
}

// Local axes of a frame in upright pixels. PIPELINE.md 6 step 3: a local offset (lx, ly) maps to
// (lx·cos a + ly·sin a, −lx·sin a + ly·cos a), so the frame is the picture turned the other way.
export function axes(angle) {
  const a = (angle * Math.PI) / 180;
  return {ex: [Math.cos(a), -Math.sin(a)], ey: [Math.sin(a), Math.cos(a)]};
}

// Local position (sx, sy in −1..1) of a frame → upright pixels.
export function framePoint(f, sx, sy) {
  const {ex, ey} = axes(f.angle);
  const lx = (sx * f.w) / 2;
  const ly = (sy * f.h) / 2;
  return [f.cx + lx * ex[0] + ly * ey[0], f.cy + lx * ex[1] + ly * ey[1]];
}

// Corners in the order top-left, top-right, bottom-right, bottom-left (frame-local).
export const corners = (f) => [[-1, -1], [1, -1], [1, 1], [-1, 1]].map(([sx, sy]) => framePoint(f, sx, sy));

// Upright pixel → frame-local offset.
export function toLocal(f, px, py) {
  const {ex, ey} = axes(f.angle);
  const dx = px - f.cx;
  const dy = py - f.cy;
  return [dx * ex[0] + dy * ex[1], dx * ey[0] + dy * ey[1]];
}

// The turned frame lies inside the image, and so does its rectangle before the turn
// (crop.x + crop.w ≤ 1 and crop.y + crop.h ≤ 1).
export function frameFits(f, W, H) {
  const e = 1e-6 * Math.max(W, H);
  for (const [x, y] of corners(f)) if (x < -e || y < -e || x > W + e || y > H + e) return false;
  return f.cx - f.w / 2 >= -e && f.cy - f.h / 2 >= -e && f.cx + f.w / 2 <= W + e && f.cy + f.h / 2 <= H + e;
}

// Largest t in [0, 1] for which make(t) fits (make(0) is assumed to fit).
function bisect(make, W, H) {
  if (frameFits(make(1), W, H)) return 1;
  let lo = 0;
  let hi = 1;
  for (let i = 0; i < 32; i++) {
    const mid = (lo + hi) / 2;
    if (frameFits(make(mid), W, H)) lo = mid; else hi = mid;
  }
  return lo;
}

const minSide = (W, H) => ({w: 0.01 * W, h: 0.01 * H});

// Shrink a frame about its centre until it fits (after straightening or an aspect change).
// When even the smallest frame does not fit at this centre, the centre moves to the image's.
export function shrinkToFit(f, W, H) {
  if (frameFits(f, W, H)) return f;
  const m = minSide(W, H);
  const at = (c) => (t) => ({...c, w: Math.max(m.w, c.w * t), h: Math.max(m.h, c.h * t)});
  let base = f;
  if (!frameFits(at(f)(0), W, H)) base = {...f, cx: W / 2, cy: H / 2};
  const t = bisect(at(base), W, H);
  return at(base)(t);
}

// Drag handle (hx, hy) ∈ {−1, 0, 1}² of frame `start` to upright pixel (px, py). The opposite
// corner or edge stays put. `ratio` (upright w / h) locks the aspect, null leaves it free.
export function dragHandle(start, hx, hy, px, py, W, H, ratio = null) {
  const {ex, ey} = axes(start.angle);
  const m = minSide(W, H);
  const F = framePoint(start, -hx, -hy); // fixed point (for an edge: the middle of the opposite edge)
  const lx = (px - F[0]) * ex[0] + (py - F[1]) * ex[1];
  const ly = (px - F[0]) * ey[0] + (py - F[1]) * ey[1];
  let w = hx ? Math.max(m.w, hx * lx) : start.w;
  let h = hy ? Math.max(m.h, hy * ly) : start.h;
  if (ratio) {
    if (hx && hy) {
      if (w / ratio > h) h = w / ratio; else w = h * ratio;
    } else if (hx) h = w / ratio;
    else w = h * ratio;
    if (w < m.w) { w = m.w; h = w / ratio; }
    if (h < m.h) { h = m.h; w = h * ratio; }
  }
  const make = (t) => {
    const ww = start.w + (w - start.w) * t;
    const hh = start.h + (h - start.h) * t;
    // For an edge handle the frame grows from the opposite edge and stays centred across it.
    const ox = hx ? (hx * ww) / 2 : 0;
    const oy = hy ? (hy * hh) / 2 : 0;
    const bx = F[0] + ox * ex[0] + oy * ey[0];
    const by = F[1] + ox * ex[1] + oy * ey[1];
    return {cx: bx, cy: by, w: ww, h: hh, angle: start.angle};
  };
  // With an edge handle F is the opposite edge's middle; the centre then sits half a size away.
  const t = bisect(make, W, H);
  return make(t);
}

// Move a frame by (dx, dy) upright pixels, sliding along the image edges.
export function moveFrame(start, dx, dy, W, H) {
  const tx = bisect((t) => ({...start, cx: start.cx + dx * t}), W, H);
  const f1 = {...start, cx: start.cx + dx * tx};
  const ty = bisect((t) => ({...f1, cy: f1.cy + dy * t}), W, H);
  return {...f1, cy: f1.cy + dy * ty};
}

// Turn a frame to `angle`, shrinking it about its centre so it stays inside. Pass the frame from
// the start of the gesture so that turning back restores its size.
export function setAngle(base, angle, W, H) {
  return shrinkToFit({...base, angle: clamp(angle, -45, 45)}, W, H);
}

// The largest frame of aspect `ratio` (upright w / h) at the frame's centre that fits.
export function setAspect(f, ratio, W, H) {
  if (!ratio) return f;
  let w = Math.min(W, H * ratio);
  let h = w / ratio;
  const out = shrinkToFit({...f, w, h}, W, H);
  // A frame squeezed against an edge comes out tiny: take the centred one then.
  if (out.w * out.h < 0.25 * w * h) {
    const c = shrinkToFit({...f, cx: W / 2, cy: H / 2, w, h}, W, H);
    if (c.w * c.h > out.w * out.h) return c;
  }
  return out;
}

// Aspect presets: display ratio (width / height of the developed picture), null = free,
// "original" = the upright image's own ratio.
export const ASPECTS = [
  {id: "free", label: "Free", ratio: null},
  {id: "original", label: "Original", ratio: "original"},
  {id: "1:1", label: "1 × 1", ratio: 1},
  {id: "4:5", label: "4 × 5", ratio: 5 / 4},
  {id: "5:7", label: "5 × 7", ratio: 7 / 5},
  {id: "2:3", label: "2 × 3", ratio: 3 / 2},
  {id: "3:4", label: "3 × 4", ratio: 4 / 3},
  {id: "16:9", label: "16 × 9", ratio: 16 / 9},
];

// Upright w / h for an aspect preset, in the orientation (landscape/portrait) asked for. With
// rotate 90 or 270 the developed picture is the upright one turned, so the ratio is inverted.
// "Original" is the upright image's own ratio, whatever its orientation; the portrait toggle
// turns it the other way. The others are landscape unless `portrait`.
export function uprightRatio(aspect, {W, H, rotate, portrait}) {
  if (!aspect || aspect.ratio === null) return null;
  if (aspect.ratio === "original") return portrait ? H / W : W / H;
  const r = aspect.ratio < 1 ? 1 / aspect.ratio : aspect.ratio;
  const display = portrait ? 1 / r : r;
  return rotate === 90 || rotate === 270 ? 1 / display : display;
}
