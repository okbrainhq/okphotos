// modules/library/views.js - the filmstrip and the single-photo views: loupe (E), compare (C)
// and survey (N). The filmstrip is virtualised like the grid (one row, recycled cells). The
// views show the rendered preview (/img/preview) over the thumbnail, which is usually cached
// already, and abandon a preview load when the photo changes.
import {el} from "../../lib/dom.js";
import {iconButton, setTip, closeContextMenu} from "../../lib/components.js";
import {marksNode, paintMarks, badgesNode, paintBadges} from "./cells.js";

// ---- filmstrip ---------------------------------------------------------------------------------

const FW = 104; // cell pitch
export function createFilmstrip({source, selection, thumbURL, onClick, onOpen, onAct, onContext, inQuick = () => false}) {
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
    paintSel(cell);
  }
  function paintSel(cell) {
    const id = cell._id;
    cell.classList.toggle("selected", selection.has(id));
    cell.classList.toggle("active", selection.active === id);
    cell.classList.toggle("in-quick", id != null && inQuick(id));
  }
  function update() {
    raf = 0;
    if (node.hidden) return;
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
  node.addEventListener("contextmenu", (e) => {
    e.preventDefault();
    const c = e.target.closest(".lib-fcell");
    if (!c || c.hidden || c._id == null) { closeContextMenu(); return; }
    onContext?.(c._id, e);
  });

  return {
    node,
    update,
    dispose() { if (raf) cancelAnimationFrame(raf); },
    repaintSelection() { for (const c of active.values()) paintSel(c); },
    reset(i) {
      sizer.style.width = `${source.count * FW + 8}px`;
      if (i >= 0) node.scrollLeft = 4 + i * FW - (node.clientWidth - FW) / 2;
      update();
    },
    repaint(ids = null) { for (const c of active.values()) if (!ids || ids.has(c._id)) paint(c, c._index); },
    reveal(i) {
      if (i < 0) return;
      const x = 4 + i * FW;
      const w = node.clientWidth;
      if (x >= node.scrollLeft && x + FW <= node.scrollLeft + w) return;
      node.scrollLeft = x - (w - FW) / 2;
      if (raf) { cancelAnimationFrame(raf); raf = 0; }
      update();
    },
    stats: () => ({cells: all}),
  };
}

// ---- one photo ----------------------------------------------------------------------------------

// A photo frame: the thumbnail at once, the preview over it when it has loaded.
function photoFrame(cls = "") {
  const note = el("span.lib-photo-note");
  const node = el("div.lib-photo", {class: cls || null}, note);
  let cur = null;
  let images = [];
  node.show = (a, {thumbURL, previewURL}) => {
    const key = a ? `${a.id}:${a.sha}:${a.edit_rev}` : null;
    if (key === cur) return;
    cur = key;
    // Never reuse an image still decoding another photo. A detached load/error
    // (including A → B → A) cannot promote the wrong preview or hide its thumb.
    for (const img of images) { img.onload = img.onerror = null; img.removeAttribute("src"); img.remove(); }
    images = [];
    node.classList.remove("full");
    node.dataset.id = a ? String(a.id) : "";
    note.textContent = "";
    if (!a) return;
    let pending = 0;
    for (const [kind, url] of [["thumb", thumbURL(a)], ["full", previewURL(a)]]) {
      if (!url) continue;
      const img = el(`img.lib-photo-${kind}`, {alt: "", draggable: "false", decoding: "async", hidden: true});
      images.push(img);
      pending++;
      img.onload = () => {
        if (!images.includes(img)) return;
        img.hidden = false;
        if (kind === "full") node.classList.add("full");
      };
      img.onerror = () => { if (images.includes(img) && !--pending) note.textContent = "No preview"; };
      node.insertBefore(img, note);
      img.src = url;
    }
    if (!pending) note.textContent = a.kind === "video" ? "Video: no preview" : "No preview";
  };
  return node;
}

