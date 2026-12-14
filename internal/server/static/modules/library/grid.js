// modules/library/grid.js - the virtualised grid. A scroller holds a sizer as tall as all rows;
// a pool of absolutely positioned cells (rows in view plus two above and below) is recycled as
// the view scrolls, so the DOM stays the same size for 100 or 100,000 photos. Summaries come
// from the AssetSource on demand. Thumbnails are set only when a cell settles: while scrolling
// fast the `src` waits for the scroll to slow down, and a cell that is recycled drops its `src`,
// which cancels a load still in flight.
import {el} from "../../lib/dom.js";
import {gridGeometry, visibleRange, cellPosition} from "./model.js";
import {marksNode, paintMarks, badgesNode, paintBadges} from "./cells.js";

const FAST = 3;          // px per ms: above this, thumbnails wait
const SETTLE_MS = 90;    // after the last fast scroll event

export function createGrid({source, selection, thumbURL, onClick, onOpen, onAct, onContext, onRange, inQuick = () => false}) {
  const sizer = el("div.lib-grid-sizer");
  const empty = el("div.lib-grid-empty", {hidden: true});
  const scroller = el("div.lib-grid", {tabindex: "0", role: "grid", "aria-label": "Photos", "aria-multiselectable": "true"}, sizer, empty);
  const active = new Map(); // index → cell
  const free = [];
  let all = 0;              // cells created
  let size = 180;
  let g = gridGeometry(800, size, 0);
  let raf = 0;
  let lastTop = 0;
  let lastT = 0;
  let fast = false;
  let settleTimer = 0;
  const stats = {cancelled: 0, loads: 0, maxCells: 0};

  function newCell() {
    all++;
    const img = el("img", {alt: "", draggable: "false", decoding: "async"});
    const kindNote = el("span.lib-cell-note");
    const num = el("span.lib-num");
    const qc = el("span.lib-qc-dot", {hidden: true, dataset: {tip: "In Quick Collection (B)"}});
    const badges = badgesNode();
    const marks = marksNode();
    const cell = el("div.lib-cell", {role: "gridcell"},
      el("div.lib-cell-head", num, qc, badges),
      el("div.lib-cell-img", img, kindNote),
      el("div.lib-cell-foot", marks));
    Object.assign(cell, {_img: img, _note: kindNote, _num: num, _qc: qc, _badges: badges, _marks: marks, _index: -1, _id: null, _src: null, _want: null, _x: -1, _y: -1});
    scroller.append(cell);
    return cell;
  }

  function setSrc(cell, url) {
    if (cell._src === url) return;
    if (cell._src && !cell._img.complete) stats.cancelled++;
    cell._src = url;
    cell.classList.remove("loaded", "noimg");
    if (url) { cell._img.src = url; stats.loads++; } else cell._img.removeAttribute("src");
  }

  function paintCell(cell, index) {
    const id = source.ids[index];
    if (cell._index !== index) {
      cell._index = index;
      const p = cellPosition(index, g);
      if (p.x !== cell._x || p.y !== cell._y) {
        cell._x = p.x;
        cell._y = p.y;
        cell.style.transform = `translate(${p.x}px,${p.y}px)`;
      }
      cell._num.textContent = String(index + 1);
      cell.setAttribute("aria-rowindex", String(Math.floor(index / g.cols) + 1));
    }
    if (cell._id !== id) {
      cell._id = id;
      cell.dataset.id = String(id);
      setSrc(cell, null);
      cell._want = null;
      cell._asset = undefined;
    }
    const a = source.get(id);
    if (cell._asset === a && cell._src === cell._want) { paintSel(cell); return; }
    cell._asset = a;
    paintBadges(cell._badges, a);
    paintMarks(cell._marks, a);
    const key = a ? `${a.name}|${a.kind}|${a.edit_rev}|${a.label}` : "";
    if (cell._key !== key) {
      cell._key = key;
      cell.dataset.label = a?.label || "none";
      cell.title = a ? a.name : "";
      cell._note.textContent = a ? (a.kind === "video" ? "VIDEO" : "") : "";
      cell.classList.toggle("pending-data", !a);
    }
    const url = a ? thumbURL(a) : null;
    cell._want = url;
    if (!url && a) { setSrc(cell, null); cell.classList.add("noimg"); cell._note.textContent ||= a.kind.toUpperCase(); }
    else if (!fast) setSrc(cell, url);
    paintSel(cell);
  }

  function paintSel(cell) {
    const id = cell._id;
    const sel = selection.has(id);
    if (cell._sel !== sel) { cell._sel = sel; cell.classList.toggle("selected", sel); cell.setAttribute("aria-selected", String(sel)); }
    const act = selection.active === id;
    if (cell._act !== act) { cell._act = act; cell.classList.toggle("active", act); }
    const q = id != null && inQuick(id);
    if (cell._inQuick !== q) { cell._inQuick = q; cell.classList.toggle("in-quick", q); cell._qc.hidden = !q; }
  }

  function update() {
    raf = 0;
    if (scroller.hidden) return;
    const top = scroller.scrollTop;
    const h = scroller.clientHeight;
    const now = performance.now();
    const dt = now - lastT;
    const v = dt > 0 ? Math.abs(top - lastTop) / dt : 0;
    if (lastT && v > FAST && dt < 200) {
      fast = true;
      clearTimeout(settleTimer);
      settleTimer = setTimeout(() => { fast = false; flushImages(); schedule(); }, SETTLE_MS);
    }
    lastTop = top;
    lastT = now;
    const r = visibleRange(top, h, g, 2);
    for (const [idx, cell] of active) {
      if (idx < r.first || idx > r.last) { active.delete(idx); free.push(cell); }
    }
    for (let i = r.first; i <= r.last; i++) {
      let cell = active.get(i);
      if (!cell) {
        cell = free.pop() || newCell();
        if (cell.hidden) cell.hidden = false;
        active.set(i, cell);
      }
      paintCell(cell, i);
    }
    for (const cell of free) {
      if (!cell.hidden) { cell.hidden = true; cell._asset = undefined; setSrc(cell, null); cell._index = -1; }
    }
    stats.maxCells = Math.max(stats.maxCells, all);
    // Summaries: what is in view first, then two screens either way.
    const inView = visibleRange(top, h, g, 0);
    const near = visibleRange(top, h, g, Math.ceil(h / (g.cellH + g.gap)) * 2 + 2);
    const ids = source.ids;
    const primary = ids.slice(inView.first, inView.last + 1);
    // While flinging, only what is in view: the neighbourhood follows when the scroll settles.
    const secondary = fast ? [] : [...ids.slice(inView.last + 1, near.last + 1), ...ids.slice(near.first, inView.first).reverse()];
    source.want(primary, secondary);
    onRange?.(inView.first, inView.last);
  }

  function flushImages() {
    for (const cell of active.values()) if (cell._want && cell._src !== cell._want) setSrc(cell, cell._want);
  }

  const schedule = () => { if (!raf) raf = requestAnimationFrame(update); };
  scroller.addEventListener("scroll", schedule, {passive: true});
  scroller.addEventListener("load", (e) => { const c = e.target.closest?.(".lib-cell"); if (c && e.target === c._img) c.classList.add("loaded"); }, true);
  scroller.addEventListener("error", (e) => { const c = e.target.closest?.(".lib-cell"); if (c && e.target === c._img && c._src) { c.classList.add("noimg"); c._note.textContent ||= "NO PREVIEW"; } }, true);

  // Clicks: stars and flag act on that photo; anywhere else selects (Shift, Mod).
  scroller.addEventListener("click", (e) => {
    const cell = e.target.closest(".lib-cell");
    if (!cell || cell._id == null) return;
    const act = e.target.closest("[data-act]");
    if (act && cell.contains(act)) {
      e.preventDefault();
      onAct?.(cell._id, act.dataset.act, act.dataset.star ? Number(act.dataset.star) : null);
      return;
    }
    onClick?.(cell._id, cell._index, e);
  });
  scroller.addEventListener("dblclick", (e) => {
    const cell = e.target.closest(".lib-cell");
    if (cell && cell._id != null && !e.target.closest("[data-act]")) onOpen?.(cell._id);
  });
  scroller.addEventListener("contextmenu", (e) => {
    const cell = e.target.closest(".lib-cell");
    if (!cell || cell._id == null) return;
    e.preventDefault();
    onContext?.(cell._id, e);
  });

  function layout({keep = null} = {}) {
    const width = scroller.clientWidth || 800;
    const anchorIdx = keep ?? firstVisible();
    const prevCols = g.cols;
    g = gridGeometry(width, size, source.count);
    applyGeometry();
    for (const cell of active.values()) cell._index = -1; // positions change
    if (prevCols !== g.cols && anchorIdx > 0) {
      scroller.scrollTop = cellPosition(anchorIdx, g).y - g.pad;
    }
    update();
  }

  let shown = "";
  function applyGeometry() {
    sizer.style.height = `${g.height}px`;
    scroller.setAttribute("aria-rowcount", String(g.rows));
    const key = `${g.cellW}x${g.cellH}`;
    if (key !== shown) {
      shown = key;
      scroller.style.setProperty("--cell-w", `${g.cellW}px`);
      scroller.style.setProperty("--cell-h", `${g.cellH}px`);
    }
  }

  function firstVisible() {
    if (!g.count) return 0;
    const pitch = g.cellH + g.gap;
    return Math.min(g.count - 1, Math.max(0, Math.floor((scroller.scrollTop - g.pad + pitch / 2) / pitch)) * g.cols);
  }

  // The first photo in view and its offset from the top, to restore after the list changes.
  function anchor() {
    const idx = firstVisible();
    const id = source.ids[idx];
    if (id == null) return null;
    return {id, offset: cellPosition(idx, g).y - scroller.scrollTop, scrollTop: scroller.scrollTop};
  }

  // After the id list changed: keep the anchor photo where it was, else the scroll position.
  function reset(anchorInfo = null, {top = false, center = -1} = {}) {
    g = gridGeometry(scroller.clientWidth || 800, size, source.count);
    applyGeometry();
    for (const cell of active.values()) { cell._index = -1; cell._key = null; }
    if (center >= 0 && !scroller.hidden) {
      scroller.scrollTop = cellPosition(center, g).y - (scroller.clientHeight - g.cellH) / 2;
      lastT = 0; // restoring a deep selection is not a fling
    } else if (top) scroller.scrollTop = 0;
    else if (anchorInfo) {
      const idx = source.indexOf(anchorInfo.id);
      scroller.scrollTop = idx >= 0 ? cellPosition(idx, g).y - anchorInfo.offset : anchorInfo.scrollTop;
    }
    empty.hidden = source.count > 0;
    update();
  }

  function scrollToIndex(i, {center = false} = {}) {
    if (i < 0 || i >= source.count) return;
    const p = cellPosition(i, g);
    const h = scroller.clientHeight;
    if (scroller.hidden) return;
    if (center) scroller.scrollTop = p.y - (h - g.cellH) / 2;
    else if (p.y < scroller.scrollTop + g.pad) scroller.scrollTop = p.y - g.pad;
    else if (p.y + g.cellH > scroller.scrollTop + h - g.pad) scroller.scrollTop = p.y + g.cellH - h + g.pad;
    else return; // no scrolling: selection styling alone was enough
    if (raf) { cancelAnimationFrame(raf); raf = 0; }
    update();
  }

  // Repaint cells in place (marks, badges, summaries that arrived). Synchronous.
  function repaint(ids = null) {
    for (const cell of active.values()) {
      if (ids && !ids.has(cell._id)) continue;
      paintCell(cell, cell._index);
    }
  }
  function repaintSelection() { for (const cell of active.values()) paintSel(cell); }

  const ro = new ResizeObserver(() => layout());
  ro.observe(scroller);

  return {
    node: scroller,
    get cols() { return g.cols; },
    get rowsPerPage() { return Math.max(1, Math.floor(scroller.clientHeight / (g.cellH + g.gap))); },
    get geometry() { return g; },
    get size() { return size; },
    setSize(px) { size = Math.max(90, Math.min(420, Math.round(px))); layout(); return size; },
    setEmpty(node) { empty.replaceChildren(node); },
    layout, reset, anchor, scrollToIndex, repaint, repaintSelection, update,
    cellFor(id) { for (const c of active.values()) if (c._id === id) return c; return null; },
    stats: () => ({...stats, cells: all, inDom: scroller.querySelectorAll(".lib-cell").length, visible: active.size}),
    dispose() { ro.disconnect(); clearTimeout(settleTimer); if (raf) cancelAnimationFrame(raf); },
  };
}
