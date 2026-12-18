// modules/develop/curve-editor.js - the Tone Curve panel: one editor for curve.rgb, .r, .g and .b
// (PARAMS.md 2). Click to add a point, drag to move it, double-click (or Delete) to remove it.
// Keyboard: the editor is focusable; Tab/Shift+Tab inside it pick a point, arrows move it
// (Shift: ×5), Delete removes it. The luma histogram is drawn faintly behind the curve.
import {el} from "../../lib/dom.js";
import {segmented, iconButton} from "../../lib/components.js";
import {interpolator, insertPoint, movePoint, removePoint, hitPoint, isIdentity, IDENTITY} from "./curve.js";

const CHANNELS = [
  {value: "rgb", label: "RGB", color: "#d4d4d4"},
  {value: "r", label: "Red", color: "#e0605a"},
  {value: "g", label: "Green", color: "#5fbf6c"},
  {value: "b", label: "Blue", color: "#4f8fd9"},
];

// onChange(key, points|null, {final, t0}); getCurve(channel) → points|null.
export function curveEditor({rows, getCurve, onChange}) {
  const available = CHANNELS.filter((c) => rows.some((r) => r.key === `curve.${c.value}`));
  let channel = "rgb";
  let selected = -1;
  let drag = null;
  let hist = null;
  let disabled = false;

  const canvas = el("canvas.curve-canvas", {tabindex: "0", role: "application", "aria-label": "Tone curve editor: click to add a point, drag to move, double-click to remove", dataset: {nativeKeys: "left right up down delete backspace tab"}});
  const seg = segmented(available.map((c) => ({value: c.value, label: c.label})), {value: channel, label: "Curve channel", onChange: (v) => { channel = v; selected = -1; draw(); }});
  const resetBtn = iconButton("refresh", "Reset this channel", () => { if (!disabled && !isIdentity(getCurve(channel))) commit(null, true, "reset"); }, {cls: "small"});
  const readout = el("span.curve-readout.muted", "");
  const node = el("div.curve-editor", el("div.curve-bar", seg, readout, resetBtn), el("div.curve-wrap", canvas));

  const dpr = () => globalThis.devicePixelRatio || 1;
  let sizePx = 0;
  const ro = new ResizeObserver((entries) => {
    const w = Math.round(entries[0].contentRect.width);
    if (w > 0 && w !== sizePx) { sizePx = w; canvas.width = Math.round(w * dpr()); canvas.height = Math.round(w * dpr()); draw(); }
  });
  ro.observe(canvas);

  const pts = () => getCurve(channel) || IDENTITY;
  const keyOf = () => `curve.${channel}`;

  function commit(points, final, why = "edit", t0 = null) {
    let value = points;
    if (value && isIdentity(value)) value = null;
    if (channel === "rgb" && value === null) value = [[0, 0], [1, 1]];
    onChange(keyOf(), value, {final, t0, why});
    draw();
  }

  const pad = 8;
  function toCurve(e) {
    const r = canvas.getBoundingClientRect();
    const inner = r.width - 2 * pad;
    return {x: (e.clientX - r.left - pad) / inner, y: 1 - (e.clientY - r.top - pad) / inner};
  }

  canvas.addEventListener("pointerdown", (e) => {
    if (e.button !== 0 || disabled) return;
    canvas.focus({preventScroll: true});
    const p = toCurve(e);
    const cur = pts();
    let i = hitPoint(cur, p.x, p.y, 0.035);
    let points = cur;
    let added = false;
    if (i < 0) {
      const ins = insertPoint(cur, p.x, p.y);
      if (!ins) return;
      points = ins.points;
      i = ins.index;
      added = true;
      commit(points, false, "add", e.timeStamp);
    }
    selected = i;
    drag = {i, points, pointerId: e.pointerId, moved: false, added};
    canvas.setPointerCapture(e.pointerId);
    draw();
  });
  canvas.addEventListener("pointermove", (e) => {
    if (!drag) {
      if (!sizePx) return;
      const p = toCurve(e);
      if (p.x >= 0 && p.x <= 1) {
        const y = interpolator(getCurve(channel))(p.x);
        readout.textContent = `${Math.round(p.x * 255)} → ${Math.round(y * 255)}`;
      }
      return;
    }
    const p = toCurve(e);
    drag.points = movePoint(drag.points, drag.i, p.x, p.y);
    drag.moved = true;
    commit(drag.points, false, "move", e.timeStamp);
  });
  const end = () => {
    if (!drag) return;
    const d = drag;
    drag = null;
    if (d.moved || d.added) commit(d.points, true, d.moved ? "move" : "add");
  };
  canvas.addEventListener("pointerup", end);
  canvas.addEventListener("pointercancel", end);
  canvas.addEventListener("pointerleave", () => { if (!drag) readout.textContent = ""; });
  canvas.addEventListener("dblclick", (e) => {
    if (disabled) return;
    const p = toCurve(e);
    const cur = pts();
    const i = hitPoint(cur, p.x, p.y, 0.035);
    if (i >= 0 && cur.length > 2) { selected = -1; commit(removePoint(cur, i), true, "remove"); }
  });
  canvas.addEventListener("keydown", (e) => {
    if (disabled) return;
    const cur = pts();
    if (e.key === "Tab") {
      const next = selected + (e.shiftKey ? -1 : 1);
      if (next < 0 || next >= cur.length) { selected = -1; draw(); return; } // let the focus leave
      e.preventDefault();
      selected = next;
      draw();
      return;
    }
    if (selected < 0 || selected >= cur.length) return;
    const d = e.shiftKey ? 0.05 : 0.01;
    let [x, y] = cur[selected];
    if (e.key === "ArrowLeft") x -= d;
    else if (e.key === "ArrowRight") x += d;
    else if (e.key === "ArrowUp") y += d;
    else if (e.key === "ArrowDown") y -= d;
    else if ((e.key === "Delete" || e.key === "Backspace") && cur.length > 2) {
      e.preventDefault();
      const out = removePoint(cur, selected);
      selected = -1;
      commit(out, true, "remove");
      return;
    } else return;
    e.preventDefault();
    commit(movePoint(cur, selected, x, y), true, "key");
  });

  function draw() {
    const g = canvas.getContext("2d");
    const W = canvas.width;
    if (!W) return;
    const k = dpr();
    const p = pad * k;
    const inner = W - 2 * p;
    const X = (x) => p + x * inner;
    const Y = (y) => p + (1 - y) * inner;
    g.clearRect(0, 0, W, W);
    g.fillStyle = "#111";
    g.fillRect(p, p, inner, inner);
    if (hist?.luma) {
      const max = Math.max(1, ...hist.luma.slice(1, 255));
      g.fillStyle = "rgba(212,212,212,0.10)";
      for (let i = 0; i < 256; i++) {
        const hgt = Math.min(1, Math.sqrt(hist.luma[i] / max)) * inner;
        g.fillRect(X(i / 256), p + inner - hgt, inner / 256 + 0.5, hgt);
      }
    }
    g.strokeStyle = "#2b2b2b";
    g.lineWidth = 1;
    g.beginPath();
    for (let i = 1; i < 4; i++) { g.moveTo(X(i / 4), p); g.lineTo(X(i / 4), p + inner); g.moveTo(p, Y(i / 4)); g.lineTo(p + inner, Y(i / 4)); }
    g.stroke();
    g.strokeStyle = "#3a3a3a";
    g.strokeRect(p + 0.5, p + 0.5, inner - 1, inner - 1);
    g.beginPath();
    g.moveTo(X(0), Y(0));
    g.lineTo(X(1), Y(1));
    g.setLineDash([3 * k, 3 * k]);
    g.stroke();
    g.setLineDash([]);
    // Other channels faintly, the current one bright.
    for (const c of available) {
      const curve = getCurve(c.value);
      if (c.value !== channel && (!curve || isIdentity(curve))) continue;
      const f = interpolator(curve);
      g.strokeStyle = c.color;
      g.globalAlpha = c.value === channel ? 1 : 0.35;
      g.lineWidth = (c.value === channel ? 2 : 1) * k;
      g.beginPath();
      for (let i = 0; i <= 128; i++) { const x = i / 128; const y = f(x); if (i) g.lineTo(X(x), Y(y)); else g.moveTo(X(x), Y(y)); }
      g.stroke();
    }
    g.globalAlpha = 1;
    const color = available.find((c) => c.value === channel)?.color || "#d4d4d4";
    pts().forEach(([x, y], i) => {
      const s = (i === selected ? 5 : 4) * k;
      g.fillStyle = i === selected ? "#f2f2f2" : "#111";
      g.strokeStyle = color;
      g.lineWidth = 1.5 * k;
      g.fillRect(X(x) - s, Y(y) - s, 2 * s, 2 * s);
      g.strokeRect(X(x) - s, Y(y) - s, 2 * s, 2 * s);
    });
  }

  return {
    node,
    sync() {
      if (drag) return;
      if (selected >= pts().length) selected = -1;
      draw();
    },
    finishInteraction({commit: doCommit = true} = {}) {
      const d = drag;
      drag = null;
      if (d && doCommit && (d.moved || d.added)) commit(d.points, true, d.moved ? "move" : "add");
      if (selected !== -1) { selected = -1; draw(); }
    },
    setHistogram(h) { hist = h; if (!drag) draw(); },
    setDisabled(on) {
      const next = !!on;
      if (next === disabled) return;
      disabled = next;
      node.classList.toggle("disabled", disabled);
    },
    get channel() { return channel; },
    destroy() { ro.disconnect(); },
  };
}
