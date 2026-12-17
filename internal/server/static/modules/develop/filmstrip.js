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
const DEV_OVERSCAN_AHEAD = 5;
const DEV_OVERSCAN_BEHIND = 3;
const DEV_FAST = 2.5;
const DEV_SETTLE_MS = 90;
const STRIP_BATCH = 200;
const STRIP_BATCH_CONCURRENT = 2;
const STRIP_CACHE_MAX = 20000;

async function defaultDecodeImage(img) {
  if (!img) return false;
  if (typeof img.decode === "function") {
    try { await img.decode(); } catch { return false; }
  }
  return img.naturalWidth === undefined || img.naturalWidth > 0;
}

// Pure stale-safe, flicker-free image slot controller for a virtualized thumbnail cell (unit-tested
// under Node). Keeps the prior decoded bitmap visible on screen while a new revision for the SAME
// asset loads and decodes in an off-DOM staging <img>, swaps atomically on decode, keeps the prior
// bitmap on replacement failure, cancels obsolete staging loads on rapid edits, and clears
// immediately when the cell is recycled to a different asset or unmounted.
export function createThumbSlot({
  images,
  initialImg,
  createImage,
  replaceImage,
  decodeImage = defaultDecodeImage,
  onStateChange = null,
  stats = null,
}) {
  let img = initialImg;
  let assetId = null;
  let loadedUrl = null;
  let wantUrl = null;
  let failedUrl = null;
  let pendingImg = null;
  let pendingUrl = null;
  let pendingOnLoad = null;
  let pendingOnError = null;
  let initOnLoad = null;
  let initOnError = null;
  let gen = 0;

  function bumpStat(key) {
    if (stats && typeof stats[key] === "number") stats[key]++;
  }

  function cancelPending() {
    if (!pendingImg) return;
    const old = pendingImg;
    pendingImg = null;
    pendingUrl = null;
    pendingOnLoad = null;
    pendingOnError = null;
    images.cancel(old);
  }

  function reset() {
    gen++;
    cancelPending();
    images.cancel(img);
    assetId = null;
    loadedUrl = null;
    wantUrl = null;
    failedUrl = null;
    initOnLoad = null;
    initOnError = null;
    onStateChange?.({visible: true, empty: false, img});
  }

  function bind(id) {
    if (assetId !== id) {
      reset();
      assetId = id;
    }
  }

  function clearFailure() {
    failedUrl = null;
  }

  function setUnavailable() {
    gen++;
    cancelPending();
    images.cancel(img);
    loadedUrl = null;
    wantUrl = null;
    failedUrl = null;
    initOnLoad = null;
    initOnError = null;
    onStateChange?.({visible: false, empty: true, img});
  }

  function setUrl(url, {priority = 0, order = 0, fetchPriority = null} = {}) {
    wantUrl = url || null;
    if (!wantUrl) {
      setUnavailable();
      return;
    }
    if (loadedUrl && wantUrl === loadedUrl) {
      if (pendingImg) {
        gen++;
        cancelPending();
      }
      failedUrl = null;
      onStateChange?.({visible: true, empty: false, img});
      return;
    }
    if (loadedUrl && wantUrl !== loadedUrl) {
      // Flicker-free replacement for the same asset: never touch `img` until `stage` is decoded.
      if (wantUrl === failedUrl) return;
      if (pendingImg && pendingUrl === wantUrl && pendingOnLoad) {
        images.schedule(pendingImg, {
          url: wantUrl,
          priority,
          order,
          fetchPriority,
          onLoad: pendingOnLoad,
          onError: pendingOnError,
        });
        return;
      }
      cancelPending();
      const myGen = ++gen;
      const myAsset = assetId;
      const targetUrl = wantUrl;
      const stage = createImage();
      pendingImg = stage;
      pendingUrl = targetUrl;
      bumpStat("replacements");
      pendingOnLoad = () => {
        Promise.resolve(decodeImage(stage)).then((ok) => {
          if (myGen !== gen || assetId !== myAsset || wantUrl !== targetUrl || pendingImg !== stage) {
            bumpStat("replacementStale");
            images.cancel(stage);
            return;
          }
          if (!ok) {
            bumpStat("replacementFailed");
            images.cancel(stage);
            pendingImg = null;
            pendingUrl = null;
            pendingOnLoad = null;
            pendingOnError = null;
            failedUrl = targetUrl;
            return;
          }
          const prev = img;
          replaceImage(prev, stage);
          img = stage;
          pendingImg = null;
          pendingUrl = null;
          pendingOnLoad = null;
          pendingOnError = null;
          loadedUrl = targetUrl;
          failedUrl = null;
          bumpStat("replacementCompleted");
          onStateChange?.({visible: true, empty: false, img});
          images.cancel(prev);
        });
      };
      pendingOnError = () => {
        if (myGen !== gen || assetId !== myAsset || pendingImg !== stage) {
          bumpStat("replacementStale");
          images.cancel(stage);
          return;
        }
        bumpStat("replacementFailed");
        images.cancel(stage);
        pendingImg = null;
        pendingUrl = null;
        pendingOnLoad = null;
        pendingOnError = null;
        failedUrl = targetUrl;
      };
      images.schedule(stage, {
        url: targetUrl,
        priority,
        order,
        fetchPriority,
        onLoad: pendingOnLoad,
        onError: pendingOnError,
      });
      return;
    }

    // Cold initial load (no prior decoded bitmap for this asset yet).
    if (wantUrl === failedUrl) return;
    if (pendingImg) cancelPending();
    if (images.urlOf(img) === wantUrl && initOnLoad) {
      images.schedule(img, {
        url: wantUrl,
        priority,
        order,
        fetchPriority,
        onLoad: initOnLoad,
        onError: initOnError,
      });
      return;
    }
    const myGen = ++gen;
    const myAsset = assetId;
    const targetUrl = wantUrl;
    initOnLoad = () => {
      Promise.resolve(decodeImage(img)).then((ok) => {
        if (myGen !== gen || assetId !== myAsset || wantUrl !== targetUrl) return;
        if (!ok) {
          failedUrl = targetUrl;
          onStateChange?.({visible: false, empty: true, img});
          return;
        }
        loadedUrl = targetUrl;
        failedUrl = null;
        onStateChange?.({visible: true, empty: false, img});
      });
    };
    initOnError = () => {
      if (myGen !== gen || assetId !== myAsset || wantUrl !== targetUrl) return;
      failedUrl = targetUrl;
      onStateChange?.({visible: false, empty: true, img});
    };
    images.schedule(img, {
      url: targetUrl,
      priority,
      order,
      fetchPriority,
      onLoad: initOnLoad,
      onError: initOnError,
    });
  }

  return {
    bind,
    setUrl,
    setUnavailable,
    clearFailure,
    reset,
    get img() { return img; },
    get assetId() { return assetId; },
    get loadedUrl() { return loadedUrl; },
    get wantUrl() { return wantUrl; },
    get pendingUrl() { return pendingUrl; },
    get failedUrl() { return failedUrl; },
  };
}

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
  onSummaries = null,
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
  const replaceStats = {replacements: 0, replacementCompleted: 0, replacementFailed: 0, replacementStale: 0};

  // Virtualized full-order state + bounded LRU summary cache fetched on demand.
  let order = [];
  let posMap = null;
  let current = null;
  let dir = 1; // +1 forward, -1 backward: directs overscan & page-boundary lookahead
  let selected = new Set();
  let offset = 0;  // legacy window offset (0 in virtualized mode)
  let total = 0;
  let ctrlHandled = null;
  let raf = 0;
  let lastLeft = 0;
  let lastT = 0;
  let fast = false;
  let priorityLoading = false;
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

  function updateDirection(nextId) {
    const prevIdx = indexOfId(current);
    const nextIdx = indexOfId(nextId);
    if (prevIdx >= 0 && nextIdx >= 0 && nextIdx !== prevIdx) {
      dir = nextIdx > prevIdx ? 1 : -1;
    }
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
    const maxBatch = priorityLoading ? 1 : STRIP_BATCH_CONCURRENT;
    while (batchRunning < maxBatch && wanted.length) {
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
    const arrived = [];
    try {
      const res = await api.post("/api/assets/batch", {ids}, {quiet: true, signal, priority: "low"});
      if (disposed || epoch !== batchEpoch) return;
      for (const a of res?.items || []) {
        putCache(a);
        arrived.push(a);
      }
    } catch {
      /* aborted or offline: visible cells stay placeholder until next scroll/reload */
    } finally {
      for (const id of ids) inflight.delete(id);
      batchRunning--;
    }
    if (disposed || epoch !== batchEpoch) return;
    if (arrived.length) {
      scheduleVisible();
      onSummaries?.(arrived);
    }
    pumpBatches();
  }

  const makeThumbImg = () => el("img", {alt: "", decoding: "async", draggable: "false"});

  function newCell() {
    const img = makeThumbImg();
    const vc = el("span.filmstrip-vc", {hidden: true}, "VC");
    const cell = el("button.filmstrip-cell", {type: "button", role: "option"}, img, vc);
    cell._img = img;
    cell._vc = vc;
    cell._index = -1;
    cell._id = null;
    cell._summary = null;
    cell._slot = createThumbSlot({
      images,
      initialImg: img,
      createImage: makeThumbImg,
      replaceImage: (prevImg, nextImg) => {
        nextImg.hidden = false;
        prevImg.replaceWith(nextImg);
        cell._img = nextImg;
      },
      onStateChange: ({visible, empty, img: curImg}) => {
        cell._img = curImg;
        curImg.hidden = !visible;
        cell.classList.toggle("noimg", Boolean(empty));
      },
      stats: replaceStats,
    });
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
    cell._slot.reset();
    cell._img = cell._slot.img;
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
      cell._slot.bind(id);
      cell._img = cell._slot.img;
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
    const behind = dir > 0 ? DEV_OVERSCAN_BEHIND : DEV_OVERSCAN_AHEAD;
    const ahead = dir > 0 ? DEV_OVERSCAN_AHEAD : DEV_OVERSCAN_BEHIND;
    const first = Math.max(0, inViewFirst - behind);
    const last = Math.min(n - 1, inViewLast + ahead);

    const curIdx = indexOfId(current);
    const orderedVis = stripPriorityIndices(inViewFirst, inViewLast, curIdx);
    const visOrder = new Map();
    const warmIds = [];
    const warmSeen = new Set();
    const pushWarm = (idx) => {
      if (idx < 0 || idx >= n) return;
      const id = order[idx];
      if (id == null || warmSeen.has(id)) return;
      const a = cache.get(id);
      if (a && !thumbURL(a)) return;
      warmSeen.add(id);
      warmIds.push(id);
    };
    for (let k = 0; k < orderedVis.length; k++) {
      const idx = orderedVis[k];
      visOrder.set(idx, k);
      pushWarm(idx);
    }
    // When the active photo sits at/near a visible page boundary, promote the next 2 immediate
    // lookahead cells across that boundary so stepping past the edge never stalls behind far cells.
    const boundaryAhead = new Map();
    if (curIdx >= inViewFirst && curIdx <= inViewLast) {
      for (let step = 1; step <= 2; step++) {
        const idx = curIdx + step * dir;
        if (idx >= first && idx <= last && (idx < inViewFirst || idx > inViewLast)) {
          boundaryAhead.set(idx, step);
        }
      }
    }
    // Include bounded upcoming lookahead across page boundaries in warm hints (travel direction first).
    if (dir > 0) {
      for (let i = inViewLast + 1; i <= last; i++) pushWarm(i);
      for (let i = inViewFirst - 1; i >= first; i--) pushWarm(i);
    } else {
      for (let i = inViewFirst - 1; i >= first; i--) pushWarm(i);
      for (let i = inViewLast + 1; i <= last; i++) pushWarm(i);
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
          if (!cell._slot.loadedUrl) {
            cell._slot.reset();
            cell._slot.bind(id);
            cell._img = cell._slot.img;
          }
          continue;
        }
        const url = thumbURL(a);
        const vis = visOrder.get(i);
        const bStep = boundaryAhead.get(i);
        const isActive = i === curIdx;
        const priority = (vis !== undefined || bStep !== undefined) ? 0 : 1;
        let priOrder;
        if (vis !== undefined) {
          priOrder = vis === 0 ? 0 : vis + 2;
        } else if (bStep !== undefined) {
          priOrder = bStep;
        } else if (dir > 0) {
          priOrder = i > inViewLast ? (i - inViewLast) * 2 : (inViewFirst - i) * 2 + 1;
        } else {
          priOrder = i < inViewFirst ? (inViewFirst - i) * 2 : (i - inViewLast) * 2 + 1;
        }
        cell._slot.setUrl(url, {
          priority,
          order: priOrder,
          fetchPriority: isActive ? "high" : vis !== undefined ? "auto" : "low",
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
      if (!fast && !priorityLoading) {
        warmer.hint(warmIds, {immediate: immediateWarm || settled});
        images.setPaused(false);
      } else {
        images.setPaused(true);
        if (priorityLoading) warmer.abort();
      }
    });

    if (last >= first) {
      // Always prioritize active photo + immediate upcoming neighbors across page & batch boundaries.
      const nearActive = curIdx >= 0
        ? [order[curIdx], order[curIdx + dir], order[curIdx + 2 * dir], order[curIdx + 3 * dir], order[curIdx - dir]].filter(validId)
        : [];
      const primary = [...nearActive, ...order.slice(inViewFirst, inViewLast + 1)];
      const secondary = (fast || priorityLoading) ? [] : (dir > 0
        ? [
          ...order.slice(inViewLast + 1, Math.min(n, last + 40)),
          ...order.slice(Math.max(0, first - 40), inViewFirst).reverse(),
        ]
        : [
          ...order.slice(Math.max(0, first - 40), inViewFirst).reverse(),
          ...order.slice(inViewLast + 1, Math.min(n, last + 40)),
        ]);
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
    dir = 1;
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
    // Seed already-known summaries synchronously (e.g. Library -> Develop handoff).
    seed(assets) {
      if (!Array.isArray(assets)) return;
      for (const a of assets) putCache(a);
    },
    // Pause/resume non-selected filmstrip thumbnail fetches while the selected photo opens/renders.
    setPriorityLoading(on) {
      const flag = Boolean(on);
      if (priorityLoading === flag) return;
      priorityLoading = flag;
      if (priorityLoading) {
        images.setPaused(true);
        warmer.abort();
      } else if (!disposed && !node.hidden && order.length) {
        if (!fast) scheduleVisible({settled: true});
      }
    },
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
      if (changed) updateDirection(id);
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
      if (changed) updateDirection(currentId);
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
    // Replace one item (a new edit_rev gives a new thumbnail URL) without flashing blank.
    update(asset) {
      if (!asset || !validId(asset.id)) return;
      const prevAsset = cache.get(asset.id);
      if (prevAsset) putCache({...prevAsset, ...asset});
      else if (asset.sha && asset.edit_rev != null) putCache({...asset});
      warmer.invalidate([asset.id]);
      const i = indexOfId(asset.id);
      const cell = i >= 0 ? activeCells.get(i) : null;
      const curAsset = cache.get(asset.id);
      const url = curAsset ? thumbURL(curAsset) : null;
      if (cell) {
        cell._summary = null;
        cell._slot.clearFailure();
        if (url !== cell._slot.wantUrl || url !== cell._slot.loadedUrl) {
          scheduleVisible();
        } else {
          paintCellMeta(cell, i, asset.id);
        }
      }
    },
    get(id) { return cache.get(id) || null; },
    indexOf(id) { return indexOfId(id); },
    hasId(id) { return indexOfId(id) >= 0; },
    invalidateWarm: (ids) => warmer.invalidate(ids),
    onWarmConfigChange: () => { if (!node.hidden && !priorityLoading) warmer.onEnabledChange(); else warmer.abort(); },
    neighbour(step) {
      const i = indexOfId(current);
      if (i < 0) return null;
      const id = order[i + step];
      if (id == null) return null;
      return cache.get(id) || {id};
    },
    get order() { return order.slice(); },
    get direction() { return dir; },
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
        priorityPaused: priorityLoading,
        ...replaceStats,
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
// Sends the full desired 1..3 ID lookahead window on each settled selection so a non-blocking
// latest-wins POST /api/develop/prefetch backend never drops unstarted items from its queue.
export function createStripLoader(api, strip, {onOrder = null, onUpcoming = null, isBusy = null} = {}) {
  let order = [], scope = null, paintedScope = null;
  let currentId = null, dir = 1;
  let ctl, timer, ready = false, upcoming = null, lastSentKey = "", lastSentAt = 0;

  function pickUpcoming(id, direction = dir) {
    const at = order.indexOf(id);
    if (at < 0) return [];
    const scan = (step) => {
      const out = [];
      for (let k = 1; k <= 48 && out.length < 3; k++) {
        const idx = at + k * step;
        if (idx < 0 || idx >= order.length) break;
        const n = order[idx];
        if (!validId(n) || n === id || out.includes(n)) continue;
        const a = typeof strip.get === "function" ? strip.get(n) : strip.items?.find((item) => item.id === n);
        if (a?.develop?.ok === false || (a?.kind && a.kind !== "raw")) continue;
        out.push(n);
      }
      return out;
    };
    const step = direction < 0 ? -1 : 1;
    const primary = scan(step);
    if (primary.length || step > 0) return primary;
    return scan(1);
  }

  function cancel() {
    clearTimeout(timer);
    timer = 0;
    ctl?.abort();
    ready = false;
    upcoming = null;
  }

  // Both conditions are required, regardless of which finishes first: the
  // current render has painted and the strip for this route is installed.
  function schedule() {
    if (!ready || !upcoming) return;
    if (isBusy?.()) {
      clearTimeout(timer);
      timer = setTimeout(() => { timer = 0; schedule(); }, 120);
      return;
    }
    const next = upcoming;
    upcoming = null;
    onUpcoming?.(next, {id: currentId, dir, order});
    if (!next.length) return;
    const now = performance.now();
    if (now - lastSentAt > 30000) lastSentKey = "";
    const key = next.join(",");
    if (key === lastSentKey) return;
    const {signal} = ctl;
    clearTimeout(timer);
    timer = setTimeout(async () => {
      timer = 0;
      if (signal.aborted) return;
      if (isBusy?.()) {
        upcoming = next;
        schedule();
        return;
      }
      try {
        await api.raw("POST", "/api/develop/prefetch", {asset_ids: next}, {quiet: true, signal, priority: "low"});
        if (!signal.aborted) { lastSentKey = key; lastSentAt = performance.now(); }
      } catch { /* speculative, including older daemons */ }
    }, 100);
  }

  async function load(id, ids, filter) {
    // A filter-only route change does not invalidate the current canvas.
    clearTimeout(timer);
    timer = 0;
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
        dir = 1;
        lastSentKey = "";
        onOrder?.(order);
      }
      const prevAt = currentId != null ? order.indexOf(currentId) : -1;
      const at = order.indexOf(id);
      if (prevAt >= 0 && at >= 0 && at !== prevAt) dir = at > prevAt ? 1 : -1;
      currentId = id;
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
      upcoming = pickUpcoming(id, dir);
      schedule();
    } catch {
      if (!opts.signal.aborted && paintedScope !== key) strip.set([], id);
    }
  }

  function refresh() {
    if (!ready || currentId == null || !ctl || ctl.signal.aborted) return;
    const next = pickUpcoming(currentId, dir);
    onUpcoming?.(next, {id: currentId, dir, order});
    if (!next.length) return;
    const now = performance.now();
    if (now - lastSentAt > 30000) lastSentKey = "";
    if (next.join(",") === lastSentKey) return;
    upcoming = next;
    schedule();
  }

  function invalidate() {
    scope = null;
    paintedScope = null;
    lastSentKey = "";
    dir = 1;
  }

  return {
    load,
    cancel,
    refresh,
    invalidate,
    painted() { ready = true; schedule(); },
    get order() { return order.slice(); },
    get direction() { return dir; },
  };
}

// Bounded client-side decoded preview preloader for upcoming Develop photos:
// - Keeps at most `max` low-priority /img/preview fetches in flight (gated after first canvas frame).
// - Decodes images into a bounded LRU (`readyMax`) so clicking or stepping to an upcoming photo
//   paints full-res synchronously with zero blank gap or blurry thumb transition.
// - `pause({preserve})` aborts speculative fetches for other photos immediately on navigation while
//   preserving the newly selected photo's preview if it is already loading or decoded.
export function createPreviewPreloader({
  delayMs = 90,
  max = 2,
  readyMax = 8,
  decodeImage = defaultDecodeImage,
} = {}) {
  const cap = Math.max(1, Math.floor(Number(max) || 2));
  const readyCap = Math.max(cap, Math.floor(Number(readyMax) || 8));
  const loading = new Map(); // url -> {img, aborted}
  const ready = new Map();   // url -> img (LRU order: oldest first, newest last)
  let timer = 0;
  const stats = {loads: 0, completed: 0, aborted: 0, errors: 0};

  function evict(img) {
    if (!img) return;
    img.onload = null;
    img.onerror = null;
    if (!img.isConnected) img.removeAttribute?.("src");
  }

  function touchReady(url, img) {
    if (!url || !img) return false;
    const prev = ready.get(url);
    if (prev && !prev.isConnected && img.isConnected) {
      ready.delete(url);
      ready.set(url, prev);
      return false;
    }
    if (prev && prev !== img) evict(prev);
    ready.delete(url);
    ready.set(url, img);
    while (ready.size > readyCap) {
      const oldestKey = ready.keys().next().value;
      const oldestImg = ready.get(oldestKey);
      ready.delete(oldestKey);
      evict(oldestImg);
    }
    return true;
  }

  function abortLoading(keepSet) {
    for (const [url, rec] of [...loading]) {
      if (keepSet && keepSet.has(url)) continue;
      loading.delete(url);
      rec.aborted = true;
      stats.aborted++;
      evict(rec.img);
    }
  }

  function pause({preserve = null} = {}) {
    clearTimeout(timer);
    timer = 0;
    const keep = preserve ? new Set(Array.isArray(preserve) ? preserve.filter(Boolean) : [preserve]) : null;
    abortLoading(keep);
  }

  function update(urls, {delayMs: delayOverride = undefined, preserve = null} = {}) {
    clearTimeout(timer);
    timer = 0;
    const unique = [...new Set((urls || []).filter(Boolean))];
    const toFetch = [];
    for (const url of unique) {
      if (ready.has(url)) {
        touchReady(url, ready.get(url));
        continue;
      }
      if (toFetch.length < cap) toFetch.push(url);
    }
    const keep = new Set(toFetch);
    if (preserve) {
      for (const u of (Array.isArray(preserve) ? preserve : [preserve])) if (u) keep.add(u);
    }
    abortLoading(keep);

    const missing = toFetch.filter((url) => !loading.has(url) && !ready.has(url));
    if (!missing.length) return;

    const wait = delayOverride === undefined ? delayMs : delayOverride;
    const startFetch = () => {
      timer = 0;
      for (const url of toFetch) {
        if (loading.has(url) || ready.has(url)) continue;
        if (typeof globalThis.Image !== "function") break;
        const img = new globalThis.Image();
        if ("fetchPriority" in img) {
          try { img.fetchPriority = "low"; } catch { /* ignore */ }
        }
        img.decoding = "async";
        const rec = {img, aborted: false};
        loading.set(url, rec);
        stats.loads++;
        const finish = () => {
          if (rec.aborted || loading.get(url) !== rec) return;
          img.onload = null;
          img.onerror = null;
          Promise.resolve(decodeImage(img)).then((ok) => {
            if (rec.aborted || loading.get(url) !== rec) return;
            loading.delete(url);
            if (!ok) {
              stats.errors++;
              evict(img);
              return;
            }
            touchReady(url, img);
            stats.completed++;
          });
        };
        img.onload = finish;
        img.onerror = () => {
          if (rec.aborted || loading.get(url) !== rec) return;
          loading.delete(url);
          stats.errors++;
          evict(img);
        };
        img.src = url;
        if (img.complete && img.naturalWidth > 0 && loading.get(url) === rec) finish();
      }
    };
    if (wait > 0) timer = setTimeout(startFetch, wait);
    else startFetch();
  }

  function retain(url, img) {
    if (!url || !img) return false;
    const inflight = loading.get(url);
    if (inflight) {
      loading.delete(url);
      inflight.aborted = true;
      if (inflight.img !== img) evict(inflight.img);
    }
    return touchReady(url, img);
  }

  function clear() {
    clearTimeout(timer);
    timer = 0;
    abortLoading(null);
    for (const img of ready.values()) evict(img);
    ready.clear();
  }

  return {
    update,
    pause,
    retain,
    clear,
    isReady: (url) => Boolean(url && ready.has(url)),
    isLoading: (url) => Boolean(url && loading.has(url)),
    stats: () => ({...stats, inFlight: loading.size, ready: ready.size, max: cap, readyMax: readyCap}),
  };
}
