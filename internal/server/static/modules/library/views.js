// modules/library/views.js - the filmstrip and the single-photo views: loupe (E), compare (C)
// and survey (N). The filmstrip is virtualised like the grid (one row, recycled cells). The
// views show the rendered preview (/img/preview) over the thumbnail, which is usually cached
// already, and abandon a preview load when the photo changes.
import {el} from "../../lib/dom.js";
import {marksNode, paintMarks, badgesNode, paintBadges} from "./cells.js";

// ---- filmstrip ---------------------------------------------------------------------------------

const FW = 104; // cell pitch
export function createFilmstrip({source, selection, thumbURL, onClick, onOpen, onAct}) {
  const sizer = el("div.lib-film-sizer");
  const node = el("div.lib-film", {tabindex: "-1", "aria-label": "Filmstrip"}, sizer);
  const active = new Map();
  const free = [];
  let raf = 0;
  let all = 0;

  function newCell() {
    all++;
    const img = el("img", {alt: "", draggable: "false", decoding: "async"});
    const marks = marksNode();
    const cell = el("div.lib-fcell", el("div.lib-fcell-img", img), marks);
    Object.assign(cell, {_img: img, _marks: marks, _index: -1, _id: null, _src: null});
    node.append(cell);
    return cell;
  }
  function paint(cell, i) {
    const id = source.ids[i];
    if (cell._index !== i) { cell._index = i; cell.style.transform = `translateX(${4 + i * FW}px)`; }
    if (cell._id !== id) { cell._id = id; cell.dataset.id = String(id); cell._src = null; cell._img.removeAttribute("src"); }
    const a = source.get(id);
    paintMarks(cell._marks, a);
    const url = a ? thumbURL(a) : null;
    if (url !== cell._src) { cell._src = url; if (url) cell._img.src = url; else cell._img.removeAttribute("src"); }
    cell.classList.toggle("selected", selection.has(id));
    cell.classList.toggle("active", selection.active === id);
  }
  function update() {
    raf = 0;
    const left = node.scrollLeft;
    const w = node.clientWidth || 800;
    const n = source.count;
    const first = Math.max(0, Math.floor(left / FW) - 3);
    const last = Math.min(n - 1, Math.ceil((left + w) / FW) + 3);
    for (const [i, c] of active) if (i < first || i > last) { active.delete(i); free.push(c); }
    for (let i = first; i <= last; i++) {
      let c = active.get(i);
      if (!c) { c = free.pop() || newCell(); c.hidden = false; active.set(i, c); }
      paint(c, i);
    }
    for (const c of free) if (!c.hidden) { c.hidden = true; c._index = -1; c._src = null; c._img.removeAttribute("src"); }
    source.want(source.ids.slice(first, last + 1));
  }
  const schedule = () => { if (!raf) raf = requestAnimationFrame(update); };
  node.addEventListener("scroll", schedule, {passive: true});
  node.addEventListener("wheel", (e) => {
    if (Math.abs(e.deltaY) > Math.abs(e.deltaX)) { node.scrollLeft += e.deltaY; e.preventDefault(); }
  }, {passive: false});
  node.addEventListener("click", (e) => {
    const c = e.target.closest(".lib-fcell");
    if (!c || c._id == null) return;
    const act = e.target.closest("[data-act]");
    if (act) { onAct?.(c._id, act.dataset.act, act.dataset.star ? Number(act.dataset.star) : null); return; }
    onClick?.(c._id, c._index, e);
  });
  node.addEventListener("dblclick", (e) => { const c = e.target.closest(".lib-fcell"); if (c && c._id != null) onOpen?.(c._id); });

  return {
    node,
    reset() {
      sizer.style.width = `${source.count * FW + 8}px`;
      for (const c of active.values()) c._index = -1;
      update();
    },
    repaint(ids = null) { for (const c of active.values()) if (!ids || ids.has(c._id)) paint(c, c._index); },
    reveal(i) {
      if (i < 0) return;
      const x = 4 + i * FW;
      const w = node.clientWidth;
      if (x < node.scrollLeft || x + FW > node.scrollLeft + w) node.scrollLeft = x - (w - FW) / 2;
      if (raf) { cancelAnimationFrame(raf); raf = 0; }
      update();
    },
    stats: () => ({cells: all}),
  };
}

// ---- one photo ----------------------------------------------------------------------------------

// A photo frame: the thumbnail at once, the preview over it when it has loaded.
function photoFrame(cls = "") {
  const thumb = el("img.lib-photo-thumb", {alt: "", draggable: "false"});
  const full = el("img.lib-photo-full", {alt: "", draggable: "false", decoding: "async"});
  const note = el("span.lib-photo-note");
  const node = el("div.lib-photo", {class: cls || null}, thumb, full, note);
  let cur = null;
  // A rendition that fails (404 no_preview, 503 while its root is offline) is hidden, never the
  // browser's broken-image glyph; with neither the thumbnail nor the preview the frame says so.
  const failed = {thumb: false, full: false};
  const noPreview = () => { if (failed.full && (failed.thumb || !thumb.getAttribute("src"))) note.textContent = "No preview"; };
  full.addEventListener("load", () => { full.hidden = false; node.classList.add("full"); });
  full.addEventListener("error", () => { if (!full.getAttribute("src")) return; full.hidden = true; failed.full = true; noPreview(); });
  thumb.addEventListener("load", () => { thumb.hidden = false; });
  thumb.addEventListener("error", () => { if (!thumb.getAttribute("src")) return; thumb.hidden = true; failed.thumb = true; noPreview(); });
  node.show = (a, {thumbURL, previewURL}) => {
    const key = a ? `${a.id}:${a.edit_rev}` : null;
    if (key === cur) return;
    cur = key;
    node.classList.remove("full");
    note.textContent = "";
    failed.thumb = failed.full = false;
    thumb.hidden = full.hidden = false;
    full.removeAttribute("src"); // abandons a preview still loading
    const t = a ? thumbURL(a) : null;
    const p = a ? previewURL(a) : null;
    if (t) thumb.src = t; else thumb.removeAttribute("src");
    if (p) full.src = p;
    if (a && !t && !p) note.textContent = a.kind === "video" ? "Video: no preview" : "No preview";
    node.dataset.id = a ? String(a.id) : "";
  };
  return node;
}

