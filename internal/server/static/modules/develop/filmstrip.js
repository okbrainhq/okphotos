// modules/develop/filmstrip.js - the strip of photos under the canvas: the Library selection the
// route carries (ids=…), or the photos of the route's filter or folder (see develop.js). Click a
// photo to develop it; Ctrl/Cmd+click toggles and Shift+click selects a range while keeping the
// first-selected photo as the active sync source; Left/Right step through the strip.
import {el, setText} from "../../lib/dom.js";
import {setTip, iconButton, closeContextMenu} from "../../lib/components.js";
import {
  createImageScheduler,
  createPreviewWarmup,
  stripPriorityIndices,
  STRIP_IMAGE_CONCURRENCY,
} from "../../lib/img-scheduler.js";

const validId = (n) => Number.isSafeInteger(n) && n > 0;
const uniqueIds = (arr) => [...new Set((arr || []).filter(validId))];
const DEV_CELL_PITCH = 92; // 88 px cell + 4 px gap (develop.css)
const DEV_LIST_PAD = 8;
const DEV_OVERSCAN = 3;
const DEV_FAST = 2.5;
const DEV_SETTLE_MS = 90;
const STRIP_BATCH = 200;
const STRIP_BATCH_CONCURRENT = 2;
const STRIP_CACHE_MAX = 20000;

