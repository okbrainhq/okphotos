// modules/library/views.js - the filmstrip and the single-photo views: loupe (E), compare (C)
// and survey (N). The filmstrip is virtualised like the grid (one row, recycled cells) with
// bounded viewport-first thumbnail scheduling and optional daemon preview warming. Single-photo
// views show the thumbnail immediately and defer the high-res /img/preview until a short dwell
// so rapid navigation never wastes full-resolution renders or paints stale photos.
import {el} from "../../lib/dom.js";
import {iconButton, setTip, closeContextMenu} from "../../lib/components.js";
import {
  createImageScheduler,
  createPreviewWarmup,
  stripPriorityIndices,
  DEFAULT_IMAGE_CONCURRENCY,
  STRIP_IMAGE_CONCURRENCY,
  DEFAULT_LOUPE_DWELL_MS,
} from "../../lib/img-scheduler.js";
import {marksNode, paintMarks, badgesNode, paintBadges} from "./cells.js";

// ---- filmstrip ---------------------------------------------------------------------------------

const FW = 104; // cell pitch
const FILM_FAST = 2.5;   // px per ms: above this, filmstrip thumbnails wait
const FILM_SETTLE_MS = 90;

export function createFilmstrip({
  source, selection, thumbURL, onClick, onOpen, onAct, onContext,
  inQuick = () => false,
  api = null,
  canWarm = () => false,
  maxConcurrent = STRIP_IMAGE_CONCURRENCY,
}) {
  const sizer = el("div.lib-film-sizer");
  const node = el("div.lib-film", {tabindex: "-1", "aria-label": "Filmstrip"}, sizer);
  const active = new Map();
  const free = [];
  const images = createImageScheduler({maxConcurrent});
  const warmer = createPreviewWarmup({api, enabled: canWarm});
  let raf = 0;
  let all = 0;
  let lastLeft = 0;
  let lastT = 0;
  let fast = false;
  let settleTimer = 0;
  let inViewFirst = 0;
  let inViewLast = -1;
  let visibleOrder = new Map();

  function newCell() {
    all++;
    const img = el("img", {alt: "", draggable: "false", decoding: "async"});
    const marks = marksNode();
    const cell = el("div.lib-fcell", el("div.lib-fcell-img", img), marks);
    Object.assign(cell, {_img: img, _marks: marks, _index: -1, _id: null, _src: null, _want: null});
    node.append(cell);
    return cell;
  }

  function clearCellImage(cell) {
    images.cancel(cell._img);
    cell._src = null;
    cell._want = null;
    cell._img.hidden = false;
  }

  function cellPriority(i) {
    const vis = visibleOrder.get(i);
    if (vis !== undefined) return {priority: 0, order: vis};
    const dist = inViewLast >= inViewFirst
      ? (i > inViewLast ? (i - inViewLast) * 2 : (inViewFirst - i) * 2 + 1)
      : i;
    return {priority: 1, order: dist};
  }

  function scheduleCellImage(cell, i, url) {
    cell._want = url;
    if (!url) {
      clearCellImage(cell);
      return;
    }
    if (node.hidden) return;
    cell._src = url;
    const {priority, order} = cellPriority(i);
    images.schedule(cell._img, {
      url,
      priority,
      order,
      onLoad: () => {
        if (cell._want === url) cell._img.hidden = false;
      },
      onError: () => {
        if (cell._want === url) cell._img.hidden = true;
      },
    });
  }

  function paint(cell, i) {
    const id = source.ids[i];
    if (cell._index !== i) { cell._index = i; cell.style.transform = `translateX(${4 + i * FW}px)`; }
    if (cell._id !== id) {
      cell._id = id;
      cell.dataset.id = String(id);
      clearCellImage(cell);
    }
    const a = source.get(id);
    paintMarks(cell._marks, a);
    const url = a ? thumbURL(a) : null;
    scheduleCellImage(cell, i, url);
    paintSel(cell);
  }

  function paintSel(cell) {
    const id = cell._id;
    cell.classList.toggle("selected", selection.has(id));
    cell.classList.toggle("active", selection.active === id);
    cell.classList.toggle("in-quick", id != null && inQuick(id));
  }

  function update({immediateWarm = false, settled = false} = {}) {
    raf = 0;
    if (node.hidden) {
      images.cancelPending();
      warmer.abort();
      return;
    }
    const left = node.scrollLeft;
    const w = node.clientWidth || 800;
    const n = source.count;
    const now = performance.now();
    const dt = now - lastT;
    const dist = Math.abs(left - lastLeft);
    const v = dt > 0 ? dist / dt : 0;
    const bigJump = lastT > 0 && w > 0 && dist > Math.max(w * 0.75, 400);
    if (!settled && lastT && ((v > FILM_FAST && dt < 200) || bigJump)) {
      fast = true;
      images.setPaused(true);
      warmer.abort();
      clearTimeout(settleTimer);
      settleTimer = setTimeout(() => {
        settleTimer = 0;
        fast = false;
        update({settled: true});
      }, FILM_SETTLE_MS);
    }
    lastLeft = left;
    lastT = now;

    inViewFirst = n ? Math.max(0, Math.floor((left - 4) / FW)) : 0;
    inViewLast = n ? Math.min(n - 1, Math.floor((left + w - 4) / FW)) : -1;
    const first = n ? Math.max(0, inViewFirst - 3) : 0;
    const last = n ? Math.min(n - 1, inViewLast + 3) : -1;

    const focusIdx = selection.active != null ? source.indexOf(selection.active) : -1;
    const orderedVis = stripPriorityIndices(inViewFirst, inViewLast, focusIdx);
    visibleOrder = new Map();
    const visibleIds = [];
    for (let k = 0; k < orderedVis.length; k++) {
      const idx = orderedVis[k];
      visibleOrder.set(idx, k);
      const id = source.ids[idx];
      if (id == null) continue;
      const a = source.get(id);
      if (a && !thumbURL(a)) continue;
      visibleIds.push(id);
    }

    images.batch(() => {
      for (const [i, c] of active) {
        if (i < first || i > last) {
          active.delete(i);
          clearCellImage(c);
          free.push(c);
        }
      }
      for (let i = first; i <= last; i++) {
        let c = active.get(i);
        if (!c) { c = free.pop() || newCell(); c.hidden = false; active.set(i, c); }
        paint(c, i);
      }
      for (const c of free) {
        if (!c.hidden) {
          c.hidden = true;
          c._index = -1;
          c._id = null;
          clearCellImage(c);
        }
      }
      if (!fast) {
        warmer.hint(visibleIds, {immediate: immediateWarm || settled});
        images.setPaused(false);
      }
    });

    if (last >= first) {
      const primary = source.ids.slice(inViewFirst, inViewLast + 1);
      const secondary = fast ? [] : [
        ...source.ids.slice(inViewLast + 1, last + 1),
        ...source.ids.slice(first, inViewFirst).reverse(),
      ];
      source.want(primary, secondary);
    }
  }

  const schedule = () => { if (!raf) raf = requestAnimationFrame(() => update()); };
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

  const ro = typeof ResizeObserver === "function" ? new ResizeObserver(() => { if (!node.hidden) schedule(); }) : null;
  ro?.observe(node);

  function suspend() {
    clearTimeout(settleTimer);
    settleTimer = 0;
    fast = false;
    images.cancelPending();
    warmer.abort();
  }

  return {
    node,
    update,
    suspend,
    invalidateWarm: (ids) => warmer.invalidate(ids),
    onWarmConfigChange: () => { if (!node.hidden) warmer.onEnabledChange(); else warmer.abort(); },
    dispose() {
      ro?.disconnect();
      clearTimeout(settleTimer);
      if (raf) cancelAnimationFrame(raf);
      images.clear();
      warmer.dispose();
      active.clear();
      free.length = 0;
    },
    repaintSelection() { for (const c of active.values()) paintSel(c); },
    reset(i) {
      clearTimeout(settleTimer);
      settleTimer = 0;
      fast = false;
      lastT = 0;
      warmer.abort();
      sizer.style.width = `${source.count * FW + 8}px`;
      if (i >= 0) node.scrollLeft = Math.max(0, 4 + i * FW - ((node.clientWidth || 800) - FW) / 2);
      update({immediateWarm: true});
    },
    repaint(ids = null) {
      images.batch(() => {
        for (const c of active.values()) if (!ids || ids.has(c._id)) paint(c, c._index);
      });
    },
    reveal(i) {
      if (i < 0) return;
      const x = 4 + i * FW;
      const w = node.clientWidth;
      if (x >= node.scrollLeft && x + FW <= node.scrollLeft + w) return;
      node.scrollLeft = Math.max(0, x - (w - FW) / 2);
      if (raf) { cancelAnimationFrame(raf); raf = 0; }
      clearTimeout(settleTimer);
      settleTimer = 0;
      fast = false;
      lastT = 0;
      update();
    },
    stats: () => {
      const is = images.stats();
      const ws = warmer.stats();
      return {
        cells: all,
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
  };
}

// ---- one photo ----------------------------------------------------------------------------------

// A photo frame: the thumbnail at once, the high-res preview after a short dwell so rapid
// stepping skips intermediate 2048 px fetches. Detaching/changing photo cancels any pending
// dwell timer and aborts in-flight loads so stale photos never paint.
export function photoFrame(cls = "", {previewDelayMs = DEFAULT_LOUPE_DWELL_MS} = {}) {
  const note = el("span.lib-photo-note");
  const node = el("div.lib-photo", {class: cls || null}, note);
  let cur = null;
  let gen = 0;
  let dwellTimer = 0;
  let images = []; // [{img, scheduler}]

  function cleanup() {
    clearTimeout(dwellTimer);
    dwellTimer = 0;
    for (const rec of images) {
      if (rec.scheduler) rec.scheduler.cancel(rec.img);
      rec.img.onload = rec.img.onerror = null;
      rec.img.removeAttribute("src");
      rec.img.remove();
    }
    images = [];
  }

  node.show = (a, {
    thumbURL,
    previewURL,
    previewDelayMs: delayOverride = undefined,
    loadPreview = true,
    scheduler = null,
    priority = 0,
    order = 0,
  } = {}) => {
    const tUrl = a && thumbURL ? thumbURL(a) : null;
    const pUrl = a && loadPreview && previewURL ? previewURL(a) : null;
    const key = a ? `${a.id}:${a.sha}:${a.edit_rev}:${pUrl ? "1" : "0"}` : null;
    if (key === cur) return;
    cur = key;
    gen++;
    cleanup();
    node.classList.remove("full");
    node.dataset.id = a ? String(a.id) : "";
    note.textContent = "";
    if (!a) return;
    if (!tUrl && !pUrl) {
      note.textContent = a.kind === "video" ? "Video: no preview" : "No preview";
      return;
    }
    const myGen = gen;
    let remaining = (tUrl ? 1 : 0) + (pUrl ? 1 : 0);

    const startImage = (kind, url, imgPriority) => {
      if (myGen !== gen) return;
      const img = el(`img.lib-photo-${kind}`, {alt: "", draggable: "false", decoding: "async", hidden: true});
      const rec = {img, scheduler};
      images.push(rec);
      const onLoad = () => {
        if (myGen !== gen || !images.includes(rec)) return;
        img.hidden = false;
        if (kind === "full") node.classList.add("full");
      };
      const onError = () => {
        if (myGen !== gen || !images.includes(rec)) return;
        if (!--remaining) note.textContent = "No preview";
      };
      node.insertBefore(img, note);
      const fp = kind === "full" ? "high" : "auto";
      if (scheduler) {
        scheduler.schedule(img, {url, priority: imgPriority, order, fetchPriority: fp, onLoad, onError});
      } else {
        if ("fetchPriority" in img) {
          try { img.fetchPriority = fp; } catch { /* ignore */ }
        }
        img.onload = onLoad;
        img.onerror = onError;
        img.src = url;
      }
    };

    if (tUrl) startImage("thumb", tUrl, priority);
    if (pUrl) {
      const delay = tUrl ? (delayOverride ?? previewDelayMs) : 0;
      if (delay > 0) {
        dwellTimer = setTimeout(() => {
          dwellTimer = 0;
          startImage("full", pUrl, priority + 1);
        }, delay);
      } else {
        startImage("full", pUrl, priority + 1);
      }
    }
  };
  node.dispose = () => { cur = null; gen++; cleanup(); };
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
export function createViewer({
  source, selection, thumbURL, previewURL, onAct, onPick,
  inQuick = () => false,
  api = null,
  canWarm = () => false,
  previewDelayMs = DEFAULT_LOUPE_DWELL_MS,
  maxConcurrent = DEFAULT_IMAGE_CONCURRENCY,
}) {
  const node = el("div.lib-viewer", {tabindex: "-1"});
  const images = createImageScheduler({maxConcurrent});
  const warmer = createPreviewWarmup({api, enabled: canWarm});
  let view = null;
  let panes = []; // [{frame, info, id, role}]
  let layoutKey = "";

  function pane(role) {
    const frame = photoFrame("", {previewDelayMs});
    const info = infoBar();
    const tag = role ? el("span.lib-pane-role", role === "select" ? "Select" : role === "candidate" ? "Candidate" : "") : null;
    const p = el("div.lib-pane", {dataset: {role: role || "single"}}, tag, frame, info);
    return {node: p, frame, info, id: null, role};
  }

  function clearPanes() {
    for (const p of panes) p.frame.dispose();
    panes = [];
    images.clear();
  }

  function build(kind, ids) {
    clearPanes();
    node.replaceChildren();
    node.dataset.view = kind;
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

  function frameOpts(kind, k, id, focus) {
    if (kind === "loupe") {
      return {thumbURL, previewURL, previewDelayMs, loadPreview: true, scheduler: null};
    }
    if (kind === "compare") {
      return {thumbURL, previewURL, previewDelayMs, loadPreview: true, scheduler: images, priority: 0, order: k};
    }
    // Survey: bound concurrent loads and avoid 2048 px preview fan-out for dense multi-tile grids.
    return {
      thumbURL,
      previewURL,
      previewDelayMs: Math.max(previewDelayMs, 140),
      loadPreview: panes.length <= 4,
      scheduler: images,
      priority: 0,
      order: id === focus ? 0 : k + 1,
    };
  }

  // ids: the photos shown, in pane order. focus: the id marks go to.
  function show(kind, ids, focus) {
    const key = `${kind}:${kind === "survey" ? ids.length : ""}`;
    if (key !== layoutKey || view !== kind) { build(kind, ids); layoutKey = key; view = kind; }
    const validIds = ids.filter((x) => x != null);
    images.batch(() => {
      if (kind === "survey" && validIds.length) {
        const ordered = focus != null && validIds.includes(focus)
          ? [focus, ...validIds.filter((x) => x !== focus)]
          : validIds;
        warmer.hint(ordered, {immediate: true});
      } else {
        warmer.abort();
      }
      panes.forEach((p, k) => {
        const id = ids[k] ?? null;
        p.id = id;
        const a = id == null ? null : source.get(id);
        p.frame.show(a, frameOpts(kind, k, id, focus));
        p.info.paint(a, id == null ? -1 : source.indexOf(id), source.count, id != null && inQuick(id));
        p.node.classList.toggle("active", id != null && id === focus);
        p.node.hidden = id == null && kind !== "loupe";
      });
    });
    source.want(validIds);
  }

  function repaint(changed) {
    images.batch(() => {
      panes.forEach((p, k) => {
        if (changed && !changed.has(p.id)) return;
        const a = p.id == null ? null : source.get(p.id);
        p.frame.show(a, frameOpts(view || "loupe", k, p.id, selection?.active));
        p.info.paint(a, p.id == null ? -1 : source.indexOf(p.id), source.count, p.id != null && inQuick(p.id));
      });
    });
  }

  return {
    node,
    show,
    repaint,
    invalidateWarm: (ids) => warmer.invalidate(ids),
    onWarmConfigChange: () => { if (!node.hidden && view === "survey") warmer.onEnabledChange(); else warmer.abort(); },
    stats: () => ({...images.stats(), warmSent: warmer.stats().sent, warmAborted: warmer.stats().aborted}),
    reset() {
      for (const p of panes) p.frame.show(null, {});
      images.clear();
      warmer.abort();
      layoutKey = "";
    },
    dispose() {
      clearPanes();
      warmer.dispose();
      layoutKey = "";
    },
  };
}

// Fullscreen single-photo overlay (F / top-left icon): reuses photoFrame and infoBar so
// preview promotion, marks and Quick Collection state match the loupe.
export function createFullscreenViewer({
  source, thumbURL, previewURL, onAct, onExit,
  inQuick = () => false,
  previewDelayMs = DEFAULT_LOUPE_DWELL_MS,
}) {
  const frame = photoFrame("lib-fs-photo", {previewDelayMs});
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
    frame.show(a, {thumbURL, previewURL, previewDelayMs});
    info.paint(a, curId == null ? -1 : source.indexOf(curId), source.count, curId != null && inQuick(curId));
    if (curId != null) source.want([curId]);
  }
  function repaint(changed = null) {
    if (curId == null) return;
    if (changed && !changed.has(curId)) return;
    const a = source.get(curId);
    frame.show(a, {thumbURL, previewURL, previewDelayMs});
    info.paint(a, source.indexOf(curId), source.count, inQuick(curId));
  }
  function reset() {
    curId = null;
    frame.show(null, {});
    info.paint(null, -1, 0, false);
  }
  function dispose() {
    curId = null;
    frame.dispose();
  }

  return {node, exitBtn, show, repaint, reset, dispose};
}

// Keep at most two low-priority renditions, and only once focus settles.
// These images are never attached to a pane; the browser shares the URL cache.
export function previewWarmer({delayMs = 90} = {}) {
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
    }, delayMs);
  }
  return {update, clear: () => update([])};
}
