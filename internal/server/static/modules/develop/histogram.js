// modules/develop/histogram.js - the RGB histogram at the top of the right panel, fed by
// POST /api/develop/histogram (API.md 6.4), with Lightroom's two clipping indicators: shadows
// (bin 0) on the left, highlights (bin 255) on the right. Clicking either toggles the clipping
// overlay on the canvas (also J).
import {el, setText} from "../../lib/dom.js";
import {setTip} from "../../lib/components.js";

// A channel counts as clipped when more than this share of the pixels sits in its end bin.
export const CLIP_SHARE = 0.0005;
export const HIST_TRANSITION_MS = 180;

export function clipState(h) {
  if (!h) return {shadows: [], highlights: []};
  const lim = Math.max(1, h.pixels * CLIP_SHARE);
  const pick = (bin) => ["r", "g", "b"].filter((c) => (h[c]?.[bin] ?? 0) > lim);
  return {shadows: pick(0), highlights: pick(h.bins - 1)};
}

// Normalise raw bin counts into [0, 1] display heights (scaled to tallest inner bin, sqrt curve).
export function normalizeHistogram(h) {
  if (!h) return null;
  const bins = h.bins || 256;
  let max = 1;
  for (const c of ["r", "g", "b"]) {
    const arr = h[c];
    if (!arr) continue;
    for (let i = 1; i < bins - 1; i++) if (arr[i] > max) max = arr[i];
  }
  const out = {bins, r: new Float32Array(bins), g: new Float32Array(bins), b: new Float32Array(bins)};
  for (const c of ["r", "g", "b"]) {
    const arr = h[c];
    if (!arr) continue;
    const dst = out[c];
    for (let i = 0; i < bins; i++) dst[i] = Math.min(1, Math.sqrt((arr[i] ?? 0) / max));
  }
  return out;
}

export function easeOutCubic(t) {
  const u = Math.max(0, Math.min(1, t));
  return 1 - (1 - u) * (1 - u) * (1 - u);
}

export function sameNormalized(a, b, eps = 1e-4) {
  if (!a || !b || a.bins !== b.bins) return false;
  for (const c of ["r", "g", "b"]) {
    const ac = a[c];
    const bc = b[c];
    for (let i = 0; i < a.bins; i++) if (Math.abs(ac[i] - bc[i]) > eps) return false;
  }
  return true;
}

export function interpolateHistogram(from, to, t, out = null) {
  if (!to) return null;
  if (!from) return to;
  const k = Math.max(0, Math.min(1, t));
  const bins = to.bins;
  const res = out && out.bins === bins
    ? out
    : {bins, r: new Float32Array(bins), g: new Float32Array(bins), b: new Float32Array(bins)};
  const sameBins = from.bins === bins;
  const fLast = Math.max(1, from.bins - 1);
  const tLast = Math.max(1, bins - 1);
  for (const c of ["r", "g", "b"]) {
    const a = from[c];
    const b = to[c];
    const d = res[c];
    if (sameBins) {
      for (let i = 0; i < bins; i++) d[i] = a[i] + (b[i] - a[i]) * k;
    } else {
      for (let i = 0; i < bins; i++) {
        const srcPos = (i / tLast) * fLast;
        const lo = Math.floor(srcPos);
        const hi = Math.min(from.bins - 1, lo + 1);
        const frac = srcPos - lo;
        const av = a[lo] + (a[hi] - a[lo]) * frac;
        d[i] = av + (b[i] - av) * k;
      }
    }
  }
  return res;
}

function cloneNormalized(n) {
  if (!n) return null;
  return {bins: n.bins, r: new Float32Array(n.r), g: new Float32Array(n.g), b: new Float32Array(n.b)};
}

const TONE = {r: "#e0605a", g: "#5fbf6c", b: "#4f8fd9"};
const tone = (chs) => (chs.length === 3 || chs.length === 0 ? null : chs.length === 1 ? TONE[chs[0]] : null);

