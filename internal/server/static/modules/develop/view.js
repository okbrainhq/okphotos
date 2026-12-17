// modules/develop/view.js - the Develop canvas: shows rendered frames, zoom (fit, fill, 1:1, the
// wheel around the cursor), pan by drag, click to toggle fit ↔ 1:1 at the point, the clipping
// overlay (J) and the white-balance picker cursor. It knows nothing about params or the API: the
// module asks it for the view rectangle to request (`request(quality)`) and hands it decoded
// frames (`present(frame)`). Frame math lives in geometry.js.
//
// Paths that run per input event (pan, wheel) never read layout: the canvas size comes from a
// ResizeObserver and the stage's page position is read once per gesture.
import {el} from "../../lib/dom.js";
import * as G from "./geometry.js";

export function createView({onViewChange, onPick = null}) {
  const canvas = el("canvas.dev-canvas", {"aria-label": "Photo", role: "img"});
  const stage = el("div.dev-stage", {tabindex: "-1"}, canvas);
  const g = canvas.getContext("2d", {alpha: false, desynchronized: false});

  let dpr = globalThis.devicePixelRatio || 1;
  let C = {w: 0, h: 0};
  let D = {w: 1, h: 1};
  let geomKey = "";
  let view = {s: 1, cx: 0.5, cy: 0.5, mode: "fit"};
  let frame = null;          // {bitmap, rect, w, h, seq, geomKey, pixels, clip, dest}
  let clipping = false;
  let tool = null;           // null | "wb" | "crop"
  let raf = 0;
  let bg = "#191919";
  let wheelTimer = 0;
  let listeners = new Set(); // repaint listeners (the crop overlay)

  function measure() {
    const r = stage.getBoundingClientRect();
    if (!(r.width > 0 && r.height > 0)) return false;
    dpr = globalThis.devicePixelRatio || 1;
    const w = Math.max(1, Math.round(r.width * dpr));
    const h = Math.max(1, Math.round(r.height * dpr));
    if (w === C.w && h === C.h) return true;
    C = {w, h};
    canvas.width = w;
    canvas.height = h;
    bg = getComputedStyle(stage).backgroundColor || bg;
    applyMode();
    paintNow();
    return true;
  }

  const ro = new ResizeObserver((entries) => {
    const r = entries[0].contentRect;
    dpr = globalThis.devicePixelRatio || 1;
    const w = Math.max(1, Math.round(r.width * dpr));
    const h = Math.max(1, Math.round(r.height * dpr));
    if (w === C.w && h === C.h) return;
    C = {w, h};
    canvas.width = w;
    canvas.height = h;
    bg = getComputedStyle(stage).backgroundColor || bg;
    applyMode();
    paintNow();
    onViewChange?.({interactive: false, reason: "resize"});
  });
  ro.observe(stage);

  let inset = 0;             // CSS px kept free around a fitted image (the crop tool's handles)
  function applyMode() {
    if (!C.w) return;
    const p = inset * dpr;
    const Cf = view.mode === "fit" && p ? {w: Math.max(1, C.w - 2 * p), h: Math.max(1, C.h - 2 * p)} : C;
    if (view.mode) view = {...view, s: G.scaleFor(view.mode, Cf, D, view.s)};
    if (view.mode === "fit") view = {...view, cx: 0.5, cy: 0.5};
    view = G.clampView(view, C, D);
  }

  function paintNow() {
    raf = 0;
    if (!C.w) return;
    g.fillStyle = bg;
    g.fillRect(0, 0, C.w, C.h);
    if (frame) {
      // A frame of another geometry (the crop changed since it was asked for) is drawn where it
      // belongs in its own geometry, instead of being stretched into the new layout, until the
      // frame of the current geometry arrives.
      const r = frame.geomKey === geomKey ? G.destRect(frame.rect, view, C, D) : frame.place ? G.destRect(frame.rect, frame.place.view, C, frame.place.D) : frame.dest;
      if (r) {
        g.imageSmoothingEnabled = true;
        g.imageSmoothingQuality = r.w > frame.w * 1.5 ? "low" : "high";
        g.drawImage(frame.bitmap, r.x, r.y, r.w, r.h);
        if (frame.geomKey === geomKey) frame.dest = r;
        if (clipping && frame.clip) {
          g.imageSmoothingEnabled = false;
          g.drawImage(frame.clip, r.x, r.y, r.w, r.h);
        }
      }
    }
    for (const fn of listeners) fn();
  }
  const paint = () => { if (!raf) raf = requestAnimationFrame(paintNow); };

  // ---- pointer: pan, click-zoom, picker ---------------------------------------------------------
  let gesture = null;
  const point = (e, rect) => ({x: (e.clientX - rect.left) * dpr, y: (e.clientY - rect.top) * dpr});

  canvas.addEventListener("pointerdown", (e) => {
    if (e.button !== 0 || tool === "crop" || tool === "brush") return;
    const rect = stage.getBoundingClientRect();
    const p = point(e, rect);
    if (tool === "wb") {
      const d = G.canvasToDeveloped(p.x, p.y, view, C, D);
      if (d.x >= 0 && d.x <= 1 && d.y >= 0 && d.y <= 1) onPick?.(d.x, d.y);
      return;
    }
    canvas.setPointerCapture(e.pointerId);
    gesture = {rect, start: p, last: p, moved: false};
  });
  canvas.addEventListener("pointermove", (e) => {
    if (!gesture) return;
    const p = point(e, gesture.rect);
    if (!gesture.moved && Math.hypot(p.x - gesture.start.x, p.y - gesture.start.y) < 4 * dpr) return;
    gesture.moved = true;
    stage.classList.add("panning");
    view = {...G.panBy(view, p.x - gesture.last.x, p.y - gesture.last.y, C, D), mode: view.mode === "fit" ? "fit" : null};
    gesture.last = p;
    paint();
    onViewChange?.({interactive: true, reason: "pan", t0: e.timeStamp});
  });
  const endGesture = (e) => {
    if (!gesture) return;
    const gst = gesture;
    gesture = null;
    stage.classList.remove("panning");
    if (gst.moved) { onViewChange?.({interactive: false, reason: "pan"}); return; }
    if (e.type !== "pointerup") return;
    toggleZoom(gst.start.x, gst.start.y);
  };
  canvas.addEventListener("pointerup", endGesture);
  canvas.addEventListener("pointercancel", endGesture);

  stage.addEventListener("wheel", (e) => {
    if (tool === "crop" || !C.w) return;
    e.preventDefault();
    const unit = e.deltaMode === 1 ? 16 : e.deltaMode === 2 ? 400 : 1;
    const factor = Math.exp(-e.deltaY * unit * 0.0015);
    const rect = stage.getBoundingClientRect();
    const p = point(e, rect);
    view = G.zoomAt(view, view.s * factor, p.x, p.y, C, D);
    paint();
    onViewChange?.({interactive: true, reason: "zoom", t0: e.timeStamp});
    clearTimeout(wheelTimer);
    wheelTimer = setTimeout(() => onViewChange?.({interactive: false, reason: "zoom"}), 160);
  }, {passive: false});

  function toggleZoom(px = C.w / 2, py = C.h / 2) {
    if (view.mode === "fit" || view.s <= G.fitScale(C, D) * 1.001) {
      view = G.zoomAt({...view}, 1, px, py, C, D);
      view.mode = "1:1";
    } else {
      view = {...view, mode: "fit"};
      applyMode();
    }
    paint();
    onViewChange?.({interactive: false, reason: "zoom"});
  }

  // ---- clipping overlay ----------------------------------------------------------------------------
  // Highlights clipped in any channel show red, shadows crushed in all channels blue (Lightroom).
  function clipOverlay(f) {
    const src = f.pixels;
    const out = new Uint8ClampedArray(src.length);
    for (let i = 0; i < src.length; i += 4) {
      const r = src[i];
      const gg = src[i + 1];
      const b = src[i + 2];
      if (r >= 255 || gg >= 255 || b >= 255) { out[i] = 255; out[i + 1] = 40; out[i + 2] = 40; out[i + 3] = 230; }
      else if (r === 0 && gg === 0 && b === 0) { out[i] = 40; out[i + 1] = 110; out[i + 2] = 255; out[i + 3] = 230; }
    }
    return new ImageData(out, f.w, f.h);
  }
  async function ensureClip(f) {
    if (!clipping || !f || f.clip || f.clipPending || !f.pixels) return;
    f.clipPending = true;
    const bmp = await createImageBitmap(clipOverlay(f));
    f.clipPending = false;
    if (frame === f) { f.clip = bmp; paint(); } else bmp.close?.();
  }

  return {
    node: stage,
    canvas,
    get view() { return view; },
    get C() { return C; },
    get D() { return D; },
    get dpr() { return dpr; },
    get frame() { return frame; },
    get geomKey() { return geomKey; },
    get ready() { return C.w > 0; },
    measure,
    // The developed size and a key naming the geometry (crop, rotate, flip, no_crop). `reset`
    // puts the view back to fit (a new photo, the crop tool).
    setGeometry(size, key, {reset = false} = {}) {
      const changed = size.w !== D.w || size.h !== D.h;
      D = {w: size.w, h: size.h};
      geomKey = key;
      if (reset) view = {s: 1, cx: 0.5, cy: 0.5, mode: "fit"};
      if (reset || changed) applyMode();
      paint();
    },
    setMode(mode) {
      view = {...view, mode};
      applyMode();
      paint();
      onViewChange?.({interactive: false, reason: "zoom"});
    },
    panBy(dx, dy, {interactive = true, t0 = null} = {}) {
      if (!C.w) return;
      stage.classList.add("panning");
      view = {...G.panBy(view, dx, dy, C, D), mode: view.mode === "fit" ? "fit" : null};
      paint();
      onViewChange?.({interactive, reason: "pan", t0});
    },
    finishPan() {
      stage.classList.remove("panning");
      onViewChange?.({interactive: false, reason: "pan"});
    },
    toggleZoom,
    request: (quality = 1) => G.visibleRect(view, C, D, quality),
    present(f) {
      const old = frame;
      frame = f;
      if (old && old !== f) { old.bitmap?.close?.(); old.clip?.close?.(); }
      paintNow();
      ensureClip(f);
    },
    paint,
    paintNow,
    clear() { if (frame) { frame.bitmap?.close?.(); frame.clip?.close?.(); } frame = null; paint(); },
    setClipping(on) { clipping = !!on; stage.classList.toggle("clipping", clipping); if (clipping) ensureClip(frame); paint(); },
    setTool(t) { tool = t; stage.dataset.tool = t || ""; },
    // Keep `px` CSS pixels around the fitted image (applies at the next setGeometry/setMode).
    setInset(px) { inset = px; },
    onPaint(fn) { listeners.add(fn); return () => listeners.delete(fn); },
    toCanvas: (x, y) => G.developedToCanvas(x, y, view, C, D),
    toDeveloped: (px, py) => G.canvasToDeveloped(px, py, view, C, D),
    eventPoint: (e, rect) => point(e, rect),
    zoomPercent: () => Math.round(view.s * 100), // 100 % = 1:1, one developed pixel per device pixel
    destroy() { ro.disconnect(); cancelAnimationFrame(raf); clearTimeout(wheelTimer); if (frame) { frame.bitmap?.close?.(); frame.clip?.close?.(); } },
  };
}