// Pure Lightroom-like multi-selection state for the Develop filmstrip (unit-tested under Node).
// Selection lives independently of the rendered window / available strip list:
//   - active is the primary ("most selected") photo open in Develop and the source for Sync;
//   - anchor is where Shift+click ranges start;
//   - ids keeps the selected asset ids in selection order so deselecting active promotes the next.
export function createStripSelection() {
  let ids = [];
  let idSet = new Set();
  let active = null;
  let anchor = null;
  let scope = null;
  let order = [];
  let orderPos = null;

  const setIds = (next) => {
    ids = next;
    idSet = new Set(next);
  };
  const indexInOrder = (list, id) => {
    if (list === order) {
      if (!orderPos) {
        orderPos = new Map();
        for (let i = 0; i < order.length; i++) orderPos.set(order[i], i);
      }
      const p = orderPos.get(id);
      return p === undefined ? -1 : p;
    }
    return list.indexOf(id);
  };
  const others = (sourceId = active) => ids.filter((id) => id !== sourceId);
  const snapshot = (prevActive = active, prevIds = ids) => ({
    active,
    anchor,
    ids: ids.slice(),
    others: others(),
    activeChanged: active !== prevActive,
    changed: active !== prevActive || prevIds.length !== ids.length || prevIds.some((x, i) => x !== ids[i]),
  });

  return {
    get active() { return active; },
    get anchor() { return anchor; },
    get scope() { return scope; },
    get order() { return order.slice(); },
    get ids() { return ids.slice(); },
    get size() { return ids.length; },
    has(id) { return idSet.has(id); },
    others,
    // Updates the available strip order without altering the user's current selection.
    setOrder(next) {
      order = uniqueIds(next);
      orderPos = null;
    },
    // Guarantees the opened photo is represented while async scope metadata is still loading.
    ensureActive(id) {
      if (!validId(id)) return snapshot();
      const prevActive = active;
      const prevIds = ids.slice();
      if (idSet.has(id)) {
        active = id;
        if (anchor == null || !idSet.has(anchor)) anchor = id;
      } else {
        setIds([id]);
        active = id;
        anchor = id;
      }
      return snapshot(prevActive, prevIds);
    },
    // Reconciles selection when a route activates `currentId` under `nextScope`.
    // A new scope with Library `routeIds` preserves the Library selection sync workflow;
    // a new folder/filter scope starts as a single selection on `currentId`.
    syncRoute(currentId, {scope: nextScope = null, routeIds = []} = {}) {
      const prevActive = active;
      const prevIds = ids.slice();
      const cur = validId(currentId) ? currentId : null;
      const seeded = uniqueIds(routeIds);
      if (nextScope !== scope) {
        scope = nextScope;
        if (seeded.length) {
          setIds(cur != null && !seeded.includes(cur) ? [cur, ...seeded] : seeded);
          active = cur ?? ids[0] ?? null;
          anchor = active;
        } else {
          setIds(cur != null ? [cur] : []);
          active = cur;
          anchor = cur;
        }
      } else if (cur == null) {
        setIds([]);
        active = null;
        anchor = null;
      } else if (idSet.has(cur)) {
        active = cur;
        if (anchor == null || !idSet.has(anchor)) anchor = cur;
      } else {
        setIds([cur]);
        active = cur;
        anchor = cur;
      }
      return snapshot(prevActive, prevIds);
    },
    // Selects every photo in the strip, keeping the current active photo as the primary source.
    selectAll(orderOverride = null) {
      const prevActive = active;
      const prevIds = ids.slice();
      const list = Array.isArray(orderOverride) && orderOverride.length ? uniqueIds(orderOverride) : order;
      if (!list.length) return snapshot(prevActive, prevIds);
      setIds(list.slice());
      if (active == null || !idSet.has(active)) active = ids[0] ?? null;
      anchor = active;
      return snapshot(prevActive, prevIds);
    },
    // Applies a filmstrip thumbnail click (plain, Ctrl/Cmd toggle, or Shift range).
    click(id, {shift = false, mod = false} = {}, orderOverride = null) {
      const prevActive = active;
      const prevIds = ids.slice();
      if (!validId(id)) return snapshot(prevActive, prevIds);
      const list = Array.isArray(orderOverride) && orderOverride.length ? uniqueIds(orderOverride) : order;

      if (shift) {
        const aId = anchor != null && indexInOrder(list, anchor) >= 0 ? anchor : active != null && indexInOrder(list, active) >= 0 ? active : id;
        const ai = indexInOrder(list, aId);
        const bi = indexInOrder(list, id);
        if (ai >= 0 && bi >= 0) {
          const [lo, hi] = ai <= bi ? [ai, bi] : [bi, ai];
          const range = list.slice(lo, hi + 1);
          if (mod) {
            const next = ids.slice();
            const seen = new Set(next);
            for (const x of range) if (!seen.has(x)) { seen.add(x); next.push(x); }
            setIds(next);
            if (active == null || !idSet.has(active)) active = aId;
          } else {
            setIds(range);
            if (active == null || !idSet.has(active)) active = aId;
          }
          anchor = aId;
          return snapshot(prevActive, prevIds);
        }
        if (mod) {
          if (!idSet.has(id)) setIds([...ids, id]);
          if (active == null) active = id;
          anchor = id;
          return snapshot(prevActive, prevIds);
        }
        setIds([id]);
        active = id;
        anchor = id;
        return snapshot(prevActive, prevIds);
      }

      if (mod) {
        if (idSet.has(id)) {
          if (ids.length <= 1) {
            active = id;
            anchor = id;
            return snapshot(prevActive, prevIds);
          }
          setIds(ids.filter((x) => x !== id));
          if (id === active) {
            active = ids[0];
            anchor = active;
          } else if (anchor === id) {
            anchor = active;
          }
        } else {
          setIds([...ids, id]);
          if (active == null) active = id;
          anchor = id;
        }
        return snapshot(prevActive, prevIds);
      }

      setIds([id]);
      active = id;
      anchor = id;
      return snapshot(prevActive, prevIds);
    },
    // Stepping via arrows/prev/next keeps an existing multi-selection when stepping within it,
    // and switches to a single selection when stepping onto an unselected photo.
    stepTo(id) {
      const prevActive = active;
      const prevIds = ids.slice();
      if (!validId(id)) return snapshot(prevActive, prevIds);
      if (idSet.has(id)) {
        active = id;
        if (anchor == null || !idSet.has(anchor)) anchor = id;
      } else {
        setIds([id]);
        active = id;
        anchor = id;
      }
      return snapshot(prevActive, prevIds);
    },
    clear() {
      setIds([]);
      active = null;
      anchor = null;
      scope = null;
      order = [];
      orderPos = null;
    },
  };
}

