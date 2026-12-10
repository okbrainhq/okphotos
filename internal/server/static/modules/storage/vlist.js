// modules/storage/vlist.js - a virtual list over a cursor-paged endpoint (API.md 1.7): plan items,
// the operations log, the trash. Fixed row height; only the rows in view (plus a margin) are in
// the DOM, recycled while scrolling; pages are fetched in order as the view approaches them, so a
// 50,000-operation group costs as many DOM nodes as a 10-operation one.
//
//   const list = createVirtualList({
//     fetchPage: async (after, limit, signal) => ({items, next}),   // after: null for the first page
//     total: 50000,              // known row count (plan groups), or null (grows as pages arrive)
//     renderRow(row, item, index) {},   // fill a recycled row element; item null = not loaded yet
//     key: (item) => item.id,    // for update()
//   });
//   list.node                    // the scroller, focusable; arrows, PageUp/Down, Home/End scroll
//   list.reset({fetchPage, total, keepScroll})  list.update(key, item)  list.stats()
//
// With `selectable: true` the list keeps an active row: Up/Down move it, Space or Enter calls
// onActivate(item, index), a click too.
import {el} from "../../lib/dom.js";
import {visibleRange} from "./model.js";

export function createVirtualList({fetchPage, total = null, renderRow, key = (x) => x?.id, rowHeight = 30, height = 360, pageSize = 1000,
  label = "List", empty = "Nothing to show.", selectable = false, onActivate = null, onError = null, cls = ""} = {}) {
  const sizer = el("div.st-vlist-sizer");
  const emptyNode = el("div.st-vlist-empty", {hidden: true}, empty);
  const node = el("div.st-vlist", {class: cls || null, tabindex: "0", role: "list", "aria-label": label, dataset: {nativeKeys: "up down pageup pagedown home end space"}}, sizer, emptyNode);
  node.style.height = `${height}px`;
  node.style.setProperty("--row-h", `${rowHeight}px`);

  let items = [];
  let next = null;
  let done = false;
  let known = total;
  let loading = null;
  let gen = 0;
  let error = null;
  let frame = 0;
  let active = -1;
  const pool = []; // row elements
  const byIndex = new Map(); // index -> row
  const metrics = {renders: 0, renderMsMax: 0, renderMsTotal: 0, pages: 0, rowsMax: 0};
  let ctl = null;

  const count = () => (known != null ? known : items.length + (done ? 0 : Math.min(pageSize, 50)));

  async function loadUntil(n) {
    while (!done && items.length < n) {
      if (loading) { await loading; continue; }
      const g = gen;
      ctl = new AbortController();
      loading = (async () => {
        try {
          const page = await fetchPage(items.length ? next : null, pageSize, ctl.signal);
          if (g !== gen) return;
          items.push(...page.items);
          next = page.next;
          metrics.pages++;
          if (!page.next || !page.items.length) {
            done = true;
            if (known != null) known = items.length;
          }
          error = null;
        } catch (err) {
          if (err?.name === "AbortError" || g !== gen) return;
          error = err;
          done = true;
          onError?.(err);
        } finally {
          if (g === gen) loading = null;
        }
      })();
      await loading;
      if (g !== gen) return;
      schedule();
    }
  }

  function rowFor(index) {
    let row = byIndex.get(index);
    if (row) return row;
    row = pool.pop() || makeRow();
    row._index = index;
    byIndex.set(index, row);
    if (!row.isConnected) node.append(row);
    return row;
  }
  function makeRow() {
    const row = el("div.st-vrow", {role: "listitem"});
    row.addEventListener("click", (e) => {
      if (!selectable) return;
      if (e.target.closest("a, button, input")) return;
      setActive(row._index);
      const it = items[row._index];
      if (it) onActivate?.(it, row._index, e);
    });
    return row;
  }

  function paint() {
    frame = 0;
    const t0 = performance.now();
    const n = count();
    sizer.style.height = `${n * rowHeight}px`;
    emptyNode.hidden = !(done && !items.length);
    if (error && !items.length) emptyNode.textContent = error.message || String(error);
    const viewport = node.clientHeight || height;
    const {first, last} = visibleRange(node.scrollTop, viewport, rowHeight, n);
    // Recycle rows that left the window.
    for (const [i, row] of byIndex) {
      if (i < first || i > last) { byIndex.delete(i); row.hidden = true; pool.push(row); }
    }
    for (let i = first; i <= last; i++) {
      const row = rowFor(i);
      row.hidden = false;
      row.style.transform = `translateY(${i * rowHeight}px)`;
      const it = i < items.length ? items[i] : null;
      const stamp = it ? key(it) : `pending:${i}`;
      if (row._stamp !== stamp || row._dirty) {
        row._stamp = stamp;
        row._dirty = false;
        row.classList.toggle("pending", !it);
        renderRow(row, it, i);
      }
      row.classList.toggle("active", i === active);
      row.setAttribute("aria-selected", selectable ? String(i === active) : null);
    }
    const ms = performance.now() - t0;
    metrics.renders++;
    metrics.renderMsTotal += ms;
    metrics.renderMsMax = Math.max(metrics.renderMsMax, ms);
    metrics.rowsMax = Math.max(metrics.rowsMax, byIndex.size);
    if (last >= items.length && !done) loadUntil(Math.min(n, last + 1 + pageSize / 4)).catch(() => {});
  }
  function schedule() { if (!frame) frame = requestAnimationFrame(paint); }

  node.addEventListener("scroll", schedule, {passive: true});
  node.addEventListener("keydown", (e) => {
    if (!selectable) return;
    const n = count();
    let i = null;
    if (e.key === "ArrowDown") i = Math.min(n - 1, active + 1);
    else if (e.key === "ArrowUp") i = Math.max(0, active - 1);
    else if (e.key === "Home") i = 0;
    else if (e.key === "End") i = n - 1;
    else if (e.key === "PageDown") i = Math.min(n - 1, active + Math.floor((node.clientHeight || height) / rowHeight));
    else if (e.key === "PageUp") i = Math.max(0, active - Math.floor((node.clientHeight || height) / rowHeight));
    else if (e.key === " " || e.key === "Enter") {
      if (active >= 0 && items[active]) onActivate?.(items[active], active, e);
      e.preventDefault();
      return;
    }
    if (i === null || i < 0) return;
    e.preventDefault();
    setActive(i);
  });

  function setActive(i) {
    active = i;
    const top = i * rowHeight;
    const viewport = node.clientHeight || height;
    if (top < node.scrollTop) node.scrollTop = top;
    else if (top + rowHeight > node.scrollTop + viewport) node.scrollTop = top + rowHeight - viewport;
    schedule();
  }

  const api = {
    node,
    get items() { return items; },
    get total() { return count(); },
    get active() { return active >= 0 ? items[active] ?? null : null; },
    reset({fetchPage: f = fetchPage, total: t = null, keepScroll = false} = {}) {
      gen++;
      ctl?.abort();
      fetchPage = f;
      items = [];
      next = null;
      done = false;
      known = t;
      loading = null;
      error = null;
      if (!keepScroll) { node.scrollTop = 0; active = -1; }
      for (const row of byIndex.values()) row._dirty = true;
      schedule();
      return loadUntil(Math.min(pageSize, Math.max(1, Math.ceil(((node.scrollTop + (node.clientHeight || height)) / rowHeight) + 8))));
    },
    // Replace one loaded item by key (live updates); repaints its row if shown.
    update(k, item) {
      const i = items.findIndex((x) => key(x) === k);
      if (i < 0) return false;
      items[i] = item;
      const row = byIndex.get(i);
      if (row) { row._dirty = true; schedule(); }
      return true;
    },
    repaint() { for (const row of byIndex.values()) row._dirty = true; schedule(); },
    scrollToIndex(i) { node.scrollTop = i * rowHeight; schedule(); },
    loadAll: () => loadUntil(Infinity),
    stats: () => ({rows: byIndex.size, inDom: node.querySelectorAll(".st-vrow").length, loaded: items.length, total: count(), done, ...metrics}),
    // Paint timings start again (tests measure a pass as best of several under load).
    resetTimings: () => { metrics.renders = 0; metrics.renderMsMax = 0; metrics.renderMsTotal = 0; },
    dispose() { gen++; ctl?.abort(); cancelAnimationFrame(frame); },
  };
  return api;
}
