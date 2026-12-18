// modules/develop/histogram.js - the RGB histogram at the top of the right panel, fed by
// POST /api/develop/histogram (API.md 6.4), with Lightroom's two clipping indicators: shadows
// (bin 0) on the left, highlights (bin 255) on the right. Clicking either toggles the clipping
// overlay on the canvas (also J).
import {el, setText} from "../../lib/dom.js";
import {setTip} from "../../lib/components.js";

// A channel counts as clipped when more than this share of the pixels sits in its end bin.
export const CLIP_SHARE = 0.0005;

export function clipState(h) {
  if (!h) return {shadows: [], highlights: []};
  const lim = Math.max(1, h.pixels * CLIP_SHARE);
  const pick = (bin) => ["r", "g", "b"].filter((c) => (h[c]?.[bin] ?? 0) > lim);
  return {shadows: pick(0), highlights: pick(h.bins - 1)};
}

const TONE = {r: "#e0605a", g: "#5fbf6c", b: "#4f8fd9"};
const tone = (chs) => (chs.length === 3 || chs.length === 0 ? null : chs.length === 1 ? TONE[chs[0]] : null);

export function histogramView({onToggleClipping}) {
  const canvas = el("canvas.histogram-canvas", {"aria-label": "Histogram"});
  const shadowBtn = el("button.clip-indicator.shadows", {type: "button", "aria-pressed": "false"});
  const highBtn = el("button.clip-indicator.highlights", {type: "button", "aria-pressed": "false"});
  setTip(shadowBtn, "Shadow clipping: show on the photo", "J");
  setTip(highBtn, "Highlight clipping: show on the photo", "J");
  shadowBtn.addEventListener("click", () => onToggleClipping());
  highBtn.addEventListener("click", () => onToggleClipping());
  const info = el("div.histogram-info.muted");
  const node = el("div.histogram", {dataset: {state: "empty"}}, el("div.histogram-plot", canvas, shadowBtn, highBtn), info);

  let data = null;
  let width = 0;
  const dpr = () => globalThis.devicePixelRatio || 1;
  const ro = new ResizeObserver((entries) => {
    const w = Math.round(entries[0].contentRect.width);
    if (w > 0 && w !== width) { width = w; canvas.width = Math.round(w * dpr()); canvas.height = Math.round(96 * dpr()); draw(); }
  });
  ro.observe(canvas);

  function draw() {
    const g = canvas.getContext("2d");
    const W = canvas.width;
    const H = canvas.height;
    if (!W) return;
    g.clearRect(0, 0, W, H);
    if (!data) return;
    const bins = data.bins || 256;
    // Scale to the tallest inner bin (the end bins are the clipping counts and would flatten
    // everything else), with a square-root response so midtones stay visible.
    let max = 1;
    for (const c of ["r", "g", "b"]) for (let i = 1; i < bins - 1; i++) if (data[c][i] > max) max = data[c][i];
    g.globalCompositeOperation = "lighter";
    for (const c of ["r", "g", "b"]) {
      g.fillStyle = TONE[c];
      g.globalAlpha = 0.75;
      g.beginPath();
      g.moveTo(0, H);
      for (let i = 0; i < bins; i++) {
        const v = Math.min(1, Math.sqrt(data[c][i] / max));
        g.lineTo((i / (bins - 1)) * W, H - v * (H - 2));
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
    set(h) {
      data = h;
      node.dataset.state = h ? "ready" : "empty";
      const clip = clipState(h);
      for (const [btn, chs] of [[shadowBtn, clip.shadows], [highBtn, clip.highlights]]) {
        btn.classList.toggle("lit", chs.length > 0);
        btn.dataset.channels = chs.join("");
        const t = tone(chs);
        if (t) btn.style.setProperty("--clip", t); else btn.style.removeProperty("--clip");
      }
      draw();
    },
    setClipping(on) {
      shadowBtn.setAttribute("aria-pressed", String(!!on));
      highBtn.setAttribute("aria-pressed", String(!!on));
    },
    setDisabled(on) {
      const off = !!on;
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
    destroy() { ro.disconnect(); },
  };
}
