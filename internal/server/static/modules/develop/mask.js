// modules/develop/mask.js - pure selective brush mask maths: document stroke/point budget,
// Ramer-Douglas-Peucker path simplification, exact smoothstep feather coverage, and fast affine
// bounding-box rasterisation shared by the live mask preview overlay and the mock renderer.
// No DOM dependency: unit-tested under Node (tests/ui/layers.test.mjs).
//
// Wire-contract semantics:
//   - size: diameter as fraction of shorter UNCROPPED upright side min(W, H), in [0.001, 1]
//   - feather: fractional soft outer band in [0, 1] (0 = hard, 1 = soft all the way, smoothstep)
//   - points: 1+ pairs [x, y] in [0, 1] uncropped upright space
//   - single dabs (1 point) and continuous connected segments (2+ points)
//   - max coverage within each stroke; sequential max for paint, multiply by (1 - alpha) for erase
import {LAYER_LIMITS, f32, layersOf} from "./schema.js";

const clamp01 = (v) => (v <= 0 ? 0 : v >= 1 ? 1 : v);

// ---- document budgets -------------------------------------------------------------------------

export function layerStrokeStats(layer) {
  const strokes = Array.isArray(layer?.strokes) ? layer.strokes : [];
  let points = 0;
  for (const st of strokes) points += Array.isArray(st?.points) ? st.points.length : 0;
  return {strokes: strokes.length, points};
}

export function docStrokeStats(params) {
  const layers = layersOf(params);
  let strokes = 0;
  let points = 0;
  for (const layer of layers) {
    const s = layerStrokeStats(layer);
    strokes += s.strokes;
    points += s.points;
  }
  return {
    layers: layers.length,
    strokes,
    points,
    remainingLayers: Math.max(0, LAYER_LIMITS.maxLayers - layers.length),
    remainingStrokes: Math.max(0, LAYER_LIMITS.maxStrokes - strokes),
    remainingPoints: Math.max(0, LAYER_LIMITS.maxPoints - points),
  };
}

// ---- distance & feather maths -----------------------------------------------------------------

// Squared Euclidean distance from point (px, py) to segment (ax, ay)-(bx, by).
export function pointToSegmentDistSq(px, py, ax, ay, bx, by) {
  const abx = bx - ax;
  const aby = by - ay;
  const apx = px - ax;
  const apy = py - ay;
  const lenSq = abx * abx + aby * aby;
  if (lenSq <= 1e-12) return apx * apx + apy * apy;
  let t = (apx * abx + apy * aby) / lenSq;
  if (t < 0) t = 0;
  else if (t > 1) t = 1;
  const dx = apx - t * abx;
  const dy = apy - t * aby;
  return dx * dx + dy * dy;
}

// Smoothstep coverage alpha in [0, 1] for squared distance `d2` from stroke centerline, given
// brush radius `radius` (in upright pixels) and `feather` in [0, 1].
export function strokeAlphaFromDistSq(d2, radius, feather) {
  const r2 = radius * radius;
  if (d2 >= r2 || radius <= 0) return 0;
  if (feather <= 0) return 1;
  const r = Math.sqrt(d2) / radius;
  const inner = 1 - feather;
  if (r <= inner) return 1;
  const t = (r - inner) / feather;
  if (t >= 1) return 0;
  return 1 - t * t * (3 - 2 * t);
}

// Exact point-sampled mask coverage in [0, 1] at uncropped upright coordinate (u, v).
export function evaluateMaskAtUpright(strokes, u, v, W, H) {
  if (!Array.isArray(strokes) || !strokes.length) return 0;
  const minSide = Math.min(W, H);
  const px = u * W;
  const py = v * H;
  let m = 0;
  for (const st of strokes) {
    const pts = st?.points;
    if (!Array.isArray(pts) || !pts.length) continue;
    const radius = (st.size * minSide) / 2;
    const r2 = radius * radius;
    let minD2 = Infinity;
    if (pts.length === 1) {
      const dx = px - pts[0][0] * W;
      const dy = py - pts[0][1] * H;
      minD2 = dx * dx + dy * dy;
    } else {
      for (let i = 0; i < pts.length - 1; i++) {
        const d2 = pointToSegmentDistSq(px, py, pts[i][0] * W, pts[i][1] * H, pts[i + 1][0] * W, pts[i + 1][1] * H);
        if (d2 < minD2) minD2 = d2;
      }
    }
    if (minD2 >= r2) continue;
    const a = strokeAlphaFromDistSq(minD2, radius, st.feather);
    if (a <= 0) continue;
    m = st.erase ? m * (1 - a) : (a > m ? a : m);
  }
  return m;
}

