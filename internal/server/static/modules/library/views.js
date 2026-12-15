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
  onDragStart = null,
  onDragEnd = null,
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
  let draggingIds = null;

  function newCell() {
    all++;
    const img = el("img", {alt: "", draggable: "false", decoding: "async"});
    const vc = el("span.lib-fcell-vc", {hidden: true}, "VC");
    const marks = marksNode();
    const cell = el("div.lib-fcell", {draggable: onDragStart ? "true" : "false"}, el("div.lib-fcell-img", img, vc), marks);
    Object.assign(cell, {_img: img, _vc: vc, _marks: marks, _index: -1, _id: null, _src: null, _want: null});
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
    const isVC = !!a?.copy_of;
    cell._vc.hidden = !isVC;
    cell.classList.toggle("is-vcopy", isVC);
    if (isVC) cell._vc.dataset.tip = `Virtual copy (${a.copy_name || "Copy"}) · shares underlying file`;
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
    cell.classList.toggle("is-dragging", id != null && !!draggingIds?.has(id));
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
  node.addEventListener("dragstart", (e) => {
    if (!onDragStart) return;
    if (e.target.closest("[data-act]")) { e.preventDefault(); return; }
    const c = e.target.closest(".lib-fcell");
    if (!c || c._id == null) { e.preventDefault(); return; }
    onDragStart(c._id, e, c);
  });
  node.addEventListener("dragend", (e) => {
    onDragEnd?.(e);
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
    setDragging(ids) { draggingIds = ids && ids.size ? ids : null; for (const c of active.values()) paintSel(c); },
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

const OUTGOING_GRACE_MS = 60;
const FULL_FADE_SETTLE_MS = 160;

function decodeImage(img) {
  if (typeof img?.decode !== "function") return Promise.resolve();
  return img.decode().catch(() => {});
}

// A photo frame:
// - When the high-res /img/preview is already prefetched & decoded in `previewCache`, it paints
//   immediately at full resolution (skipping the thumbnail, dwell timer, and fade).
// - Otherwise it shows the thumbnail immediately, keeps the previous photo briefly (<= 60 ms)
//   so switching never flashes blank, defers the high-res /img/preview until a short dwell
//   (or 0 ms if already warming in flight), decodes the high-res bitmap before revealing it,
//   and smoothly cross-fades over the still-visible thumbnail.
// - Detaching/changing photo cancels any pending dwell timer and aborts in-flight loads so
//   stale photos never paint.
export function photoFrame(cls = "", {
  previewDelayMs = DEFAULT_LOUPE_DWELL_MS,
  previewCache = null,
  onSettled = null,
} = {}) {
  const note = el("span.lib-photo-note");
  const node = el("div.lib-photo", {class: cls || null}, note);
  let cur = null;
  let gen = 0;
  let dwellTimer = 0;
  let outgoingTimer = 0;
  let settleTimer = 0;
  let images = [];   // [{kind, url, img, scheduler, loaded, visible}]
  let outgoing = []; // [{kind, url, img, scheduler, loaded, visible}]
  let activeCache = previewCache;

  function releaseRec(rec) {
    rec.img.onload = rec.img.onerror = null;
    if (rec.img.parentNode === node) rec.img.remove();
    if (!rec.scheduler && rec.kind === "full" && rec.loaded && rec.url && activeCache?.retain?.(rec.url, rec.img)) {
      return;
    }
    if (rec.scheduler) rec.scheduler.cancel(rec.img);
    rec.img.removeAttribute("src");
  }

  function clearOutgoing() {
    clearTimeout(outgoingTimer);
    outgoingTimer = 0;
    for (const rec of outgoing) releaseRec(rec);
    outgoing = [];
  }

  function cleanup({keepOutgoing = false} = {}) {
    clearTimeout(dwellTimer);
    dwellTimer = 0;
    clearTimeout(settleTimer);
    settleTimer = 0;
    let kept = null;
    if (keepOutgoing) {
      // Keep only the single topmost already-visible layer (full over thumb) as outgoing.
      kept = images.find((r) => r.kind === "full" && r.visible && r.loaded)
        || images.find((r) => r.kind === "thumb" && r.visible && r.loaded)
        || null;
    }
    for (const rec of images) {
      if (rec === kept) {
        rec.img.onload = rec.img.onerror = null;
        rec.img.classList.add("lib-photo-outgoing");
        continue;
      }
      releaseRec(rec);
    }
    images = [];
    if (!keepOutgoing) {
      clearOutgoing();
    } else if (kept) {
      clearOutgoing();
      outgoing = [kept];
      outgoingTimer = setTimeout(clearOutgoing, OUTGOING_GRACE_MS);
    }
  }

  node.show = (a, {
    thumbURL,
    previewURL,
    previewDelayMs: delayOverride = undefined,
    loadPreview = true,
    scheduler = null,
    priority = 0,
    order = 0,
    previewCache: cacheOverride = undefined,
    onSettled: settledOverride = undefined,
  } = {}) => {
    const cache = cacheOverride === undefined ? previewCache : cacheOverride;
    const notifySettled = settledOverride === undefined ? onSettled : settledOverride;
    activeCache = cache;
    const tUrl = a && thumbURL ? thumbURL(a) : null;
    const pUrl = a && loadPreview && previewURL ? previewURL(a) : null;
    const key = a ? `${a.id}:${a.sha}:${a.edit_rev}:${pUrl ? "1" : "0"}` : null;
    if (key === cur) return;
    cur = key;
    gen++;
    const hasVisual = Boolean(a && (tUrl || pUrl));
    cleanup({keepOutgoing: hasVisual});
    node.classList.remove("full", "full-fade", "full-settled");
    node.dataset.id = a ? String(a.id) : "";
    note.textContent = "";
    if (!a) return;
    if (!tUrl && !pUrl) {
      note.textContent = a.kind === "video" ? "Video: no preview" : "No preview";
      notifySettled?.(a, {full: false, url: null});
      return;
    }
    const myGen = gen;
    const cachedFull = Boolean(pUrl && cache?.isReady?.(pUrl));
    const warmingFull = Boolean(pUrl && !cachedFull && cache?.isLoading?.(pUrl));
    let fullShown = false;
    let thumbRec = null;
    let settledNotified = false;
    let remaining = (cachedFull ? 0 : (tUrl ? 1 : 0)) + (pUrl ? 1 : 0);

    const fireSettled = (full, url) => {
      if (settledNotified || myGen !== gen) return;
      settledNotified = true;
      notifySettled?.(a, {full, url});
    };

    const revealFull = (rec, url, {instant = false} = {}) => {
      if (myGen !== gen || !images.includes(rec)) return;
      fullShown = true;
      rec.loaded = true;
      rec.visible = true;
      if (!rec.scheduler) cache?.retain?.(url, rec.img);
      const overThumb = !instant && Boolean(thumbRec && thumbRec.visible);
      if (overThumb) {
        node.classList.add("full-fade");
        rec.img.hidden = false;
        // Commit opacity: 0 before adding .full so full-res smoothly cross-fades over the thumb.
        void rec.img.offsetWidth;
        node.classList.add("full");
        clearOutgoing();
        const finishFade = () => {
          if (myGen !== gen) return;
          clearTimeout(settleTimer);
          settleTimer = 0;
          node.classList.add("full-settled");
          if (thumbRec) thumbRec.visible = false;
        };
        rec.img.addEventListener("transitionend", (e) => {
          if (e.propertyName === "opacity") finishFade();
        }, {once: true});
        settleTimer = setTimeout(finishFade, FULL_FADE_SETTLE_MS);
      } else {
        rec.img.hidden = false;
        node.classList.add("full", "full-settled");
        clearOutgoing();
        if (thumbRec) thumbRec.visible = false;
      }
      fireSettled(true, url);
    };

    const revealThumb = (rec) => {
      if (myGen !== gen || !images.includes(rec) || fullShown) return;
      rec.loaded = true;
      rec.visible = true;
      rec.img.hidden = false;
      clearOutgoing();
    };

    const startImage = (kind, url, imgPriority, {syncDecode = false} = {}) => {
      if (myGen !== gen) return;
      const img = el(`img.lib-photo-${kind}`, {
        alt: "",
        draggable: "false",
        decoding: syncDecode ? "sync" : "async",
        hidden: true,
      });
      const rec = {kind, url, img, scheduler, loaded: false, visible: false};
      images.push(rec);
      if (kind === "thumb") thumbRec = rec;
      const onLoad = () => {
        if (myGen !== gen || !images.includes(rec)) return;
        if (kind === "full") {
          decodeImage(img).then(() => revealFull(rec, url, {instant: cachedFull}));
        } else {
          decodeImage(img).then(() => revealThumb(rec));
        }
      };
      const onError = () => {
        if (myGen !== gen || !images.includes(rec)) return;
        if (kind === "full" && cachedFull && tUrl && !thumbRec) {
          remaining++;
          startImage("thumb", tUrl, priority);
        }
        if (!--remaining) {
          clearOutgoing();
          note.textContent = "No preview";
          fireSettled(false, null);
        } else if (kind === "full") {
          fireSettled(false, null);
        }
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
        if (img.complete && img.naturalWidth > 0) {
          img.onload = img.onerror = null;
          if (kind === "full") {
            if (cachedFull) {
              revealFull(rec, url, {instant: true});
            } else {
              decodeImage(img).then(() => revealFull(rec, url, {instant: false}));
            }
          } else {
            decodeImage(img).then(() => revealThumb(rec));
          }
        }
      }
    };

    if (cachedFull) {
      startImage("full", pUrl, priority + 1, {syncDecode: true});
      return;
    }
    if (tUrl) startImage("thumb", tUrl, priority);
    if (pUrl) {
      const delay = !tUrl || warmingFull ? 0 : (delayOverride ?? previewDelayMs);
      if (delay > 0) {
        dwellTimer = setTimeout(() => {
          dwellTimer = 0;
          startImage("full", pUrl, priority + 1);
        }, delay);
      } else {
        startImage("full", pUrl, priority + 1);
      }
    } else {
      fireSettled(false, null);
    }
  };
  node.dispose = () => { cur = null; gen++; cleanup({keepOutgoing: false}); };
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
  onDragStart = null,
  onDragEnd = null,
  inQuick = () => false,
  api = null,
  canWarm = () => false,
  previewCache = null,
  onSettled = null,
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
    const frame = photoFrame("", {previewDelayMs, previewCache});
    if (onDragStart) frame.setAttribute("draggable", "true");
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
  node.addEventListener("dragstart", (e) => {
    if (!onDragStart) return;
    if (e.target.closest("[data-act], .lib-info")) { e.preventDefault(); return; }
    const photo = e.target.closest(".lib-photo");
    const id = Number(photo?.dataset.id);
    if (!id) { e.preventDefault(); return; }
    onDragStart(id, e, photo);
  });
  node.addEventListener("dragend", (e) => {
    onDragEnd?.(e);
  });

  function frameOpts(kind, k, id, focus) {
    const settled = onSettled ? (a, info) => onSettled(kind, a, info, k) : null;
    if (kind === "loupe") {
      return {thumbURL, previewURL, previewDelayMs, loadPreview: true, scheduler: null, previewCache, onSettled: settled};
    }
    if (kind === "compare") {
      return {thumbURL, previewURL, previewDelayMs, loadPreview: true, scheduler: images, priority: 0, order: k, previewCache, onSettled: settled};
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
      previewCache,
      onSettled: settled,
    };
  }

  function aroundIds(id) {
    const idx = id == null ? -1 : source.indexOf(id);
    if (idx < 0) return [];
    return [source.ids[idx + 1], source.ids[idx - 1], source.ids[idx + 2], source.ids[idx - 2]].filter((x) => x != null);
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
    const secondary = kind === "loupe"
      ? aroundIds(validIds[0])
      : kind === "compare"
        ? aroundIds(ids[1] ?? validIds[0])
        : [];
    source.want(validIds, secondary);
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
  previewCache = null,
  onSettled = null,
  previewDelayMs = DEFAULT_LOUPE_DWELL_MS,
}) {
  const frame = photoFrame("lib-fs-photo", {previewDelayMs, previewCache, onSettled});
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
    frame.show(a, {thumbURL, previewURL, previewDelayMs, previewCache, onSettled});
    const idx = curId == null ? -1 : source.indexOf(curId);
    info.paint(a, idx, source.count, curId != null && inQuick(curId));
    if (curId != null) {
      const around = idx >= 0
        ? [source.ids[idx + 1], source.ids[idx - 1], source.ids[idx + 2], source.ids[idx - 2]].filter((x) => x != null)
        : [];
      source.want([curId], around);
    }
  }
  function repaint(changed = null) {
    if (curId == null) return;
    if (changed && !changed.has(curId)) return;
    const a = source.get(curId);
    frame.show(a, {thumbURL, previewURL, previewDelayMs, previewCache, onSettled});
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

// Keep at most `max` low-priority speculative fetches in flight (once focus settles) and retain
// a bounded LRU (`readyMax`) of decoded Image objects so navigating to prefetched or recently
// viewed photos paints at full resolution immediately with zero blur-to-sharp transition.
export function previewWarmer({delayMs = 90, max = 2, readyMax = 8} = {}) {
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
      // Keep the existing off-DOM pinned Image so we don't churn elements; just bump recency.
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
        const img = new Image();
        img.fetchPriority = "low";
        img.decoding = "async";
        const rec = {img, aborted: false};
        loading.set(url, rec);
        stats.loads++;
        const finish = () => {
          if (rec.aborted || loading.get(url) !== rec) return;
          img.onload = null;
          img.onerror = null;
          decodeImage(img).then(() => {
            if (rec.aborted || loading.get(url) !== rec) return;
            loading.delete(url);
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
    stats: () => ({...stats, loading: loading.size, ready: ready.size}),
  };
}