function infoBar() {
  const name = el("strong.lib-info-name");
  const meta = el("span.lib-info-meta");
  const pos = el("span.lib-info-pos");
  const qc = el("span.lib-qc-badge", {hidden: true, dataset: {tip: "In Quick Collection (B)"}}, "QC");
  const marks = marksNode();
  const badges = badgesNode();
  const node = el("div.lib-info", el("div.lib-info-text", name, meta), el("div.lib-info-marks", marks, qc, badges, pos));
  node.paint = (a, index, count, quick = false) => {
    name.textContent = a ? a.name : "…";
    meta.textContent = a ? [a.captured_at ? a.captured_at.replace("T", " ") : "no capture time", a.model || null, a.iso ? `ISO ${a.iso}` : null,
      a.aperture ? `f/${a.aperture}` : null, a.shutter ? shutterText(a.shutter) : null, a.focal ? `${a.focal} mm` : null].filter(Boolean).join(" · ") : "";
    pos.textContent = index >= 0 ? `${(index + 1).toLocaleString("en-US")} / ${count.toLocaleString("en-US")}` : "";
    qc.hidden = !quick;
    paintMarks(marks, a);
    paintBadges(badges, a);
    node.dataset.id = a ? String(a.id) : "";
    node.dataset.quick = quick ? "1" : "";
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
export function createViewer({source, selection, thumbURL, previewURL, onAct, onPick, inQuick = () => false}) {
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
      p.info.paint(a, id == null ? -1 : source.indexOf(id), source.count, id != null && inQuick(id));
      p.node.classList.toggle("active", id != null && id === focus);
      p.node.hidden = id == null && kind !== "loupe";
    });
    source.want(ids.filter((x) => x != null));
  }
  function repaint(changed) {
    for (const p of panes) {
      if (changed && !changed.has(p.id)) continue;
      const a = p.id == null ? null : source.get(p.id);
      p.frame.show(a, {thumbURL, previewURL});
      p.info.paint(a, p.id == null ? -1 : source.indexOf(p.id), source.count, p.id != null && inQuick(p.id));
    }
  }
  return {node, show, repaint, reset() { for (const p of panes) p.frame.show(null, {}); layoutKey = ""; }};
}

// Fullscreen single-photo overlay (F / top-left icon): reuses photoFrame and infoBar so
// preview promotion, marks and Quick Collection state match the loupe.
export function createFullscreenViewer({source, thumbURL, previewURL, onAct, onExit, inQuick = () => false}) {
  const frame = photoFrame("lib-fs-photo");
  const info = infoBar();
  const exitBtn = iconButton("fullscreen-exit", "Exit fullscreen", () => onExit?.(), {cls: "small lib-fs-exit"});
  setTip(exitBtn, "Exit fullscreen", "F / Esc");
  const node = el("div.lib-fullscreen", {hidden: true, tabindex: "-1", role: "region", "aria-label": "Fullscreen photo"}, exitBtn, frame, info);
  let curId = null;

  node.addEventListener("click", (e) => {
    const act = e.target.closest("[data-act]");
    if (act && curId != null) onAct?.(curId, act.dataset.act, act.dataset.star ? Number(act.dataset.star) : null);
  });

  function show(id) {
    curId = id ?? null;
    const a = curId == null ? null : source.get(curId);
    frame.show(a, {thumbURL, previewURL});
    info.paint(a, curId == null ? -1 : source.indexOf(curId), source.count, curId != null && inQuick(curId));
    if (curId != null) source.want([curId]);
  }
  function repaint(changed = null) {
    if (curId == null) return;
    if (changed && !changed.has(curId)) return;
    const a = source.get(curId);
    frame.show(a, {thumbURL, previewURL});
    info.paint(a, source.indexOf(curId), source.count, inQuick(curId));
  }
  function reset() {
    curId = null;
    frame.show(null, {});
    info.paint(null, -1, 0, false);
  }

  return {node, exitBtn, show, repaint, reset};
}

// Keep at most two low-priority renditions, and only once focus settles.
// These images are never attached to a pane; the browser shares the URL cache.
export function previewWarmer() {
  const images = new Map();
  let timer;
  function update(urls) {
    clearTimeout(timer);
    const wanted = [...new Set(urls.filter(Boolean))].slice(0, 2);
    for (const [url, img] of images) if (!wanted.includes(url)) {
      img.removeAttribute("src");
      images.delete(url);
    }
    if (wanted.some((url) => !images.has(url))) timer = setTimeout(() => {
      for (const url of wanted) if (!images.has(url)) {
        const img = new Image();
        img.fetchPriority = "low";
        img.decoding = "async";
        images.set(url, img);
        img.src = url;
      }
    }, 90);
  }
  return {update, clear: () => update([])};
}