// ---- path simplification ----------------------------------------------------------------------

// Iterative Ramer-Douglas-Peucker in upright pixels (points: [[u, v], ...]).
function rdpIndices(pts, W, H, eps) {
  const n = pts.length;
  if (n <= 2) return Array.from({length: n}, (_, i) => i);
  const keep = new Uint8Array(n);
  keep[0] = 1;
  keep[n - 1] = 1;
  const epsSq = eps * eps;
  const stack = [[0, n - 1]];
  while (stack.length) {
    const [lo, hi] = stack.pop();
    if (hi - lo <= 1) continue;
    const ax = pts[lo][0] * W;
    const ay = pts[lo][1] * H;
    const bx = pts[hi][0] * W;
    const by = pts[hi][1] * H;
    let bestIdx = -1;
    let bestD2 = -1;
    for (let i = lo + 1; i < hi; i++) {
      const d2 = pointToSegmentDistSq(pts[i][0] * W, pts[i][1] * H, ax, ay, bx, by);
      if (d2 > bestD2) { bestD2 = d2; bestIdx = i; }
    }
    if (bestD2 > epsSq && bestIdx > lo && bestIdx < hi) {
      keep[bestIdx] = 1;
      stack.push([lo, bestIdx], [bestIdx, hi]);
    }
  }
  const out = [];
  for (let i = 0; i < n; i++) if (keep[i]) out.push(i);
  return out;
}

function dedupeRounded(pts) {
  const out = [];
  for (const pt of pts) {
    const x = f32(clamp01(pt[0]));
    const y = f32(clamp01(pt[1]));
    const prev = out[out.length - 1];
    if (prev && prev[0] === x && prev[1] === y) continue;
    out.push([x, y]);
  }
  return out;
}

// Simplify a raw stroke polyline to fit the wire contract ([0, 1] float32, >= 1 point, <= maxPoints).
export function simplifyStrokePoints(rawPoints, {W = 1000, H = 1000, size = 0.1, maxPoints = LAYER_LIMITS.maxPoints, tolerancePx = null} = {}) {
  if (!Array.isArray(rawPoints) || !rawPoints.length) return [];
  const cap = Math.max(1, Math.min(LAYER_LIMITS.maxPoints, Math.floor(maxPoints)));
  const cleaned = dedupeRounded(rawPoints);
  if (!cleaned.length) return [];
  if (cleaned.length === 1 || cap === 1) return [cleaned[0]];

  // Collapse sub-pixel jitter drags into a clean single dab.
  let maxMoveSq = 0;
  const x0 = cleaned[0][0] * W;
  const y0 = cleaned[0][1] * H;
  for (let i = 1; i < cleaned.length; i++) {
    const dx = cleaned[i][0] * W - x0;
    const dy = cleaned[i][1] * H - y0;
    const d2 = dx * dx + dy * dy;
    if (d2 > maxMoveSq) maxMoveSq = d2;
  }
  if (maxMoveSq < 0.25) return [cleaned[0]];
  if (cap === 2) return dedupeRounded([cleaned[0], cleaned[cleaned.length - 1]]);

  const minSide = Math.min(W, H);
  const baseEps = tolerancePx ?? Math.max(0.5, size * minSide * 0.025);
  let idxs = rdpIndices(cleaned, W, H, baseEps);

  // If the simplified polyline still exceeds remaining point budget, adaptively increase tolerance.
  if (idxs.length > cap) {
    let lo = baseEps;
    let hi = Math.max(baseEps * 2, Math.hypot(W, H));
    let best = null;
    for (let iter = 0; iter < 18; iter++) {
      const mid = (lo + hi) * 0.5;
      const cand = rdpIndices(cleaned, W, H, mid);
      if (cand.length <= cap) {
        best = cand;
        hi = mid;
      } else {
        lo = mid;
      }
    }
    if (best && best.length <= cap) {
      idxs = best;
    } else {
      // Uniform fallback preserving both endpoints.
      idxs = [];
      for (let k = 0; k < cap; k++) {
        idxs.push(Math.round((k * (cleaned.length - 1)) / (cap - 1)));
      }
    }
  }
  const out = dedupeRounded(idxs.map((i) => cleaned[i]));
  return out.length ? out.slice(0, cap) : [cleaned[0]];
}

