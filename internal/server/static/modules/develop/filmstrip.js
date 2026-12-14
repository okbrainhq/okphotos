// modules/develop/filmstrip.js - the strip of photos under the canvas: the Library selection the
// route carries (ids=…), or the photos of the route's filter or folder (see develop.js). Click a
// photo to develop it; Ctrl/Cmd+click toggles and Shift+click selects a range while keeping the
// first-selected photo as the active sync source; Left/Right step through the strip.
import {el, setText} from "../../lib/dom.js";
import {setTip, iconButton, closeContextMenu} from "../../lib/components.js";

const validId = (n) => Number.isSafeInteger(n) && n > 0;
const uniqueIds = (arr) => [...new Set((arr || []).filter(validId))];

// Pure Lightroom-like multi-selection state for the Develop filmstrip (unit-tested under Node).
// Selection lives independently of the rendered window / available strip list:
//   - active is the primary ("most selected") photo open in Develop and the source for Sync;
//   - anchor is where Shift+click ranges start;
//   - ids keeps the selected asset ids in selection order so deselecting active promotes the next.
export function createStripSelection() {
  let ids = [];
  let active = null;
  let anchor = null;
  let scope = null;
  let order = [];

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
    has(id) { return ids.includes(id); },
    others,
    // Updates the available strip order without altering the user's current selection.
    setOrder(next) {
      order = uniqueIds(next);
    },
    // Guarantees the opened photo is represented while async scope metadata is still loading.
    ensureActive(id) {
      if (!validId(id)) return snapshot();
      const prevActive = active;
      const prevIds = ids.slice();
      if (ids.includes(id)) {
        active = id;
        if (anchor == null || !ids.includes(anchor)) anchor = id;
      } else {
        ids = [id];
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
          ids = cur != null && !seeded.includes(cur) ? [cur, ...seeded] : seeded;
          active = cur ?? ids[0] ?? null;
          anchor = active;
        } else {
          ids = cur != null ? [cur] : [];
          active = cur;
          anchor = cur;
        }
      } else if (cur == null) {
        ids = [];
        active = null;
        anchor = null;
      } else if (ids.includes(cur)) {
        active = cur;
        if (anchor == null || !ids.includes(anchor)) anchor = cur;
      } else {
        ids = [cur];
        active = cur;
        anchor = cur;
      }
      return snapshot(prevActive, prevIds);
    },
    // Applies a filmstrip thumbnail click (plain, Ctrl/Cmd toggle, or Shift range).
    click(id, {shift = false, mod = false} = {}, orderOverride = null) {
      const prevActive = active;
      const prevIds = ids.slice();
      if (!validId(id)) return snapshot(prevActive, prevIds);
      const list = Array.isArray(orderOverride) && orderOverride.length ? uniqueIds(orderOverride) : order;

      if (shift) {
        const aId = anchor != null && list.includes(anchor) ? anchor : active != null && list.includes(active) ? active : id;
        const ai = list.indexOf(aId);
        const bi = list.indexOf(id);
        if (ai >= 0 && bi >= 0) {
          const [lo, hi] = ai <= bi ? [ai, bi] : [bi, ai];
          const range = list.slice(lo, hi + 1);
          if (mod) {
            const next = ids.slice();
            for (const x of range) if (!next.includes(x)) next.push(x);
            ids = next;
            if (active == null || !ids.includes(active)) active = aId;
          } else {
            ids = range;
            if (active == null || !ids.includes(active)) active = aId;
          }
          anchor = aId;
          return snapshot(prevActive, prevIds);
        }
        if (mod) {
          if (!ids.includes(id)) ids = [...ids, id];
          if (active == null) active = id;
          anchor = id;
          return snapshot(prevActive, prevIds);
        }
        ids = [id];
        active = id;
        anchor = id;
        return snapshot(prevActive, prevIds);
      }

      if (mod) {
        if (ids.includes(id)) {
          if (ids.length <= 1) {
            active = id;
            anchor = id;
            return snapshot(prevActive, prevIds);
          }
          ids = ids.filter((x) => x !== id);
          if (id === active) {
            active = ids[0];
            anchor = active;
          } else if (anchor === id) {
            anchor = active;
          }
        } else {
          ids = [...ids, id];
          if (active == null) active = id;
          anchor = id;
        }
        return snapshot(prevActive, prevIds);
      }

      ids = [id];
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
      if (ids.includes(id)) {
        active = id;
        if (anchor == null || !ids.includes(anchor)) anchor = id;
      } else {
        ids = [id];
        active = id;
        anchor = id;
      }
      return snapshot(prevActive, prevIds);
    },
    clear() {
      ids = [];
      active = null;
      anchor = null;
      scope = null;
      order = [];
    },
  };
}

