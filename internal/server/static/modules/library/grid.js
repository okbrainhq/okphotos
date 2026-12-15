// modules/library/grid.js - the virtualised grid. A scroller holds a sizer as tall as all rows;
// a pool of absolutely positioned cells (rows in view plus two above and below) is recycled as
// the view scrolls, so the DOM stays the same size for 100 or 100,000 photos. Summaries come
// from the AssetSource on demand. Thumbnails are scheduled with a bounded viewport-first queue
// so visible tiles load ahead of overscan without starving HTTP/1.1 catalog requests; while
// scrolling fast new thumbnail starts wait for settle, and recycled cells cancel immediately.
import {el} from "../../lib/dom.js";
import {createImageScheduler, createPreviewWarmup, DEFAULT_IMAGE_CONCURRENCY} from "../../lib/img-scheduler.js";
import {gridGeometry, visibleRange, cellPosition} from "./model.js";
import {marksNode, paintMarks, badgesNode, paintBadges} from "./cells.js";

const FAST = 3;          // px per ms: above this, thumbnails wait
const SETTLE_MS = 90;    // after the last fast scroll event

export function createGrid({
  source, selection, thumbURL, onClick, onOpen, onAct, onContext, onRange,
  onDragStart = null,
  onDragEnd = null,
  inQuick = () => false,
  api = null,
  canWarm = () => false,
  maxConcurrent = DEFAULT_IMAGE_CONCURRENCY,
}) {
  const sizer = el("div.lib-grid-sizer");
  const empty = el("div.lib-grid-empty", {hidden: true});
  const scroller = el("div.lib-grid", {tabindex: "0", role: "grid", "aria-label": "Photos", "aria-multiselectable": "true"}, sizer, empty);
  const active = new Map(); // index → cell
  const free = [];
  const images = createImageScheduler({maxConcurrent});
  const warmer = createPreviewWarmup({api, enabled: canWarm});
  let all = 0;              // cells created
  let size = 180;
  let g = gridGeometry(800, size, 0);
  let inView = {first: 0, last: -1, firstRow: 0, lastRow: -1};
  let raf = 0;
  let lastTop = 0;
  let lastT = 0;
  let fast = false;
  let settleTimer = 0;
  let draggingIds = null;
  const stats = {maxCells: 0};

  function newCell() {
    all++;
    const img = el("img", {alt: "", draggable: "false", decoding: "async"});
    const kindNote = el("span.lib-cell-note");
    const num = el("span.lib-num");
    const qc = el("span.lib-qc-dot", {hidden: true, dataset: {tip: "In Quick Collection (B)"}});
    const badges = badgesNode();
    const marks = marksNode();
    const cell = el("div.lib-cell", {role: "gridcell", draggable: onDragStart ? "true" : "false"},
      el("div.lib-cell-head", num, qc, badges),
      el("div.lib-cell-img", img, kindNote),
      el("div.lib-cell-foot", marks));
    Object.assign(cell, {_img: img, _note: kindNote, _num: num, _qc: qc, _badges: badges, _marks: marks, _index: -1, _id: null, _src: null, _want: null, _x: -1, _y: -1});
    scroller.append(cell);
    return cell;
  }

  function clearCellImage(cell) {
    images.cancel(cell._img);
    cell._src = null;
    cell._want = null;
    cell.classList.remove("loaded", "noimg");
  }

  function cellPriority(index, v) {
    if (v.last >= v.first && index >= v.first && index <= v.last) {
      return {priority: 0, order: index - v.first};
    }
    const dist = v.last >= v.first
      ? (index > v.last ? (index - v.last) * 2 : (v.first - index) * 2 + 1)
      : index;
    return {priority: 1, order: dist};
  }

  function scheduleCellImage(cell, index, url, a, v) {
    cell._want = url;
    if (!url) {
      images.cancel(cell._img);
      cell._src = null;
      cell.classList.remove("loaded");
      if (a) {
        cell.classList.add("noimg");
        cell._note.textContent ||= a.kind.toUpperCase();
      } else {
        cell.classList.remove("noimg");
      }
      return;
    }
    if (scroller.hidden) return;
    cell.classList.remove("noimg");
    if (images.urlOf(cell._img) !== url) {
      cell.classList.remove("loaded");
    }
    cell._src = url;
    const {priority, order} = cellPriority(index, v);
    images.schedule(cell._img, {
      url,
      priority,
      order,
      onLoad: () => {
        if (cell._want === url) cell.classList.add("loaded");
      },
      onError: () => {
        if (cell._want === url) {
          cell.classList.add("noimg");
          cell._note.textContent ||= "NO PREVIEW";
        }
      },
    });
  }

  function paintCell(cell, index, v = inView) {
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
      clearCellImage(cell);
      cell._asset = undefined;
    }
    const a = source.get(id);
    const url = a ? thumbURL(a) : null;
    if (cell._asset === a && cell._want === url) {
      if (url && !scroller.hidden) {
        // Re-prioritise existing queued/loading cells as the viewport moves.
        scheduleCellImage(cell, index, url, a, v);
      }
      paintSel(cell);
      return;
    }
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
    scheduleCellImage(cell, index, url, a, v);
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
    const drag = id != null && !!draggingIds?.has(id);
    if (cell._drag !== drag) { cell._drag = drag; cell.classList.toggle("is-dragging", drag); }
  }

  function visibleWarmIds(v) {
    const out = [];
    if (v.last < v.first) return out;
    for (let i = v.first; i <= v.last; i++) {
      const id = source.ids[i];
      if (id == null) continue;
      const a = source.get(id);
      if (a && !thumbURL(a)) continue;
      out.push(id);
    }
    return out;
  }

  function update({immediateWarm = false, settled = false} = {}) {
    raf = 0;
    if (scroller.hidden) {
      images.cancelPending();
      warmer.abort();
      return;
    }
    const top = scroller.scrollTop;
    const h = scroller.clientHeight;
    const now = performance.now();
    const dt = now - lastT;
    const dist = Math.abs(top - lastTop);
    const v = dt > 0 ? dist / dt : 0;
    const bigJump = lastT > 0 && h > 0 && dist > Math.max(h * 0.75, 400);
    if (!settled && lastT && ((v > FAST && dt < 200) || bigJump)) {
      fast = true;
      images.setPaused(true);
      warmer.abort();
      clearTimeout(settleTimer);
      settleTimer = setTimeout(() => {
        settleTimer = 0;
        fast = false;
        update({settled: true});
      }, SETTLE_MS);
    }
    lastTop = top;
    lastT = now;
    const r = visibleRange(top, h, g, 2);
    inView = visibleRange(top, h, g, 0);

    images.batch(() => {
      for (const [idx, cell] of active) {
        if (idx < r.first || idx > r.last) {
          active.delete(idx);
          clearCellImage(cell);
          free.push(cell);
        }
      }
      for (let i = r.first; i <= r.last; i++) {
        let cell = active.get(i);
        if (!cell) {
          cell = free.pop() || newCell();
          if (cell.hidden) cell.hidden = false;
          active.set(i, cell);
        }
        paintCell(cell, i, inView);
      }
      for (const cell of free) {
        if (!cell.hidden) {
          cell.hidden = true;
          cell._asset = undefined;
          cell._id = null;
          cell._index = -1;
          clearCellImage(cell);
        }
      }
      // Dispatch optional daemon warm hint before releasing queued <img> tags.
      if (!fast) {
        warmer.hint(visibleWarmIds(inView), {immediate: immediateWarm || settled});
        images.setPaused(false);
      }
    });

    stats.maxCells = Math.max(stats.maxCells, all);
    // Summaries: what is in view first, then two screens either way.
    const near = visibleRange(top, h, g, Math.ceil(h / (g.cellH + g.gap)) * 2 + 2);
    const ids = source.ids;
    const primary = ids.slice(inView.first, inView.last + 1);
    // While flinging, only what is in view: the neighbourhood follows when the scroll settles.
    const secondary = fast ? [] : [...ids.slice(inView.last + 1, near.last + 1), ...ids.slice(near.first, inView.first).reverse()];
    source.want(primary, secondary);
    onRange?.(inView.first, inView.last);
  }

  const schedule = () => { if (!raf) raf = requestAnimationFrame(() => update()); };
  scroller.addEventListener("scroll", schedule, {passive: true});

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
  scroller.addEventListener("dragstart", (e) => {
    if (!onDragStart) return;
    if (e.target.closest("[data-act]")) { e.preventDefault(); return; }
    const cell = e.target.closest(".lib-cell");
    if (!cell || cell._id == null) { e.preventDefault(); return; }
    onDragStart(cell._id, e, cell);
  });
  scroller.addEventListener("dragend", (e) => {
    onDragEnd?.(e);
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
      lastT = 0;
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
    clearTimeout(settleTimer);
    settleTimer = 0;
    fast = false;
    lastT = 0;
    warmer.abort();
    g = gridGeometry(scroller.clientWidth || 800, size, source.count);
    applyGeometry();
    for (const cell of active.values()) { cell._index = -1; cell._key = null; }
    if (center >= 0 && !scroller.hidden) {
      scroller.scrollTop = cellPosition(center, g).y - (scroller.clientHeight - g.cellH) / 2;
    } else if (top) scroller.scrollTop = 0;
    else if (anchorInfo) {
      const idx = source.indexOf(anchorInfo.id);
      scroller.scrollTop = idx >= 0 ? cellPosition(idx, g).y - anchorInfo.offset : anchorInfo.scrollTop;
    }
    empty.hidden = source.count > 0;
    update({immediateWarm: true});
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
    clearTimeout(settleTimer);
    settleTimer = 0;
    fast = false;
    lastT = 0;
    update();
  }

  // Repaint cells in place (marks, badges, summaries that arrived). Synchronous.
  function repaint(ids = null) {
    images.batch(() => {
      for (const cell of active.values()) {
        if (ids && !ids.has(cell._id)) continue;
        paintCell(cell, cell._index, inView);
      }
    });
  }
  function repaintSelection() { for (const cell of active.values()) paintSel(cell); }

  function suspend() {
    clearTimeout(settleTimer);
    settleTimer = 0;
    fast = false;
    images.cancelPending();
    warmer.abort();
  }

  const ro = typeof ResizeObserver === "function" ? new ResizeObserver(() => layout()) : null;
  ro?.observe(scroller);

  return {
    node: scroller,
    get cols() { return g.cols; },
    get rowsPerPage() { return Math.max(1, Math.floor(scroller.clientHeight / (g.cellH + g.gap))); },
    get geometry() { return g; },
    get size() { return size; },
    setSize(px) { size = Math.max(90, Math.min(420, Math.round(px))); layout(); return size; },
    setEmpty(node) { empty.replaceChildren(node); },
    setDragging(ids) { draggingIds = ids && ids.size ? ids : null; repaintSelection(); },
    layout, reset, anchor, scrollToIndex, repaint, repaintSelection, update, suspend,
    invalidateWarm: (ids) => warmer.invalidate(ids),
    onWarmConfigChange: () => { if (!scroller.hidden) warmer.onEnabledChange(); else warmer.abort(); },
    cellFor(id) { for (const c of active.values()) if (c._id === id) return c; return null; },
    stats: () => {
      const is = images.stats();
      const ws = warmer.stats();
      return {
        ...stats,
        loads: is.loads,
        cancelled: is.cancelled,
        completed: is.completed,
        inFlight: is.inFlight,
        queued: is.queued,
        maxInFlight: is.maxInFlight,
        maxConcurrent: is.maxConcurrent,
        preempted: is.preempted,
        staleIgnored: is.staleIgnored,
        warmSent: ws.sent,
        warmAborted: ws.aborted,
        warmUnsupported: ws.unsupported,
        cells: all,
        inDom: scroller.querySelectorAll(".lib-cell").length,
        visible: active.size,
      };
    },
    dispose() {
      ro?.disconnect();
      clearTimeout(settleTimer);
      if (raf) cancelAnimationFrame(raf);
      images.clear();
      warmer.dispose();
      active.clear();
      free.length = 0;
    },
  };
}