// ---- fast affine bounding-box rasteriser ------------------------------------------------------

// Computes the exact affine mapping between a grid of pixel centers (i + 0.5, j + 0.5) and
// upright pixel coordinates (ux, uy), plus its inverse for tight stroke bounding boxes.
// `pixelToUprightPx(gx, gy)` maps grid coordinates (0..gw, 0..gh) to [ux, uy] in upright pixels.
export function computeAffineGrid(gw, gh, pixelToUprightPx) {
  const [ux0, uy0] = pixelToUprightPx(0.5, 0.5);
  const [ux1, uy1] = pixelToUprightPx(1.5, 0.5);
  const [ux2, uy2] = pixelToUprightPx(0.5, 1.5);
  const uxDx = ux1 - ux0;
  const uyDx = uy1 - uy0;
  const uxDy = ux2 - ux0;
  const uyDy = uy2 - uy0;
  const det = uxDx * uyDy - uxDy * uyDx;
  const invDet = Math.abs(det) > 1e-12 ? 1 / det : 0;
  return {
    gw, gh, ux0, uy0, uxDx, uyDx, uxDy, uyDy,
    // Inverse 2×2 matrix for (dux, duy) → (di, dj)
    invA: uyDy * invDet,
    invB: -uxDy * invDet,
    invC: -uyDx * invDet,
    invD: uxDx * invDet,
    // How many grid pixels correspond to 1 upright pixel along grid x and y.
    pxPerUprightX: Math.hypot(uyDy * invDet, uxDy * invDet),
    pxPerUprightY: Math.hypot(uyDx * invDet, uxDx * invDet),
  };
}

function segmentGridBounds(affine, ax, ay, bx, by, radius) {
  const {gw, gh, ux0, uy0, invA, invB, invC, invD, pxPerUprightX, pxPerUprightY} = affine;
  const d0x = ax - ux0;
  const d0y = ay - uy0;
  const i0 = invA * d0x + invB * d0y;
  const j0 = invC * d0x + invD * d0y;
  const d1x = bx - ux0;
  const d1y = by - uy0;
  const i1 = invA * d1x + invB * d1y;
  const j1 = invC * d1x + invD * d1y;
  const padX = radius * pxPerUprightX + 1.5;
  const padY = radius * pxPerUprightY + 1.5;
  const x0 = Math.max(0, Math.floor(Math.min(i0, i1) - padX));
  const x1 = Math.min(gw - 1, Math.ceil(Math.max(i0, i1) + padX));
  const y0 = Math.max(0, Math.floor(Math.min(j0, j1) - padY));
  const y1 = Math.min(gh - 1, Math.ceil(Math.max(j0, j1) + padY));
  if (x0 > x1 || y0 > y1) return null;
  return {x0, y0, x1, y1};
}

