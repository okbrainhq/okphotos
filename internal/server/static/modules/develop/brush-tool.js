// modules/develop/brush-tool.js - the selective brush stage overlay: live feathered mask preview
// (exact smoothstep + max paint / (1 - alpha) erase), live circular cursor showing both Size and
// Feather, incremental stroke painting/erasing, Space+drag / middle-button pan preservation, and
// exact geometry alignment across zoom, pan, crop, straighten, rotate and flip.
import {el} from "../../lib/dom.js";
import {isTyping} from "../../lib/keys.js";
import {f32} from "./schema.js";
import * as G from "./geometry.js";
import {computeAffineGrid, rasterizeStrokes, rasterizeStrokeSegment, simplifyStrokePoints} from "./mask.js";

const clamp01 = (v) => (v <= 0 ? 0 : v >= 1 ? 1 : v);
const MAX_MASK_EDGE = 512;
// Rubylith-inspired translucent warm rose mask overlay (keeps photo detail legible underneath).
const OVERLAY_R = 228;
const OVERLAY_G = 78;
const OVERLAY_B = 68;
const OVERLAY_A = 148;

// view: createView() instance.
// opts: getParams(), getSize() → {W, H}, getLayer(), getBrush() → {erase, size, feather, overlay},
// getBudget() → {remainingStrokes, remainingPoints}, onStroke(stroke), onLimit(reason).
export function createBrushTool(view, {
  getParams, getSize, getLayer, getBrush, getBudget, onStrokeStart = null, onStroke, onLimit,
}) {
  const canvas = el("canvas.brush-overlay", {"aria-hidden": "true", hidden: true});
  const ctx = canvas.getContext("2d");
  view.node.append(canvas);

  // Offscreen mask buffer (sized to the visible portion of the developed photo, capped at MAX_MASK_EDGE).
  const maskCanvas = document.createElement("canvas");
  const maskCtx = maskCanvas.getContext("2d");
  let maskW = 0;
  let maskH = 0;
  let baseMask = null;
  let strokeBuf = null;
  let maskImg = null;
  let maskAffine = null;
  let maskVis = null;
  let maskCacheKey = "";
  let strokesEpoch = 0;

  let painting = false;
  let showOverlay = false;
  let altHeld = false;
  let spaceHeld = false;
  let stageRect = null;
  let cursor = {visible: false, x: 0, y: 0, previewUntil: 0};
  let previewTimer = 0;
  let gesture = null; // {kind: "paint"|"pan", rect, ...}
  let raf = 0;

  const isEraseActive = () => {
    const b = getBrush();
    return altHeld ? !b.erase : !!b.erase;
  };

  function ensureSize() {
    const {C} = view;
    if (C.w > 0 && C.h > 0 && (canvas.width !== C.w || canvas.height !== C.h)) {
      canvas.width = C.w;
      canvas.height = C.h;
    }
  }

  function ensureMaskBuffers(gw, gh) {
    if (gw === maskW && gh === maskH && baseMask && strokeBuf && maskImg) return;
    maskW = gw;
    maskH = gh;
    maskCanvas.width = gw;
    maskCanvas.height = gh;
    baseMask = new Float32Array(gw * gh);
    strokeBuf = new Float32Array(gw * gh);
    maskImg = maskCtx.createImageData(gw, gh);
  }

  function paintMaskRGBA(buf, x0, y0, x1, y1, activeBuf = null, erase = false) {
    const data = maskImg.data;
    for (let j = y0; j <= y1; j++) {
      let idx = j * maskW + x0;
      let o = idx * 4;
      for (let i = x0; i <= x1; i++, idx++, o += 4) {
        let m = buf[idx];
        if (activeBuf) {
          const a = activeBuf[idx];
          if (a > 0) m = erase ? m * (1 - a) : (a > m ? a : m);
        }
        if (m <= 0) {
          data[o + 3] = 0;
        } else {
          data[o] = OVERLAY_R;
          data[o + 1] = OVERLAY_G;
          data[o + 2] = OVERLAY_B;
          data[o + 3] = Math.round(m * OVERLAY_A);
        }
      }
    }
  }

  function syncMaskCache(force = false) {
    const p = getParams();
    const layer = getLayer();
    const {C, D} = view;
    if (!p || !layer || !C.w || !D.w) { maskVis = null; return false; }
    const vis = G.visibleRect(view.view, C, D, 1);
    const scale = Math.min(1, MAX_MASK_EDGE / Math.max(vis.out_w, vis.out_h, 1));
    const gw = Math.max(1, Math.round(vis.out_w * scale));
    const gh = Math.max(1, Math.round(vis.out_h * scale));
    const key = `${strokesEpoch}|${view.geomKey}|${vis.x.toFixed(6)}|${vis.y.toFixed(6)}|${vis.w.toFixed(6)}|${vis.h.toFixed(6)}|${gw}x${gh}`;
    if (!force && key === maskCacheKey && maskVis) return true;
    const {W, H} = getSize();
    ensureMaskBuffers(gw, gh);
    maskVis = vis;
    maskCacheKey = key;
    maskAffine = computeAffineGrid(gw, gh, (gx, gy) => {
      const u = G.developedToUpright(vis.x + (gx / gw) * vis.w, vis.y + (gy / gh) * vis.h, p, W, H);
      return [u.u * W, u.v * H];
    });
    strokeBuf.fill(0);
    rasterizeStrokes(layer.strokes, maskAffine, W, H, {outBuf: baseMask, scratchBuf: strokeBuf});
    paintMaskRGBA(baseMask, 0, 0, gw - 1, gh - 1);
    maskCtx.putImageData(maskImg, 0, 0);
    return true;
  }

  function cursorGeometry() {
    const {C} = view;
    const {W, H} = getSize();
    const b = getBrush();
    const erase = isEraseActive();
    const now = performance.now();
    const previewing = painting && !spaceHeld && cursor.previewUntil > now;
    const visible = painting && !spaceHeld && (cursor.visible || previewing) && C.w > 0;
    const x = cursor.visible ? cursor.x : C.w / 2;
    const y = cursor.visible ? cursor.y : C.h / 2;
    const radiusPx = Math.max(2 * view.dpr, G.brushRadiusCanvas(b.size, W, H, view.view));
    const innerRadiusPx = b.feather > 0 ? radiusPx * (1 - b.feather) : radiusPx;
    return {visible, x, y, radiusPx, innerRadiusPx, erase, panning: spaceHeld || gesture?.kind === "pan"};
  }

  function draw() {
    raf = 0;
    if (!painting && !showOverlay) return;
    ensureSize();
    const {C, D, dpr} = view;
    if (!C.w || !C.h) return;
    ctx.clearRect(0, 0, C.w, C.h);

    if (showOverlay && getLayer()) {
      if (!gesture || gesture.kind !== "paint") syncMaskCache();
      if (maskVis && maskW > 0 && maskH > 0) {
        const dest = G.destRect(maskVis, view.view, C, D);
        ctx.save();
        ctx.imageSmoothingEnabled = true;
        ctx.imageSmoothingQuality = "high";
        ctx.drawImage(maskCanvas, dest.x, dest.y, dest.w, dest.h);
        ctx.restore();
      }
    }

    const cg = cursorGeometry();
    canvas.dataset.cursorVisible = String(cg.visible);
    canvas.dataset.erase = String(cg.erase);
    if (cg.visible) {
      const {x, y, radiusPx: R, innerRadiusPx: innerR, erase} = cg;
      const strokeLight = erase ? "#e8c76c" : "#f2f2f2";
      ctx.save();
      // Outer circle: dark halo + bright crisp line for readability on any tone.
      ctx.beginPath();
      ctx.arc(x, y, R, 0, Math.PI * 2);
      ctx.strokeStyle = "rgba(0, 0, 0, 0.78)";
      ctx.lineWidth = 2.6 * dpr;
      ctx.setLineDash([]);
      ctx.stroke();
      ctx.strokeStyle = strokeLight;
      ctx.lineWidth = 1.25 * dpr;
      if (erase) ctx.setLineDash([5 * dpr, 3 * dpr]);
      ctx.stroke();

      // Inner feather circle showing where solid core transitions to soft falloff.
      const feather = getBrush().feather;
      if (feather > 0.01 && innerR >= 2 * dpr && R - innerR >= 1.5 * dpr) {
        ctx.beginPath();
        ctx.arc(x, y, innerR, 0, Math.PI * 2);
        ctx.strokeStyle = "rgba(0, 0, 0, 0.55)";
        ctx.lineWidth = 1.8 * dpr;
        ctx.setLineDash([3 * dpr, 3 * dpr]);
        ctx.stroke();
        ctx.strokeStyle = "rgba(242, 242, 242, 0.8)";
        ctx.lineWidth = 1 * dpr;
        ctx.stroke();
      }

      // Center reticle: "+" for paint, "-" for erase.
      const arm = 4 * dpr;
      ctx.setLineDash([]);
      ctx.beginPath();
      ctx.moveTo(x - arm, y);
      ctx.lineTo(x + arm, y);
      if (!erase) {
        ctx.moveTo(x, y - arm);
        ctx.lineTo(x, y + arm);
      }
      ctx.strokeStyle = "rgba(0, 0, 0, 0.82)";
      ctx.lineWidth = 2.6 * dpr;
      ctx.stroke();
      ctx.strokeStyle = strokeLight;
      ctx.lineWidth = 1.25 * dpr;
      ctx.stroke();
      ctx.restore();
    }
  }

  const scheduleDraw = () => { if (!raf) raf = requestAnimationFrame(draw); };
  const stopViewPaint = view.onPaint(() => {
    stageRect = null;
    if (painting || showOverlay) draw();
  });

  function updateCanvasState() {
    const visible = painting || showOverlay;
    canvas.hidden = !visible;
    canvas.classList.toggle("interactive", painting);
    canvas.classList.toggle("pan-ready", painting && spaceHeld && gesture?.kind !== "pan");
    canvas.classList.toggle("panning", gesture?.kind === "pan");
    canvas.dataset.active = String(painting);
    canvas.dataset.overlay = String(showOverlay);
    if (visible) draw();
  }

  // ---- pointer handlers (painting + Space/middle-button pan + live cursor) ---------------------

  function canvasPoint(e, rect) {
    const r = rect || stageRect || (stageRect = view.node.getBoundingClientRect());
    return view.eventPoint(e, r);
  }

  function toUprightClamped(px, py) {
    const p = getParams();
    const {W, H} = getSize();
    const dev = view.toDeveloped(px, py);
    const up = G.developedToUpright(dev.x, dev.y, p, W, H);
    return {dev, u: clamp01(up.u), v: clamp01(up.v)};
  }

  canvas.addEventListener("pointerenter", (e) => {
    if (!painting) return;
    stageRect = view.node.getBoundingClientRect();
    const pt = canvasPoint(e, stageRect);
    cursor.visible = true;
    cursor.x = pt.x;
    cursor.y = pt.y;
    scheduleDraw();
  });

  canvas.addEventListener("pointerleave", () => {
    if (gesture) return;
    cursor.visible = false;
    scheduleDraw();
  });

  canvas.addEventListener("pointerdown", (e) => {
    if (!painting) return;
    stageRect = view.node.getBoundingClientRect();
    const pt = canvasPoint(e, stageRect);
    cursor.visible = true;
    cursor.x = pt.x;
    cursor.y = pt.y;

    // Middle mouse button or Space + primary button pans without leaving brush mode.
    if (e.button === 1 || (e.button === 0 && spaceHeld)) {
      e.preventDefault();
      canvas.setPointerCapture(e.pointerId);
      gesture = {kind: "pan", rect: stageRect, last: pt, moved: false};
      updateCanvasState();
      return;
    }
    if (e.button !== 0) return;

    const p = getParams();
    const layer = getLayer();
    if (!p || !layer) return;
    const {dev, u, v} = toUprightClamped(pt.x, pt.y);
    if (dev.x < 0 || dev.x > 1 || dev.y < 0 || dev.y > 1) return;

    const budget = getBudget();
    if (budget.remainingStrokes <= 0) {
      onLimit?.("strokes");
      return;
    }
    if (budget.remainingPoints <= 0) {
      onLimit?.("points");
      return;
    }

    e.preventDefault();
    onStrokeStart?.();
    canvas.setPointerCapture(e.pointerId);
    const b = getBrush();
    const erase = e.altKey ? !b.erase : !!b.erase;
    const {W, H} = getSize();
    const radius = (b.size * Math.min(W, H)) / 2;
    syncMaskCache();
    if (strokeBuf) strokeBuf.fill(0);

    const firstPt = [u, v];
    gesture = {
      kind: "paint",
      rect: stageRect,
      erase,
      size: b.size,
      feather: b.feather,
      radius,
      rawPoints: [firstPt],
      lastU: u,
      lastV: v,
      maxPoints: budget.remainingPoints,
    };

    if (maskAffine && strokeBuf && baseMask && maskImg) {
      const box = rasterizeStrokeSegment(strokeBuf, maskAffine, firstPt, firstPt, radius, b.feather, W, H);
      if (box) {
        paintMaskRGBA(baseMask, box.x0, box.y0, box.x1, box.y1, strokeBuf, erase);
        maskCtx.putImageData(maskImg, 0, 0, box.x0, box.y0, box.x1 - box.x0 + 1, box.y1 - box.y0 + 1);
      }
    }
    draw();
  });

  canvas.addEventListener("pointermove", (e) => {
    if (!painting) return;
    const rect = gesture ? gesture.rect : stageRect;
    const pt = canvasPoint(e, rect);
    cursor.visible = true;
    cursor.x = pt.x;
    cursor.y = pt.y;
    if (!gesture) {
      scheduleDraw();
      return;
    }
    if (gesture.kind === "pan") {
      const dx = pt.x - gesture.last.x;
      const dy = pt.y - gesture.last.y;
      gesture.last = pt;
      gesture.moved = true;
      view.panBy(dx, dy, {interactive: true, t0: e.timeStamp});
      return;
    }
    const {u, v} = toUprightClamped(pt.x, pt.y);
    const {W, H} = getSize();
    const distUp = Math.hypot((u - gesture.lastU) * W, (v - gesture.lastV) * H);
    if (distUp >= 0.75) {
      const prevPt = [gesture.lastU, gesture.lastV];
      const nextPt = [u, v];
      gesture.rawPoints.push(nextPt);
      gesture.lastU = u;
      gesture.lastV = v;
      if (maskAffine && strokeBuf && baseMask && maskImg) {
        const box = rasterizeStrokeSegment(strokeBuf, maskAffine, prevPt, nextPt, gesture.radius, gesture.feather, W, H);
        if (box) {
          paintMaskRGBA(baseMask, box.x0, box.y0, box.x1, box.y1, strokeBuf, gesture.erase);
          maskCtx.putImageData(maskImg, 0, 0, box.x0, box.y0, box.x1 - box.x0 + 1, box.y1 - box.y0 + 1);
        }
      }
    }
    draw();
  });

  function finishGesture(cancelled = false) {
    if (!gesture) return;
    const g = gesture;
    gesture = null;
    if (g.kind === "pan") {
      updateCanvasState();
      if (g.moved) view.finishPan();
      return;
    }
    if (cancelled) {
      if (baseMask && maskImg && maskW > 0 && maskH > 0) {
        paintMaskRGBA(baseMask, 0, 0, maskW - 1, maskH - 1);
        maskCtx.putImageData(maskImg, 0, 0);
      }
      draw();
      return;
    }
    const {W, H} = getSize();
    const points = simplifyStrokePoints(g.rawPoints, {W, H, size: g.size, maxPoints: g.maxPoints});
    maskCacheKey = "";
    if (!points.length) {
      draw();
      return;
    }
    onStroke?.({
      erase: g.erase,
      size: Math.min(1, Math.max(0.001, f32(g.size))),
      feather: Math.min(1, Math.max(0, f32(g.feather))),
      points,
    });
  }

  canvas.addEventListener("pointerup", () => finishGesture(false));
  canvas.addEventListener("pointercancel", () => finishGesture(true));

  // Track Alt (temporary Paint/Erase toggle) and Space (temporary Pan) while painting.
  const onKeyDown = (e) => {
    if (!painting) return;
    if (e.key === "Alt" && !altHeld) {
      altHeld = true;
      scheduleDraw();
    } else if (e.code === "Space" && !spaceHeld && !isTyping(e.target) && !isTyping(document.activeElement)) {
      e.preventDefault();
      spaceHeld = true;
      updateCanvasState();
    }
  };
  const onKeyUp = (e) => {
    if (e.key === "Alt" && altHeld) {
      altHeld = false;
      if (painting) scheduleDraw();
    } else if (e.code === "Space" && spaceHeld) {
      spaceHeld = false;
      updateCanvasState();
    }
  };
  const onBlur = () => {
    const had = altHeld || spaceHeld;
    altHeld = false;
    spaceHeld = false;
    if (had) updateCanvasState();
  };
  addEventListener("keydown", onKeyDown);
  addEventListener("keyup", onKeyUp);
  addEventListener("blur", onBlur);

  return {
    node: canvas,
    setState({painting: p = painting, showOverlay: o = showOverlay} = {}) {
      const wasPainting = painting;
      painting = !!p;
      showOverlay = !!o;
      if (wasPainting && !painting) {
        if (gesture) finishGesture(true);
        altHeld = false;
        spaceHeld = false;
        cursor.visible = false;
        cursor.previewUntil = 0;
      }
      updateCanvasState();
    },
    invalidateMask() {
      strokesEpoch++;
      maskCacheKey = "";
      if (painting || showOverlay) draw();
    },
    previewCursor(ms = 650) {
      if (!painting) return;
      cursor.previewUntil = performance.now() + ms;
      clearTimeout(previewTimer);
      previewTimer = setTimeout(() => { if (painting) draw(); }, ms + 20);
      draw();
    },
    redraw: draw,
    cursorState: cursorGeometry,
    get painting() { return painting; },
    destroy() {
      stopViewPaint();
      cancelAnimationFrame(raf);
      clearTimeout(previewTimer);
      removeEventListener("keydown", onKeyDown);
      removeEventListener("keyup", onKeyUp);
      removeEventListener("blur", onBlur);
      canvas.remove();
    },
  };
}
