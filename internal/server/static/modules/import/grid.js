// modules/import/grid.js - the virtualised preview grid of a scan result. The same technique as
// the Library grid (modules/library/grid.js): a sizer as tall as all rows and a pool of
// absolutely positioned cells, recycled as the view scrolls, so 10 or 100,000 scanned files
// keep the same small DOM. Scan thumbnails (GET /img/scan/{scan_id}/{index}) are requested
// only for cells in view once scrolling slows down; a recycled cell drops its `src`, which
// cancels a load still in flight.
//
// `view` is the list of item positions shown (status and folder filters); `active` is a
// position in `view`. Clicks: the check box includes or excludes the file, the rest of the cell
// makes it active.
import {el} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {gridGeometry, visibleRange, cellPosition, itemBadge, KIND_LABELS} from "./model.js";

const FAST = 3;          // px per ms: above this, thumbnails wait
const SETTLE_MS = 90;

export function createGrid({thumbURL, onToggle, onActivate}) {
  const sizer = el("div.imp-grid-sizer");
  const empty = el("div.imp-grid-empty", {hidden: true});
  const node = el("div.imp-grid", {tabindex: "0", role: "grid", "aria-label": "Scanned files", "aria-multiselectable": "true"}, sizer, empty);
  const active = new Map(); // view index → cell
  const free = [];
  let all = 0;
  let size = 168;
  let items = [];
  let view = [];
  let sel = null;
  let cur = 0;               // active view index
  let g = gridGeometry(800, size, 0);
  let raf = 0;
  let lastTop = 0;
  let lastT = 0;
  let fast = false;
  let settleTimer = 0;
  let readOnly = false;
  const stats = {loads: 0, cancelled: 0, maxCells: 0};

  function newCell() {
    all++;
    const img = el("img", {alt: "", draggable: "false", decoding: "async"});
    const note = el("span.imp-cell-note");
    const check = el("span.imp-check", {dataset: {act: "toggle"}}, icon("check"));
    const name = el("span.imp-name");
    const badge = el("span.imp-badge");
    const cell = el("div.imp-cell", {role: "gridcell"},
      el("div.imp-cell-img", img, note),
      el("div.imp-cell-foot", check, name, badge));
    Object.assign(cell, {_img: img, _note: note, _check: check, _name: name, _badge: badge, _vi: -1, _pos: -1, _src: null, _want: null, _key: null});
    node.append(cell);
    return cell;
  }

  function setSrc(cell, url) {
    if (cell._src === url) return;
    if (cell._src && !cell._img.complete) stats.cancelled++;
    cell._src = url;
    cell.classList.remove("loaded", "noimg");
    if (url) { cell._img.src = url; stats.loads++; } else cell._img.removeAttribute("src");
  }

  function paintCell(cell, vi) {
    const pos = view[vi];
    const it = items[pos];
    if (cell._vi !== vi) {
      cell._vi = vi;
      const p = cellPosition(vi, g);
      cell.style.transform = `translate(${p.x}px,${p.y}px)`;
    }
    if (cell._pos !== pos) {
      cell._pos = pos;
      cell.dataset.pos = String(pos);
      setSrc(cell, null);
      cell._key = null;
    }
    const b = itemBadge(it);
    const key = `${it.rel}|${it.status}|${it.dest_name}`;
    if (cell._key !== key) {
      cell._key = key;
      cell.dataset.status = b.key;
      cell.dataset.rel = it.rel;
      cell._name.textContent = it.status === "collision" || (it.dest_name && it.dest_name !== it.name) ? `${it.name} → ${it.dest_name}` : it.name;
      cell._badge.textContent = b.text;
      cell._badge.dataset.tone = b.tone;
      cell._badge.hidden = !b.text;
      cell.dataset.tip = `${it.rel}\n${b.tip}`;
      cell.classList.toggle("unimportable", !it.import);
    }
    const url = it.preview && thumbURL ? thumbURL(it) : null;
    cell._want = url;
    const noteText = url ? "" : KIND_LABELS[it.kind] || it.kind.toUpperCase();
    if (cell._noteText !== noteText) { cell._noteText = noteText; cell._note.textContent = noteText; }
    if (!url) { setSrc(cell, null); cell.classList.add("noimg"); }
    else if (!fast) setSrc(cell, url);
    paintSel(cell);
  }

  function paintSel(cell) {
    const pos = cell._pos;
    const inc = sel ? sel.included(pos) : false;
    if (cell._inc !== inc) {
      cell._inc = inc;
      cell.classList.toggle("included", inc);
      cell.setAttribute("aria-selected", String(inc));
    }
    const act = cell._vi === cur;
    if (cell._act !== act) { cell._act = act; cell.classList.toggle("active", act); }
  }

  function update() {
    raf = 0;
    const top = node.scrollTop;
    const h = node.clientHeight;
    const now = performance.now();
    const dt = now - lastT;
    const v = dt > 0 ? Math.abs(top - lastTop) / dt : 0;
    if (lastT && v > FAST && dt < 200) {
      fast = true;
      clearTimeout(settleTimer);
      settleTimer = setTimeout(() => { fast = false; flush(); schedule(); }, SETTLE_MS);
    }
    lastTop = top;
    lastT = now;
    const r = visibleRange(top, h, g, 2);
    for (const [vi, cell] of active) if (vi < r.first || vi > r.last) { active.delete(vi); free.push(cell); }
    for (let vi = r.first; vi <= r.last; vi++) {
      let cell = active.get(vi);
      if (!cell) {
        cell = free.pop() || newCell();
        if (cell.hidden) cell.hidden = false;
        active.set(vi, cell);
      }
      paintCell(cell, vi);
    }
    for (const cell of free) if (!cell.hidden) { cell.hidden = true; setSrc(cell, null); cell._vi = -1; cell._pos = -1; }
    stats.maxCells = Math.max(stats.maxCells, all);
  }

  function flush() { for (const cell of active.values()) if (cell._want && cell._src !== cell._want) setSrc(cell, cell._want); }
  const schedule = () => { if (!raf) raf = requestAnimationFrame(update); };

  node.addEventListener("scroll", schedule, {passive: true});
  node.addEventListener("load", (e) => { const c = e.target.closest?.(".imp-cell"); if (c && e.target === c._img) c.classList.add("loaded"); }, true);
  node.addEventListener("error", (e) => { const c = e.target.closest?.(".imp-cell"); if (c && e.target === c._img && c._src) { c.classList.add("noimg"); c._note.textContent ||= "NO PREVIEW"; } }, true);
  node.addEventListener("click", (e) => {
    const cell = e.target.closest(".imp-cell");
    if (!cell || cell._vi < 0) return;
    setActive(cell._vi, {reveal: false});
    onActivate?.(cell._pos);
    if (!readOnly && (e.target.closest("[data-act=toggle]") || e.detail === 2)) onToggle?.(cell._pos, {folder: e.shiftKey});
  });

  function relayout({keep = true} = {}) {
    const width = node.clientWidth || 800;
    const prevCols = g.cols;
    g = gridGeometry(width, size, view.length);
    sizer.style.height = `${g.height}px`;
    node.setAttribute("aria-rowcount", String(g.rows));
    node.style.setProperty("--cell-w", `${g.cellW}px`);
    node.style.setProperty("--cell-h", `${g.cellH}px`);
    for (const cell of active.values()) cell._vi = -1;
    if (keep && prevCols !== g.cols) reveal(cur);
    empty.hidden = view.length > 0;
    update();
  }

  function reveal(vi, {center = false} = {}) {
    if (vi < 0 || vi >= view.length) return;
    const p = cellPosition(vi, g);
    const h = node.clientHeight;
    if (center) node.scrollTop = p.y - (h - g.cellH) / 2;
    else if (p.y < node.scrollTop + g.pad) node.scrollTop = p.y - g.pad;
    else if (p.y + g.cellH > node.scrollTop + h - g.pad) node.scrollTop = p.y + g.cellH - h + g.pad;
  }

  function setActive(vi, {reveal: doReveal = true} = {}) {
    if (!view.length) { cur = 0; return; }
    cur = Math.max(0, Math.min(view.length - 1, vi));
    if (doReveal) reveal(cur);
    if (raf) { cancelAnimationFrame(raf); raf = 0; }
    update();
    for (const cell of active.values()) paintSel(cell);
    const it = items[view[cur]];
    node.setAttribute("aria-label", it ? `Scanned files, ${cur + 1} of ${view.length}: ${it.rel}` : "Scanned files");
  }

  const ro = new ResizeObserver(() => relayout());
  ro.observe(node);

  return {
    node,
    // New data: items (the scan's files), view (positions shown), the selection. keepActive: a
    // position to keep active if it is still in view.
    setData(nextItems, nextView, nextSel, {keepPos = null, top = false} = {}) {
      items = nextItems;
      view = nextView;
      sel = nextSel;
      for (const cell of active.values()) { cell._pos = -1; cell._key = null; }
      if (top) node.scrollTop = 0;
      const k = keepPos != null ? view.indexOf(keepPos) : -1;
      if (k < 0 && keepPos != null) { cur = 0; node.scrollTop = 0; } // the active file left the view
      else cur = k >= 0 ? k : Math.min(cur, Math.max(0, view.length - 1));
      relayout({keep: false});
      if (k >= 0) reveal(cur);
    },
    // Items were appended (scan running): only the geometry and the cells in view change.
    grow(nextItems, nextView) {
      items = nextItems;
      view = nextView;
      relayout({keep: false});
    },
    setEmpty(content) { empty.replaceChildren(content); },
    setReadOnly(on) { readOnly = on; node.classList.toggle("read-only", on); },
    repaint() { for (const cell of active.values()) paintSel(cell); },
    move(delta) { setActive(cur + delta); },
    moveTo(vi) { setActive(vi); },
    get cols() { return g.cols; },
    get rowsPerPage() { return Math.max(1, Math.floor(node.clientHeight / (g.cellH + g.gap))); },
    get activeIndex() { return cur; },
    get activePos() { return view.length ? view[cur] : null; },
    get count() { return view.length; },
    get geometry() { return g; },
    setSize(px) { size = Math.max(110, Math.min(360, Math.round(px))); relayout(); return size; },
    cellFor(pos) { for (const c of active.values()) if (c._pos === pos) return c; return null; },
    stats: () => ({...stats, cells: all, inDom: node.querySelectorAll(".imp-cell").length, visible: active.size}),
    dispose() { ro.disconnect(); clearTimeout(settleTimer); if (raf) cancelAnimationFrame(raf); },
  };
}