// Rasterises one segment (or dab when p0 === p1) into `strokeBuf` using max coverage.
// p0, p1 are normalized upright [u, v]. Returns the touched grid bbox or null.
export function rasterizeStrokeSegment(strokeBuf, affine, p0, p1, radius, feather, W, H) {
  const ax = p0[0] * W;
  const ay = p0[1] * H;
  const bx = p1[0] * W;
  const by = p1[1] * H;
  const box = segmentGridBounds(affine, ax, ay, bx, by, radius);
  if (!box) return null;
  const {gw, ux0, uy0, uxDx, uyDx, uxDy, uyDy} = affine;
  const r2 = radius * radius;
  const abx = bx - ax;
  const aby = by - ay;
  const lenSq = abx * abx + aby * aby;
  const isDab = lenSq <= 1e-12;
  const invLenSq = isDab ? 0 : 1 / lenSq;
  const invR = radius > 0 ? 1 / radius : 0;
  const inner = 1 - feather;
  const invFeather = feather > 0 ? 1 / feather : 0;
  const hard = feather <= 0;

  for (let j = box.y0; j <= box.y1; j++) {
    let ux = ux0 + box.x0 * uxDx + j * uxDy;
    let uy = uy0 + box.x0 * uyDx + j * uyDy;
    let idx = j * gw + box.x0;
    for (let i = box.x0; i <= box.x1; i++, idx++) {
      let d2;
      if (isDab) {
        const dx = ux - ax;
        const dy = uy - ay;
        d2 = dx * dx + dy * dy;
      } else {
        const apx = ux - ax;
        const apy = uy - ay;
        let t = (apx * abx + apy * aby) * invLenSq;
        if (t < 0) t = 0;
        else if (t > 1) t = 1;
        const dx = apx - t * abx;
        const dy = apy - t * aby;
        d2 = dx * dx + dy * dy;
      }
      if (d2 < r2) {
        let a;
        if (hard) {
          a = 1;
        } else {
          const r = Math.sqrt(d2) * invR;
          if (r <= inner) a = 1;
          else {
            const t = (r - inner) * invFeather;
            a = t >= 1 ? 0 : 1 - t * t * (3 - 2 * t);
          }
        }
        if (a > strokeBuf[idx]) strokeBuf[idx] = a;
      }
      ux += uxDx;
      uy += uyDx;
    }
  }
  return box;
}

// Rasterises an array of strokes sequentially into a Float32Array(gw * gh) of coverage in [0, 1].
export function rasterizeStrokes(strokes, affine, W, H, {outBuf = null, scratchBuf = null} = {}) {
  const n = affine.gw * affine.gh;
  const mask = outBuf && outBuf.length === n ? outBuf : new Float32Array(n);
  if (outBuf) mask.fill(0);
  if (!Array.isArray(strokes) || !strokes.length) return mask;
  const strokeBuf = scratchBuf && scratchBuf.length === n ? scratchBuf : new Float32Array(n);
  const minSide = Math.min(W, H);
  const {gw} = affine;

  for (const st of strokes) {
    const pts = st?.points;
    if (!Array.isArray(pts) || !pts.length) continue;
    const radius = (st.size * minSide) / 2;
    let bx0 = affine.gw;
    let by0 = affine.gh;
    let bx1 = -1;
    let by1 = -1;
    const mergeBox = (b) => {
      if (!b) return;
      if (b.x0 < bx0) bx0 = b.x0;
      if (b.y0 < by0) by0 = b.y0;
      if (b.x1 > bx1) bx1 = b.x1;
      if (b.y1 > by1) by1 = b.y1;
    };
    if (pts.length === 1) {
      mergeBox(rasterizeStrokeSegment(strokeBuf, affine, pts[0], pts[0], radius, st.feather, W, H));
    } else {
      for (let i = 0; i < pts.length - 1; i++) {
        mergeBox(rasterizeStrokeSegment(strokeBuf, affine, pts[i], pts[i + 1], radius, st.feather, W, H));
      }
    }
    if (bx1 < bx0 || by1 < by0) continue;
    const erase = !!st.erase;
    for (let j = by0; j <= by1; j++) {
      let idx = j * gw + bx0;
      for (let i = bx0; i <= bx1; i++, idx++) {
        const a = strokeBuf[idx];
        if (a > 0) {
          mask[idx] = erase ? mask[idx] * (1 - a) : (a > mask[idx] ? a : mask[idx]);
          strokeBuf[idx] = 0;
        }
      }
    }
  }
  return mask;
}
