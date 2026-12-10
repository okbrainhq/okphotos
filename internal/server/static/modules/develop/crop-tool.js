// modules/develop/crop-tool.js - the crop overlay (tool R) drawn over the uncropped picture,
// which the module renders with the "no_crop" flag (API.md 6.3) while the tool is open.
//
// The crop is edited as a frame in upright pixels (geometry.js): drag a corner or an edge to
// resize (the opposite side stays), drag inside to move, drag outside to turn (straighten). An
// aspect ratio, when set, is kept. The frame never leaves the image, turned or not (PARAMS.md 6
// leaves that to the UI). Changes are a draft until the module commits or cancels them.
import * as G from "./geometry.js";

const NS = "http://www.w3.org/2000/svg";
const svg = (tag, attrs = {}) => {
  const n = document.createElementNS(NS, tag);
  for (const [k, v] of Object.entries(attrs)) n.setAttribute(k, String(v));
  return n;
};

const HANDLES = [[-1, -1], [0, -1], [1, -1], [1, 0], [1, 1], [0, 1], [-1, 1], [-1, 0]];

// view: the canvas view (view.js). getDraft() → {crop, rotate, flip_h}; getSize() → {W, H};
// getRatio() → upright w/h or null; onChange(crop, {final, t0}).
export function createCropTool(view, {getDraft, getSize, getRatio, onChange}) {
  const root = svg("svg", {class: "crop-overlay", "aria-hidden": "true"});
  const shade = svg("path", {class: "crop-shade", "fill-rule": "evenodd"});
  const frameEl = svg("polygon", {class: "crop-frame"});
  const thirds = svg("path", {class: "crop-thirds"});
  const handles = HANDLES.map(([hx, hy]) => {
    const h = svg("rect", {class: `crop-handle h${hx}${hy}`, "data-hx": hx, "data-hy": hy});
    h.dataset.hx = String(hx);
    h.dataset.hy = String(hy);
    return h;
  });
  root.append(shade, thirds, frameEl, ...handles);
  // SVG elements have no `hidden` property: the attribute is set directly.
  root.setAttribute("hidden", "");
  view.node.append(root);

  let active = false;
  let gesture = null;

  // Upright pixels → canvas device pixels, through the display mapping (rotate, flip).
  function toCanvas(px, py) {
    const {W, H} = getSize();
    const d = getDraft();
    const disp = G.uprightToDisplay(px / W, py / H, d.rotate, d.flip_h);
    return view.toCanvas(disp.x, disp.y);
  }
  function toUpright(cx, cy) {
    const {W, H} = getSize();
    const d = getDraft();
    const dev = view.toDeveloped(cx, cy);
    const u = G.displayToUpright(dev.x, dev.y, d.rotate, d.flip_h);
    return [u.u * W, u.v * H];
  }

  function draw() {
    if (!active) return;
    const {C} = view;
    root.setAttribute("viewBox", `0 0 ${C.w} ${C.h}`);
    const {W, H} = getSize();
    const f = G.cropToFrame(getDraft().crop, W, H);
    const pts = G.corners(f).map(([x, y]) => toCanvas(x, y));
    const poly = pts.map((p) => `${p.x.toFixed(1)},${p.y.toFixed(1)}`).join(" ");
    frameEl.setAttribute("points", poly);
    shade.setAttribute("d", `M0 0H${C.w}V${C.h}H0Z M${pts.map((p) => `${p.x.toFixed(1)} ${p.y.toFixed(1)}`).join(" L")}Z`);
    let d = "";
    for (const t of [-1 / 3, 1 / 3]) {
      const a = toCanvas(...G.framePoint(f, t, -1));
      const b = toCanvas(...G.framePoint(f, t, 1));
      const c = toCanvas(...G.framePoint(f, -1, t));
      const e = toCanvas(...G.framePoint(f, 1, t));
      d += `M${a.x} ${a.y}L${b.x} ${b.y}M${c.x} ${c.y}L${e.x} ${e.y}`;
    }
    thirds.setAttribute("d", d);
    const s = 9 * view.dpr;
    handles.forEach((h, i) => {
      const [hx, hy] = HANDLES[i];
      const p = toCanvas(...G.framePoint(f, hx, hy));
      h.setAttribute("x", (p.x - s / 2).toFixed(1));
      h.setAttribute("y", (p.y - s / 2).toFixed(1));
      h.setAttribute("width", s);
      h.setAttribute("height", s);
    });
  }
  view.onPaint(draw);

  root.addEventListener("pointerdown", (e) => {
    if (!active || e.button !== 0) return;
    e.preventDefault();
    const rect = view.node.getBoundingClientRect();
    const p = view.eventPoint(e, rect);
    const {W, H} = getSize();
    const start = G.cropToFrame(getDraft().crop, W, H);
    const up = toUpright(p.x, p.y);
    const t = e.target;
    let kind;
    if (t.dataset?.hx !== undefined) kind = {type: "handle", hx: Number(t.dataset.hx), hy: Number(t.dataset.hy)};
    else {
      const [lx, ly] = G.toLocal(start, up[0], up[1]);
      kind = Math.abs(lx) <= start.w / 2 && Math.abs(ly) <= start.h / 2 ? {type: "move"} : {type: "turn", a0: Math.atan2(up[1] - start.cy, up[0] - start.cx)};
    }
    root.setPointerCapture(e.pointerId);
    root.dataset.gesture = kind.type;
    gesture = {rect, start, up0: up, kind, moved: false};
  });
  root.addEventListener("pointermove", (e) => {
    if (!gesture) return;
    const p = view.eventPoint(e, gesture.rect);
    const up = toUpright(p.x, p.y);
    const {W, H} = getSize();
    const {start, kind} = gesture;
    let f;
    if (kind.type === "handle") f = G.dragHandle(start, kind.hx, kind.hy, up[0], up[1], W, H, getRatio());
    else if (kind.type === "move") f = G.moveFrame(start, up[0] - gesture.up0[0], up[1] - gesture.up0[1], W, H);
    else {
      // The frame follows the pointer around its centre; a turn of the frame one way is a turn of
      // the picture the other way, which is what crop.angle measures.
      const a = Math.atan2(up[1] - start.cy, up[0] - start.cx);
      let delta = ((a - kind.a0) * 180) / Math.PI;
      if (delta > 180) delta -= 360;
      if (delta < -180) delta += 360;
      f = G.setAngle(start, Math.round((start.angle - delta) * 10) / 10, W, H);
    }
    gesture.moved = true;
    onChange(G.frameToCrop(f, W, H), {final: false, t0: e.timeStamp});
  });
  const end = () => {
    if (!gesture) return;
    const moved = gesture.moved;
    gesture = null;
    delete root.dataset.gesture;
    if (moved) onChange(getDraft().crop, {final: true});
  };
  root.addEventListener("pointerup", end);
  root.addEventListener("pointercancel", end);

  return {
    node: root,
    open() { active = true; root.removeAttribute("hidden"); draw(); },
    close() { active = false; gesture = null; root.setAttribute("hidden", ""); },
    redraw: draw,
    get active() { return active; },
  };
}