function infoBar() {
  const name = el("strong.lib-info-name");
  const meta = el("span.lib-info-meta");
  const pos = el("span.lib-info-pos");
  const marks = marksNode();
  const badges = badgesNode();
  const node = el("div.lib-info", el("div.lib-info-text", name, meta), el("div.lib-info-marks", marks, badges, pos));
  node.paint = (a, index, count) => {
    name.textContent = a ? a.name : "…";
    meta.textContent = a ? [a.captured_at ? a.captured_at.replace("T", " ") : "no capture time", a.model || null, a.iso ? `ISO ${a.iso}` : null,
      a.aperture ? `f/${a.aperture}` : null, a.shutter ? shutterText(a.shutter) : null, a.focal ? `${a.focal} mm` : null].filter(Boolean).join(" · ") : "";
    pos.textContent = index >= 0 ? `${(index + 1).toLocaleString("en-US")} / ${count.toLocaleString("en-US")}` : "";
    paintMarks(marks, a);
    paintBadges(badges, a);
    node.dataset.id = a ? String(a.id) : "";
  };
  return node;
}

export function shutterText(s) {
  if (!s) return "";
  if (s >= 0.3) return `${Math.round(s * 10) / 10} s`;
  return `1/${Math.round(1 / s)} s`;
}

// The loupe, compare and survey views share one stage. `show(view, state)` rebuilds the layout
// when the view or the photos change and repaints marks in place otherwise.
export function createViewer({source, selection, thumbURL, previewURL, onAct, onPick}) {
  const node = el("div.lib-viewer", {tabindex: "-1"});
  let view = null;
  let panes = []; // [{frame, info, id, role}]
  let layoutKey = "";

  function pane(role) {
    const frame = photoFrame();
    const info = infoBar();
    const tag = role ? el("span.lib-pane-role", role === "select" ? "Select" : role === "candidate" ? "Candidate" : "") : null;
    const p = el("div.lib-pane", {dataset: {role: role || "single"}}, tag, frame, info);
    return {node: p, frame, info, id: null, role};
  }

  function build(kind, ids) {
    node.replaceChildren();
    node.dataset.view = kind;
    panes = [];
    if (kind === "loupe") {
      const p = pane(null);
      panes.push(p);
      node.append(p.node);
    } else if (kind === "compare") {
      const wrap = el("div.lib-compare");
      for (const role of ["select", "candidate"]) { const p = pane(role); panes.push(p); wrap.append(p.node); }
      node.append(wrap);
    } else {
      const wrap = el("div.lib-survey");
      const n = ids.length;
      const w = node.clientWidth || 1000;
      const h = node.clientHeight || 700;
      let cols = 1;
      for (let c = 1; c <= n; c++) { const rows = Math.ceil(n / c); if ((w / c) / (h / rows) <= 1.6) { cols = c; break; } cols = c; }
      wrap.style.gridTemplateColumns = `repeat(${cols}, minmax(0, 1fr))`;
      for (let k = 0; k < n; k++) { const p = pane(null); panes.push(p); wrap.append(p.node); }
      node.append(wrap);
    }
  }

  node.addEventListener("click", (e) => {
    const p = e.target.closest(".lib-pane");
    if (!p) return;
    const id = Number(p.querySelector(".lib-photo")?.dataset.id);
    if (!id) return;
    const act = e.target.closest("[data-act]");
    if (act) { onAct?.(id, act.dataset.act, act.dataset.star ? Number(act.dataset.star) : null); return; }
    onPick?.(id, p.dataset.role);
  });

  // ids: the photos shown, in pane order. focus: the id marks go to.
  function show(kind, ids, focus) {
    const key = `${kind}:${kind === "survey" ? ids.length : ""}`;
    if (key !== layoutKey || view !== kind) { build(kind, ids); layoutKey = key; view = kind; }
    panes.forEach((p, k) => {
      const id = ids[k] ?? null;
      p.id = id;
      const a = id == null ? null : source.get(id);
      p.frame.show(a, {thumbURL, previewURL});
      p.info.paint(a, id == null ? -1 : source.indexOf(id), source.count);
      p.node.classList.toggle("active", id != null && id === focus);
      p.node.hidden = id == null && kind !== "loupe";
    });
    source.want(ids.filter((x) => x != null));
  }
  function repaint() {
    for (const p of panes) {
      const a = p.id == null ? null : source.get(p.id);
      p.frame.show(a, {thumbURL, previewURL});
      p.info.paint(a, p.id == null ? -1 : source.indexOf(p.id), source.count);
    }
  }
  return {node, show, repaint, reset() { layoutKey = ""; }};
}