export function buildFilmstrip({
  thumbURL, onSelect, onStep, onContext,
  api = null,
  canWarm = () => false,
  maxConcurrent = STRIP_IMAGE_CONCURRENCY,
}) {
  const sizer = el("div.filmstrip-sizer");
  const list = el("div.filmstrip-list", {role: "listbox", "aria-label": "Photos", "aria-multiselectable": "true", tabindex: "-1"}, sizer);
  const count = el("span.filmstrip-count.muted");
  const selCount = el("span.filmstrip-selected", {hidden: true});
  const prev = iconButton("chevron-left", "Previous photo", () => onStep(-1), {keys: "←", cls: "small filmstrip-prev"});
  const next = iconButton("chevron", "Next photo", () => onStep(1), {keys: "→", cls: "small filmstrip-next"});
  const node = el("div.filmstrip", el("div.filmstrip-bar", prev, count, next, selCount), list);
  const images = createImageScheduler({maxConcurrent});
  const warmer = createPreviewWarmup({api, enabled: canWarm});

  // Virtualized full-order state + bounded LRU summary cache fetched on demand.
  let order = [];
  let posMap = null;
  let current = null;
  let selected = new Set();
  let offset = 0;  // legacy window offset (0 in virtualized mode)
  let total = 0;
  let ctrlHandled = null;
  let raf = 0;
  let lastLeft = 0;
  let lastT = 0;
  let fast = false;
  let settleTimer = 0;
  let disposed = false;

  const activeCells = new Map(); // order index -> button.filmstrip-cell
  const freeCells = [];
  const cache = new Map();       // asset id -> summary
  const inflight = new Set();    // asset ids currently being fetched via /api/assets/batch
  let wanted = [];
  let batchRunning = 0;
  let batchCtl = new AbortController();
  let batchEpoch = 0;

  function indexOfId(id) {
    if (id == null) return -1;
    if (!posMap) {
      posMap = new Map();
      for (let i = 0; i < order.length; i++) posMap.set(order[i], i);
    }
    const idx = posMap.get(id);
    return idx === undefined ? -1 : idx;
  }

  function putCache(a) {
    if (!a || !validId(a.id)) return;
    cache.delete(a.id);
    cache.set(a.id, a);
    if (cache.size > STRIP_CACHE_MAX) {
      let drop = cache.size - Math.floor(STRIP_CACHE_MAX * 0.85);
      for (const k of cache.keys()) { if (drop-- <= 0) break; cache.delete(k); }
    }
  }

  function resetBatches() {
    batchEpoch++;
    batchCtl.abort();
    batchCtl = new AbortController();
    wanted = [];
    inflight.clear();
  }

  function wantSummaries(primary, secondary = []) {
    if (!api || disposed) return;
    const out = [];
    const seen = new Set();
    for (const group of [primary, secondary]) {
      for (const id of group) {
        if (!validId(id) || seen.has(id) || cache.has(id) || inflight.has(id)) continue;
        seen.add(id);
        out.push(id);
        if (out.length >= 600) break;
      }
    }
    wanted = out;
    pumpBatches();
  }

  function pumpBatches() {
    if (!api || disposed) return;
    while (batchRunning < STRIP_BATCH_CONCURRENT && wanted.length) {
      const chunk = [];
      while (chunk.length < STRIP_BATCH && wanted.length) {
        const id = wanted.shift();
        if (!cache.has(id) && !inflight.has(id)) chunk.push(id);
      }
      if (!chunk.length) break;
      fetchSummaryBatch(chunk);
    }
  }

  async function fetchSummaryBatch(ids) {
    batchRunning++;
    for (const id of ids) inflight.add(id);
    const epoch = batchEpoch;
    const signal = batchCtl.signal;
    let changed = false;
    try {
      const res = await api.post("/api/assets/batch", {ids}, {quiet: true, signal});
      if (disposed || epoch !== batchEpoch) return;
      for (const a of res?.items || []) {
        putCache(a);
        changed = true;
      }
    } catch {
      /* aborted or offline: visible cells stay placeholder until next scroll/reload */
    } finally {
      for (const id of ids) inflight.delete(id);
      batchRunning--;
    }
    if (disposed || epoch !== batchEpoch) return;
    if (changed) scheduleVisible();
    pumpBatches();
  }

  function newCell() {
    const img = el("img", {alt: "", decoding: "async", draggable: "false"});
    const vc = el("span.filmstrip-vc", {hidden: true}, "VC");
    const cell = el("button.filmstrip-cell", {type: "button", role: "option"}, img, vc);
    cell._img = img;
    cell._vc = vc;
    cell._want = null;
    cell._index = -1;
    cell._id = null;
    cell._summary = null;
    cell.addEventListener("mousedown", (e) => {
      if (e.shiftKey) e.preventDefault();
    });
    cell.addEventListener("click", (e) => {
      const id = cell._id;
      if (!validId(id)) return;
      if (ctrlHandled === id) { ctrlHandled = null; return; }
      ctrlHandled = null;
      onSelect(id, {shift: e.shiftKey, mod: Boolean(e.ctrlKey || e.metaKey)});
    });
    list.append(cell);
    return cell;
  }

  function clearCellImage(cell) {
    images.cancel(cell._img);
    cell._want = null;
    cell._img.hidden = false;
    cell.classList.remove("noimg");
  }

  function paintCellSelection(cell) {
    const id = cell._id;
    const eff = selected.size ? selected : current != null ? new Set([current]) : new Set();
    const isActive = id === current;
    const isSel = isActive || eff.has(id);
    cell.setAttribute("aria-selected", String(isSel));
    if (isActive) cell.setAttribute("aria-current", "true");
    else cell.removeAttribute("aria-current");
    cell.classList.toggle("selected", isSel);
    cell.classList.toggle("active", isActive);
    cell.dataset.role = isActive ? "source" : isSel ? "selected" : "";
  }

  function paintCellMeta(cell, i, id) {
    if (cell._index !== i) {
      cell._index = i;
      cell.style.transform = `translateX(${DEV_LIST_PAD + i * DEV_CELL_PITCH}px)`;
    }
    if (cell._id !== id) {
      cell._id = id;
      cell._summary = null;
      cell.dataset.id = String(id);
      clearCellImage(cell);
    }
    const a = cache.get(id) || null;
    if (cell._summary !== a) {
      cell._summary = a;
      const isVC = !!a?.copy_of;
      cell._vc.hidden = !isVC;
      cell.dataset.kind = String(a?.kind || "").toUpperCase();
      cell.classList.toggle("no-develop", !!(a?.develop && !a.develop.ok));
      cell.classList.toggle("is-vcopy", isVC);
      if (a) {
        setTip(cell, `${a.name}${isVC ? ` · virtual copy (${a.copy_name || "Copy"})` : ""}${a.develop && !a.develop.ok ? ` · cannot be developed (${a.develop.reason})` : ""}`);
      } else {
        setTip(cell, "");
      }
    }
    paintCellSelection(cell);
  }

  function updateSizer() {
    const n = order.length;
    sizer.style.width = n ? `${n * DEV_CELL_PITCH - 4 + DEV_LIST_PAD * 2}px` : "0px";
  }

  function scrollIndexIntoView(i) {
    if (i < 0 || i >= order.length) return;
    const x = DEV_LIST_PAD + i * DEV_CELL_PITCH;
    const w = list.clientWidth || 800;
    if (x < list.scrollLeft) {
      list.scrollLeft = Math.max(0, x - DEV_LIST_PAD);
    } else if (x + DEV_CELL_PITCH > list.scrollLeft + w) {
      list.scrollLeft = Math.max(0, x + DEV_CELL_PITCH - w + DEV_LIST_PAD);
    }
  }

  node.addEventListener("contextmenu", (e) => {
    e.preventDefault();
    const cell = e.target.closest(".filmstrip-cell");
    if (!cell || cell.hidden) { closeContextMenu(); return; }
    const id = Number(cell.dataset.id);
    if (!validId(id)) { closeContextMenu(); return; }
    // On macOS, Control+left-click fires contextmenu instead of click: keep multi-select toggle.
    if (e.ctrlKey && e.button === 0) {
      ctrlHandled = id;
      setTimeout(() => { if (ctrlHandled === id) ctrlHandled = null; }, 0);
      onSelect(id, {shift: e.shiftKey, mod: true});
      return;
    }
    onContext?.(id, e);
  });

  list.addEventListener("wheel", (e) => {
    if (Math.abs(e.deltaY) > Math.abs(e.deltaX)) {
      list.scrollLeft += e.deltaY;
      e.preventDefault();
    }
  }, {passive: false});

  function scheduleVisible({immediateWarm = false, settled = false} = {}) {
    raf = 0;
    if (node.hidden || !order.length) {
      images.cancelPending();
      warmer.abort();
      return;
    }
    const left = list.scrollLeft || 0;
    const w = list.clientWidth || 800;
    const n = order.length;
    const now = performance.now();
    const dt = now - lastT;
    const dist = Math.abs(left - lastLeft);
    const v = dt > 0 ? dist / dt : 0;
    const bigJump = lastT > 0 && w > 0 && dist > Math.max(w * 0.75, 400);
    if (!settled && lastT && ((v > DEV_FAST && dt < 200) || bigJump)) {
      fast = true;
      images.setPaused(true);
      warmer.abort();
      clearTimeout(settleTimer);
      settleTimer = setTimeout(() => {
        settleTimer = 0;
        fast = false;
        scheduleVisible({settled: true});
      }, DEV_SETTLE_MS);
    }
    lastLeft = left;
    lastT = now;

    const inViewFirst = Math.max(0, Math.floor((left - DEV_LIST_PAD) / DEV_CELL_PITCH));
    const inViewLast = Math.min(n - 1, Math.floor((left + w - DEV_LIST_PAD) / DEV_CELL_PITCH));
    const first = Math.max(0, inViewFirst - DEV_OVERSCAN);
    const last = Math.min(n - 1, inViewLast + DEV_OVERSCAN);

    const curIdx = indexOfId(current);
    const orderedVis = stripPriorityIndices(inViewFirst, inViewLast, curIdx);
    const visOrder = new Map();
    const visibleIds = [];
    for (let k = 0; k < orderedVis.length; k++) {
      const idx = orderedVis[k];
      visOrder.set(idx, k);
      const id = order[idx];
      if (id == null) continue;
      const a = cache.get(id);
      if (a && !thumbURL(a)) continue;
      visibleIds.push(id);
    }

    images.batch(() => {
      for (const [i, cell] of activeCells) {
        if (i < first || i > last) {
          activeCells.delete(i);
          clearCellImage(cell);
          freeCells.push(cell);
        }
      }
      for (let i = first; i <= last; i++) {
        let cell = activeCells.get(i);
        if (!cell) {
          cell = freeCells.pop() || newCell();
          cell.hidden = false;
          activeCells.set(i, cell);
        }
        const id = order[i];
        paintCellMeta(cell, i, id);
        const a = cache.get(id);
        if (!a) {
          clearCellImage(cell);
          continue;
        }
        const url = thumbURL(a);
        cell._want = url || null;
        if (!url) {
          images.cancel(cell._img);
          cell._img.hidden = true;
          cell.classList.add("noimg");
          continue;
        }
        const vis = visOrder.get(i);
        const priority = vis !== undefined ? 0 : 1;
        const priOrder = vis !== undefined
          ? vis
          : (i > inViewLast ? (i - inViewLast) * 2 : (inViewFirst - i) * 2 + 1);
        images.schedule(cell._img, {
          url,
          priority,
          order: priOrder,
          onLoad: () => {
            if (cell._want === url) {
              cell._img.hidden = false;
              cell.classList.remove("noimg");
            }
          },
          onError: () => {
            if (cell._want === url) {
              cell._img.hidden = true;
              cell.classList.add("noimg");
            }
          },
        });
      }
      for (const cell of freeCells) {
        if (!cell.hidden) {
          cell.hidden = true;
          cell._index = -1;
          cell._id = null;
          cell._summary = null;
          cell.removeAttribute("data-id");
          clearCellImage(cell);
        }
      }
      if (!fast) {
        warmer.hint(visibleIds, {immediate: immediateWarm || settled});
        images.setPaused(false);
      }
    });

    if (last >= first) {
      const primary = order.slice(inViewFirst, inViewLast + 1);
      const secondary = fast ? [] : [
        ...order.slice(inViewLast + 1, Math.min(n, last + 40)),
        ...order.slice(Math.max(0, first - 40), inViewFirst).reverse(),
      ];
      wantSummaries(primary, secondary);
    }
  }

  const schedule = () => { if (!raf) raf = requestAnimationFrame(() => scheduleVisible()); };
  list.addEventListener("scroll", schedule, {passive: true});
  const ro = typeof ResizeObserver === "function" ? new ResizeObserver(() => { if (!node.hidden) schedule(); }) : null;
  ro?.observe(list);

  function paintBar() {
    const eff = selected.size ? selected : current != null ? new Set([current]) : new Set();
    const multi = eff.size > 1;
    node.classList.toggle("has-multi", multi);
    node.dataset.selectedCount = String(eff.size);
    const i = indexOfId(current);
    const n = Math.max(total, order.length);
    setText(count, n ? `${i >= 0 ? (offset + i + 1).toLocaleString("en-US") : "–"} of ${n.toLocaleString("en-US")}` : "");
    setText(selCount, multi ? `${eff.size.toLocaleString("en-US")} selected` : "");
    selCount.hidden = !multi;
    prev.disabled = i <= 0;
    next.disabled = i < 0 || i >= order.length - 1;
  }

  function paintCurrent({scroll = true} = {}) {
    paintBar();
    if (scroll) {
      const i = indexOfId(current);
      if (i >= 0) scrollIndexIntoView(i);
    }
    for (const cell of activeCells.values()) paintCellSelection(cell);
  }

  function clearCells() {
    for (const cell of activeCells.values()) {
      clearCellImage(cell);
      cell.remove();
    }
    for (const cell of freeCells) {
      clearCellImage(cell);
      cell.remove();
    }
    activeCells.clear();
    freeCells.length = 0;
  }

  function installOrder(nextOrder, currentId, {windowOffset = 0, windowTotal = null} = {}) {
    clearTimeout(settleTimer);
    settleTimer = 0;
    fast = false;
    lastT = 0;
    if (raf) { cancelAnimationFrame(raf); raf = 0; }
    images.clear();
    warmer.abort();
    resetBatches();
    clearCells();
    if (!sizer.isConnected) list.prepend(sizer);
    order = uniqueIds(nextOrder);
    posMap = null;
    offset = windowOffset;
    total = windowTotal ?? order.length;
    current = currentId;
    node.hidden = order.length <= 1;
    updateSizer();
    paintBar();
    const i = indexOfId(current);
    if (i >= 0) scrollIndexIntoView(i);
    else list.scrollLeft = 0;
    scheduleVisible({immediateWarm: true});
  }

  return {
    node,
    // Virtualized full-order entry point: shows all items in `ids` with bounded DOM & on-demand metadata.
    setOrder(ids, currentId) {
      installOrder(ids, currentId, {windowOffset: 0, windowTotal: (ids || []).length});
    },
    // Legacy/direct entry point with already-fetched summaries (also used to clear with []).
    set(arr, currentId, window = null) {
      const listArr = arr || [];
      for (const a of listArr) putCache(a);
      installOrder(listArr.map((a) => a.id), currentId, {
        windowOffset: window?.offset ?? 0,
        windowTotal: window?.total ?? listArr.length,
      });
    },
    setCurrent(id) {
      const changed = id !== current;
      current = id;
      paintCurrent({scroll: changed});
      if (changed && !node.hidden) {
        clearTimeout(settleTimer);
        settleTimer = 0;
        fast = false;
        lastT = 0;
        scheduleVisible();
      }
    },
    setSelection(ids, currentId = current) {
      const changed = currentId !== current;
      selected = new Set(uniqueIds(ids));
      current = currentId;
      paintCurrent({scroll: changed});
      if (changed && !node.hidden) {
        clearTimeout(settleTimer);
        settleTimer = 0;
        fast = false;
        lastT = 0;
        scheduleVisible();
      }
    },
    reveal(id) {
      const i = indexOfId(id);
      if (i < 0) return false;
      scrollIndexIntoView(i);
      clearTimeout(settleTimer);
      settleTimer = 0;
      fast = false;
      lastT = 0;
      scheduleVisible({settled: true});
      return true;
    },
    // Replace one item (a new edit_rev gives a new thumbnail URL).
    update(asset) {
      if (!asset || !validId(asset.id)) return;
      const prevAsset = cache.get(asset.id);
      if (prevAsset) putCache({...prevAsset, ...asset});
      warmer.invalidate([asset.id]);
      const i = indexOfId(asset.id);
      const cell = i >= 0 ? activeCells.get(i) : null;
      const curAsset = cache.get(asset.id);
      const url = curAsset ? thumbURL(curAsset) : null;
      if (cell && url !== cell._want) {
        images.cancel(cell._img);
        cell._want = null;
        cell._summary = null;
        scheduleVisible();
      }
    },
    get(id) { return cache.get(id) || null; },
    hasId(id) { return indexOfId(id) >= 0; },
    invalidateWarm: (ids) => warmer.invalidate(ids),
    onWarmConfigChange: () => { if (!node.hidden) warmer.onEnabledChange(); else warmer.abort(); },
    neighbour(step) {
      const i = indexOfId(current);
      if (i < 0) return null;
      const id = order[i + step];
      if (id == null) return null;
      return cache.get(id) || {id};
    },
    get order() { return order.slice(); },
    get items() {
      const out = [];
      for (const id of order) {
        const a = cache.get(id);
        if (a) out.push(a);
      }
      return out;
    },
    // In virtualized mode every id in order is reachable without reloading a window.
    nearEdge(id) {
      return indexOfId(id) < 0;
    },
    stats: () => {
      const is = images.stats();
      const ws = warmer.stats();
      return {
        items: order.length,
        cells: activeCells.size + freeCells.length,
        loads: is.loads,
        cancelled: is.cancelled,
        completed: is.completed,
        inFlight: is.inFlight,
        queued: is.queued,
        maxInFlight: is.maxInFlight,
        maxConcurrent: is.maxConcurrent,
        warmSent: ws.sent,
        warmAborted: ws.aborted,
        warmUnsupported: ws.unsupported,
      };
    },
    dispose() {
      disposed = true;
      ro?.disconnect();
      clearTimeout(settleTimer);
      if (raf) cancelAnimationFrame(raf);
      resetBatches();
      images.clear();
      warmer.dispose();
      clearCells();
      cache.clear();
      order = [];
      posMap = null;
    },
  };
}