export function buildFilmstrip({thumbURL, onSelect, onStep, onContext}) {
  const list = el("div.filmstrip-list", {role: "listbox", "aria-label": "Photos", "aria-multiselectable": "true", tabindex: "-1"});
  const count = el("span.filmstrip-count.muted");
  const selCount = el("span.filmstrip-selected", {hidden: true});
  const prev = iconButton("chevron-left", "Previous photo", () => onStep(-1), {keys: "←", cls: "small filmstrip-prev"});
  const next = iconButton("chevron", "Next photo", () => onStep(1), {keys: "→", cls: "small filmstrip-next"});
  const node = el("div.filmstrip", el("div.filmstrip-bar", prev, count, next, selCount), list);
  let items = [];
  let current = null;
  let selected = new Set();
  let offset = 0;  // index of items[0] in the whole list
  let total = 0;
  let ctrlHandled = null;
  const cells = new Map();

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

  function paintCurrent({scroll = true} = {}) {
    const eff = selected.size ? selected : current != null ? new Set([current]) : new Set();
    const multi = eff.size > 1;
    node.classList.toggle("has-multi", multi);
    node.dataset.selectedCount = String(eff.size);
    for (const [id, c] of cells) {
      const isActive = id === current;
      const isSel = isActive || eff.has(id);
      c.setAttribute("aria-selected", String(isSel));
      if (isActive) c.setAttribute("aria-current", "true");
      else c.removeAttribute("aria-current");
      c.classList.toggle("selected", isSel);
      c.classList.toggle("active", isActive);
      c.dataset.role = isActive ? "source" : isSel ? "selected" : "";
      if (scroll && isActive) c.scrollIntoView?.({block: "nearest", inline: "nearest"});
    }
    const i = items.findIndex((a) => a.id === current);
    setText(count, items.length ? `${i >= 0 ? (offset + i + 1).toLocaleString("en-US") : "–"} of ${Math.max(total, items.length).toLocaleString("en-US")}` : "");
    setText(selCount, multi ? `${eff.size.toLocaleString("en-US")} selected` : "");
    selCount.hidden = !multi;
    prev.disabled = i <= 0;
    next.disabled = i < 0 || i >= items.length - 1;
  }

  return {
    node,
    // arr: the summaries shown; window: {offset, total} when they are a slice of a longer list.
    set(arr, currentId, window = null) {
      items = arr || [];
      offset = window?.offset ?? 0;
      total = window?.total ?? items.length;
      current = currentId;
      cells.clear();
      node.hidden = items.length <= 1;
      const frag = document.createDocumentFragment();
      for (const a of items) {
        const img = el("img", {alt: "", loading: "lazy", decoding: "async", draggable: "false"});
        // No thumbnail (404 no_preview, 503 while the root is offline): the file's kind instead
        // of the browser's broken-image glyph.
        img.addEventListener("error", () => { img.hidden = true; cell.classList.add("noimg"); });
        img.addEventListener("load", () => { img.hidden = false; cell.classList.remove("noimg"); });
        const url = thumbURL(a);
        if (url) img.src = url;
        const cell = el("button.filmstrip-cell", {type: "button", role: "option", dataset: {id: String(a.id), kind: String(a.kind || "").toUpperCase()}, class: a.develop && !a.develop.ok ? "no-develop" : null}, img);
        setTip(cell, `${a.name}${a.develop && !a.develop.ok ? ` · cannot be developed (${a.develop.reason})` : ""}`);
        cell.addEventListener("mousedown", (e) => {
          if (e.shiftKey) e.preventDefault();
        });
        cell.addEventListener("click", (e) => {
          if (ctrlHandled === a.id) { ctrlHandled = null; return; }
          ctrlHandled = null;
          onSelect(a.id, {shift: e.shiftKey, mod: Boolean(e.ctrlKey || e.metaKey)});
        });
        cells.set(a.id, cell);
        frag.append(cell);
      }
      list.replaceChildren(frag);
      paintCurrent({scroll: true});
    },
    setCurrent(id) {
      const changed = id !== current;
      current = id;
      paintCurrent({scroll: changed});
    },
    setSelection(ids, currentId = current) {
      const changed = currentId !== current;
      selected = new Set(uniqueIds(ids));
      current = currentId;
      paintCurrent({scroll: changed});
    },
    // Replace one item (a new edit_rev gives a new thumbnail URL).
    update(asset) {
      const i = items.findIndex((a) => a.id === asset.id);
      if (i < 0) return;
      items[i] = {...items[i], ...asset};
      const img = cells.get(asset.id)?.querySelector("img");
      const url = thumbURL(items[i]);
      if (img && url && img.src !== url) img.src = url;
    },
    neighbour(step) {
      const i = items.findIndex((a) => a.id === current);
      if (i < 0) return null;
      return items[i + step] || null;
    },
    get items() { return items; },
    // True when the photo sits near an end of a window that has more photos beyond it.
    nearEdge(id) {
      const i = items.findIndex((a) => a.id === id);
      if (i < 0) return true;
      return (i < 20 && offset > 0) || (i >= items.length - 20 && offset + items.length < total);
    },
  };
}

// Retain the order, not thousands of DOM nodes. The same list drives the
// window and speculation, so looking past a window never needs another GET.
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
      if (paintedScope === key && !strip.nearEdge(id)) {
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
        const a = strip.items.find((item) => item.id === n);
        if (a?.develop?.ok === false || (a?.kind && a.kind !== "raw")) continue;
        upcoming.push(n);
      }
      schedule();
    } catch {
      if (!opts.signal.aborted && paintedScope !== key) strip.set([], id);
    }
  }
  return {load, cancel, painted() { ready = true; schedule(); }, get order() { return order.slice(); }};
}
