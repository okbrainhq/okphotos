// modules/develop/curve.js - tone-curve maths (PARAMS.md 2, "Curves"): monotone interpolation of
// 2 to 16 control points with strictly increasing x, flat outside the first and last point, and
// the edits the curve editor makes (add, move, remove) under those rules. Pure; unit-tested.
//
// The interpolation is the monotone cubic Hermite spline of Fritsch and Carlson: it never
// overshoots between points and preserves monotonicity where the points are monotone, which is
// what "monotone interpolation of the points" asks for. The core's curve is authoritative; this
// one draws the editor and never travels to the server.

export const MIN_GAP = 0.01;   // closest two points may come in x
export const MAX_POINTS = 16;
export const IDENTITY = Object.freeze([Object.freeze([0, 0]), Object.freeze([1, 1])]);

const clamp01 = (v) => Math.min(1, Math.max(0, v));

// Tangents of the Fritsch-Carlson spline.
function tangents(pts) {
  const n = pts.length;
  const d = new Array(n - 1);
  for (let i = 0; i < n - 1; i++) d[i] = (pts[i + 1][1] - pts[i][1]) / (pts[i + 1][0] - pts[i][0]);
  const m = new Array(n);
  m[0] = d[0];
  m[n - 1] = d[n - 2];
  for (let i = 1; i < n - 1; i++) m[i] = d[i - 1] * d[i] <= 0 ? 0 : (d[i - 1] + d[i]) / 2;
  for (let i = 0; i < n - 1; i++) {
    if (d[i] === 0) { m[i] = 0; m[i + 1] = 0; continue; }
    const a = m[i] / d[i];
    const b = m[i + 1] / d[i];
    const s = a * a + b * b;
    if (s > 9) {
      const t = 3 / Math.sqrt(s);
      m[i] = t * a * d[i];
      m[i + 1] = t * b * d[i];
    }
  }
  return m;
}

// A function x → y for the curve (null or identity → identity).
export function interpolator(points) {
  if (!points || points.length < 2) return (x) => clamp01(x);
  const pts = points;
  const m = tangents(pts);
  const n = pts.length;
  return (x) => {
    if (x <= pts[0][0]) return pts[0][1];
    if (x >= pts[n - 1][0]) return pts[n - 1][1];
    let k = 0;
    while (k < n - 2 && pts[k + 1][0] < x) k++;
    const [x0, y0] = pts[k];
    const [x1, y1] = pts[k + 1];
    const h = x1 - x0;
    const t = (x - x0) / h;
    const t2 = t * t;
    const t3 = t2 * t;
    const y = (2 * t3 - 3 * t2 + 1) * y0 + (t3 - 2 * t2 + t) * h * m[k] + (-2 * t3 + 3 * t2) * y1 + (t3 - t2) * h * m[k + 1];
    return clamp01(y);
  };
}

// n samples of the curve over [0, 1].
export function sample(points, n = 256) {
  const f = interpolator(points);
  const out = new Float32Array(n);
  for (let i = 0; i < n; i++) out[i] = f(i / (n - 1));
  return out;
}

export const isIdentity = (pts) => !pts || (pts.length === 2 && pts[0][0] === 0 && pts[0][1] === 0 && pts[1][0] === 1 && pts[1][1] === 1);

const round = (v) => Math.round(v * 10000) / 10000;

// Insert a point at (x, y). Returns {points, index} or null when the curve is full or the point
// is closer than MIN_GAP to an existing one in x.
export function insertPoint(points, x, y) {
  const pts = (points || IDENTITY).map((p) => [p[0], p[1]]);
  if (pts.length >= MAX_POINTS) return null;
  x = round(clamp01(x));
  y = round(clamp01(y));
  let i = 0;
  while (i < pts.length && pts[i][0] < x) i++;
  if ((i > 0 && x - pts[i - 1][0] < MIN_GAP) || (i < pts.length && pts[i][0] - x < MIN_GAP)) return null;
  pts.splice(i, 0, [x, y]);
  return {points: pts, index: i};
}

// Move point i to (x, y), keeping x strictly between its neighbours (MIN_GAP apart) and both
// coordinates in 0..1.
export function movePoint(points, i, x, y) {
  const pts = points.map((p) => [p[0], p[1]]);
  const lo = i > 0 ? pts[i - 1][0] + MIN_GAP : 0;
  const hi = i < pts.length - 1 ? pts[i + 1][0] - MIN_GAP : 1;
  // Neighbours closer than 2 × MIN_GAP (a curve stored by someone else): x stays where it is.
  const nx = lo <= hi ? round(Math.min(hi, Math.max(lo, x))) : pts[i][0];
  pts[i] = [nx, round(clamp01(y))];
  return pts;
}

// Remove point i; a curve keeps at least two points.
export function removePoint(points, i) {
  if (!points || points.length <= 2 || i < 0 || i >= points.length) return points;
  return points.filter((_, k) => k !== i);
}

// Index of the point nearest (x, y) within `radius` (curve units), or -1.
export function hitPoint(points, x, y, radius) {
  let best = -1;
  let bestD = radius * radius;
  (points || IDENTITY).forEach((p, i) => {
    const d = (p[0] - x) ** 2 + (p[1] - y) ** 2;
    if (d <= bestD) { bestD = d; best = i; }
  });
  return best;
}