// Retain the order, not thousands of DOM nodes. The same list drives the
// virtualized strip and speculation, so scrolling past 96 photos never drops items.
export function createStripLoader(api, strip, {onOrder = null} = {}) {
  let order = [], scope = null, paintedScope = null;
  let ctl, timer, ready = false, upcoming = null, warmed = [], warmedAt = 0;

  function cancel() {
    clearTimeout(timer);
    ctl?.abort();
    ready = false;
    upcoming = null;
  }

  // Both conditions are required, regardless of which finishes first: the
  // current render has painted and the strip for this route is installed.
  function schedule() {
    if (!ready || !upcoming) return;
    if (performance.now() - warmedAt > 30000) warmed = [];
    const ids = upcoming.filter((id) => !warmed.includes(id));
    const next = upcoming;
    upcoming = null;
    if (!ids.length) return;
    const {signal} = ctl;
    timer = setTimeout(async () => {
      try {
        await api.raw("POST", "/api/develop/prefetch", {asset_ids: ids}, {quiet: true, signal});
        if (!signal.aborted) { warmed = next; warmedAt = performance.now(); }
      } catch { /* speculative, including older daemons */ }
    }, 100);
  }

  async function load(id, ids, filter) {
    // A filter-only route change does not invalidate the current canvas.
    clearTimeout(timer);
    ctl?.abort();
    upcoming = null;
    ctl = new AbortController();
    const opts = {quiet: true, signal: ctl.signal};
    const key = JSON.stringify(ids.length ? ids : filter);
    try {
      if (paintedScope !== key) {
        paintedScope = null;
        strip.set([], id);
      }
      if (scope !== key) {
        const all = ids.length ? ids : filter ? (await api.get(`/api/assets/ids${api.query(filter)}`, opts)).ids : [];
        if (opts.signal.aborted) return;
        scope = key;
        order = all;
        warmed = [];
        onOrder?.(order);
      }
      const at = order.indexOf(id);
      if (typeof strip.setOrder === "function") {
        if (paintedScope === key) {
          strip.setCurrent(id);
        } else {
          strip.setOrder(order, id);
          paintedScope = key;
        }
      } else if (paintedScope === key && !strip.nearEdge(id)) {
        strip.setCurrent(id);
      } else {
        const offset = Math.max(0, at - 48);
        const window = order.slice(offset, offset + 96);
        if (!window.length) return;
        const {items} = await api.post("/api/assets/batch", {ids: window}, opts);
        if (opts.signal.aborted) return;
        const byId = new Map(items.map((a) => [a.id, a]));
        strip.set(window.map((n) => byId.get(n)).filter(Boolean), id, {offset, total: order.length});
        paintedScope = key;
      }
      if (at < 0) return;
      upcoming = [];
      for (let i = at + 1; i < Math.min(order.length, at + 49) && upcoming.length < 3; i++) {
        const n = order[i];
        if (!Number.isSafeInteger(n) || n <= 0 || n === id || upcoming.includes(n)) continue;
        const a = typeof strip.get === "function" ? strip.get(n) : strip.items.find((item) => item.id === n);
        if (a?.develop?.ok === false || (a?.kind && a.kind !== "raw")) continue;
        upcoming.push(n);
      }
      schedule();
    } catch {
      if (!opts.signal.aborted && paintedScope !== key) strip.set([], id);
    }
  }
  function invalidate() {
    scope = null;
    paintedScope = null;
    warmed = [];
  }
  return {load, cancel, invalidate, painted() { ready = true; schedule(); }, get order() { return order.slice(); }};
}