export function histogramView({
  onToggleClipping,
  durationMs = HIST_TRANSITION_MS,
  prefersReducedMotion = () => globalThis.matchMedia?.("(prefers-reduced-motion: reduce)")?.matches === true,
  raf = (fn) => globalThis.requestAnimationFrame(fn),
  cancelRaf = (id) => globalThis.cancelAnimationFrame(id),
  now = () => performance.now(),
}) {
  const canvas = el("canvas.histogram-canvas", {"aria-label": "Histogram"});
  const shadowBtn = el("button.clip-indicator.shadows", {type: "button", "aria-pressed": "false"});
  const highBtn = el("button.clip-indicator.highlights", {type: "button", "aria-pressed": "false"});
  setTip(shadowBtn, "Shadow clipping: show on the photo", "J");
  setTip(highBtn, "Highlight clipping: show on the photo", "J");
  shadowBtn.addEventListener("click", () => onToggleClipping());
  highBtn.addEventListener("click", () => onToggleClipping());
  const info = el("div.histogram-info.muted");
  const node = el("div.histogram", {dataset: {state: "empty"}}, el("div.histogram-plot", canvas, shadowBtn, highBtn), info);

  let data = null;        // logical histogram of the active photo
  let display = null;     // currently drawn normalised heights (held across switch / morphed)
  let pendingSwitch = false;
  let disabled = false;
  let rafId = null;
  let animGen = 0;
  let scratch = null;
  let width = 0;
  const dpr = () => globalThis.devicePixelRatio || 1;
  const ro = new ResizeObserver((entries) => {
    const w = Math.round(entries[0].contentRect.width);
    if (w > 0 && w !== width) { width = w; canvas.width = Math.round(w * dpr()); canvas.height = Math.round(96 * dpr()); draw(); }
  });
  ro.observe(canvas);

  function cancelAnim() {
    animGen++;
    if (rafId != null) cancelRaf(rafId);
    rafId = null;
    delete node.dataset.animating;
  }

  function paintClip(h) {
    const clip = clipState(h);
    for (const [btn, chs] of [[shadowBtn, clip.shadows], [highBtn, clip.highlights]]) {
      btn.classList.toggle("lit", chs.length > 0);
      btn.dataset.channels = chs.join("");
      const t = tone(chs);
      if (t) btn.style.setProperty("--clip", t); else btn.style.removeProperty("--clip");
    }
  }

  function draw() {
    const g = canvas.getContext("2d");
    const W = canvas.width;
    const H = canvas.height;
    if (!W) return;
    g.clearRect(0, 0, W, H);
    if (!display) return;
    const bins = display.bins;
    g.globalCompositeOperation = "lighter";
    for (const c of ["r", "g", "b"]) {
      const arr = display[c];
      g.fillStyle = TONE[c];
      g.globalAlpha = 0.75;
      g.beginPath();
      g.moveTo(0, H);
      for (let i = 0; i < bins; i++) {
        g.lineTo((i / (bins - 1)) * W, H - arr[i] * (H - 2));
      }
      g.lineTo(W, H);
      g.closePath();
      g.fill();
    }
    g.globalCompositeOperation = "source-over";
    g.globalAlpha = 1;
  }

  return {
    node,
    // Invalidate logical data for the outgoing photo while holding its visual shape on screen
    // so the next accepted histogram can morph smoothly instead of flashing empty.
    beginSwitch() {
      if (rafId != null) {
        display = cloneNormalized(display);
        cancelAnim();
      }
      data = null;
      pendingSwitch = true;
      node.dataset.state = display ? "switching" : "empty";
    },
    set(h, {animate = null} = {}) {
      if (!h) {
        cancelAnim();
        data = null;
        display = null;
        pendingSwitch = false;
        node.dataset.state = "empty";
        paintClip(null);
        draw();
        return;
      }
      data = h;
      node.dataset.state = "ready";
      paintClip(h);
      const target = normalizeHistogram(h);
      const wantAnimate = animate !== null ? Boolean(animate) : pendingSwitch;
      pendingSwitch = false;
      if (wantAnimate && display && !prefersReducedMotion() && durationMs > 0 && !sameNormalized(display, target)) {
        const from = cloneNormalized(display);
        cancelAnim();
        const gen = ++animGen;
        const start = now();
        node.dataset.animating = "true";
        const step = (ts) => {
          if (gen !== animGen) return;
          const elapsed = Math.max(0, (typeof ts === "number" ? ts : now()) - start);
          const rawT = Math.min(1, elapsed / durationMs);
          if (rawT >= 1 || prefersReducedMotion()) {
            rafId = null;
            delete node.dataset.animating;
            display = target;
            draw();
            return;
          }
          scratch = interpolateHistogram(from, target, easeOutCubic(rawT), scratch);
          display = scratch;
          draw();
          rafId = raf(step);
        };
        rafId = raf(step);
        return;
      }
      cancelAnim();
      display = target;
      draw();
    },
    setClipping(on) {
      shadowBtn.setAttribute("aria-pressed", String(!!on));
      highBtn.setAttribute("aria-pressed", String(!!on));
    },
    setDisabled(on) {
      const off = !!on;
      if (off === disabled) return;
      disabled = off;
      node.classList.toggle("disabled", off);
      shadowBtn.disabled = off;
      highBtn.disabled = off;
    },
    setInfo(text) {
      setText(info, text || "");
      if (text) setTip(info, text);
      else delete info.dataset.tip;
    },
    get data() { return data; },
    destroy() { cancelAnim(); ro.disconnect(); },
  };
}
