// modules/library.js - the Library module (WP-D2): folder tree, collections and saved filters on
// the left; the virtualised grid, loupe, compare and survey views with a filmstrip in the middle;
// metadata and keywords on the right; the three-row filter bar; marks with Lightroom's keys.
//
// Route: #library/<view>?<filter>&filters=off&lock=1&id=N, with view grid|loupe|compare|survey
// and the filter parameters named as in docs/API.md section 3, so a reload, Back and a shared
// link keep the view, the filter and the active photo. `#library` (no parameters, as the module
// tab links) comes back to the last state of this session.
//
// The pure parts (state, route, marks prediction, selection, geometry) are in library/model.js,
// the data cache in library/data.js; the views are library/grid.js, views.js, panels.js and
// filterbar.js. Styles: modules/library.css.
import {el, setText} from "../lib/dom.js";
import {icon} from "../lib/icons.js";
import {sidebar, iconButton, button, segmented, select, setTip, emptyState} from "../lib/components.js";
import {count, plural} from "../lib/format.js";
import * as M from "./library/model.js";
import {AssetSource} from "./library/data.js";
import {createGrid} from "./library/grid.js";
import {createFilmstrip, createViewer, createFullscreenViewer, previewWarmer} from "./library/views.js";
import {isPreviewRootConfigured} from "../lib/img-scheduler.js";
import {createLeftPanel, createRightPanel} from "./library/panels.js";
import {
  createFolderController, ASSET_DRAG_MIME, draggedAssetIds, canMoveAssetsToFolder,
} from "./library/folders.js";
import {createFilterBar} from "./library/filterbar.js";
import {starClick, flagClick} from "./library/cells.js";
import {exportMenuItem} from "./export/presets.js";
import {confirmAndDeleteAssets, createVirtualCopies, duplicateAssets} from "../lib/fileops.js";
import {
  createMarksEntry, createKeywordsEntry, createCollectionEntry, createQuickCollectionEntry, marksActionLabel,
} from "../lib/history.js";

const CSS = "./static/modules/library.css";
const FOLDERS_CSS = "./static/modules/library/folders.css";
const PREFS_KEY = "okphotos.library.prefs";
const MARK_CHUNK = 50000; // API.md 4.5: 1 to 50,000 ids or items per request
const SORTS = [
  {value: "captured_at:asc", label: "Capture time ↑"}, {value: "captured_at:desc", label: "Capture time ↓"},
  {value: "name:asc", label: "File name ↑"}, {value: "name:desc", label: "File name ↓"},
  {value: "rating:desc", label: "Stars ↓"}, {value: "rating:asc", label: "Stars ↑"},
  {value: "imported_at:desc", label: "Imported ↓"}, {value: "imported_at:asc", label: "Imported ↑"},
];

// Survives leaving and re-entering the module (an ES module is loaded once).
const kept = {state: null, selection: null, quick: null};
let instance = null;

function safeSessionStorage() {
  try { return globalThis.sessionStorage || null; } catch { return null; }
}

export default {
  async mount(root, ctx) {
    instance = createLibrary(root, ctx);
    await instance.start();
  },
  unmount() {
    instance?.dispose();
    instance = null;
  },
  developHash() { return instance?.developHash(); },
  developHandoff(id) { return instance?.developHandoff?.(id) ?? null; },
  onRoute(route) { instance?.onRoute(route); },
};

function loadPrefs() {
  try { return {size: 180, bar: false, left: true, right: true, ...JSON.parse(localStorage.getItem(PREFS_KEY) || "{}")}; } catch { return {size: 180, bar: false, left: true, right: true}; }
}

function cssReady(href) {
  const link = [...document.querySelectorAll("link[rel=stylesheet]")].find((l) => l.getAttribute("href") === href);
  if (!link || link.sheet) return Promise.resolve();
  return new Promise((resolve) => { link.addEventListener("load", resolve, {once: true}); link.addEventListener("error", resolve, {once: true}); setTimeout(resolve, 3000); });
}

function createLibrary(root, ctx) {
  const api = ctx.api;
  const prefs = loadPrefs();
  const savePrefs = () => { try { localStorage.setItem(PREFS_KEY, JSON.stringify(prefs)); } catch { /* private mode */ } };
  const fmt = (k) => ctx.keys.format(k);

  // ---- state -------------------------------------------------------------------------------------
  const handoffId = ctx.route?.handoff?.from === "develop" && Number.isInteger(ctx.route.handoff.id) && ctx.route.handoff.id > 0
    ? ctx.route.handoff.id : null;
  let pendingHandoffId = handoffId;
  let state = initialState(ctx.route, {handoffId});
  const selection = kept.selection || new M.Selection();
  kept.selection = selection;
  const quick = ctx.quick || kept.quick || new M.QuickCollection(safeSessionStorage());
  kept.quick = quick;
  const inQuick = (id) => quick.has(id);
  const browserHistory = globalThis.history;
  const isMac = fmt("Mod+A").startsWith("⌘");
  let lastHash = null;
  let lastActiveIndex = 0;
  let disposed = false;
  let fsActive = false;
  let fsBrowser = false;
  let fsExiting = false;
  let fsMoved = false;
  let fsReturnFocus = null;
  let compare = {select: null, candidate: null};
  let folders = {folders: [], total: 0};
  let savedFilters = [];
  let collections = [];
  let keywords = [];
  let loadError = null;
  let draggingAssets = null;
  let dragGhost = null;
  let latestStatus = ctx.store.get().status || null;
  const canWarmPreviews = () => isPreviewRootConfigured(latestStatus);
  const metrics = {filter: [], marks: [], lastRepaint: null};

  function initialState(route, {handoffId: hId = null} = {}) {
    const hasParams = route?.params && [...route.params.keys()].length > 0;
    if ((!hasParams || hId != null) && kept.state) {
      const s = M.cloneState(kept.state);
      const v = String(route?.path || "").split("/")[0];
      if (M.VIEWS.includes(v)) s.view = v;
      if (hId != null) s.id = hId;
      return s;
    }
    return M.stateFromRoute(route);
  }

  // ---- data --------------------------------------------------------------------------------------
  const source = new AssetSource(api, {onItems: (changed) => {
    if (state.view === "grid") grid.repaint(changed);
    else {
      film.repaint(changed);
      viewer.repaint(changed);
    }
    if (fsActive) fsViewer.repaint(changed);
    if (changed.has(selection.active) || state.view === "loupe" || state.view === "compare" || fsActive) warmNearby();
    checkReady();
  }});

  const thumbURL = (a) => api.thumbURL(a);
  const previewURL = (a) => api.previewURL(a);

  const nearby = previewWarmer({delayMs: 75, max: 2, readyMax: 8});
  let lastDir = 1; // +1 forward, -1 backward: orders next/prev prefetch in travel direction
  const settledPreview = {loupe: null, fs: null, compare: null};
  const assetKey = (a) => (a ? `${a.id}:${a.sha}:${a.edit_rev}` : null);

  function activePreviewUrl() {
    const id = !fsActive && state.view === "compare" ? compare.candidate : selection.active;
    const a = id == null ? null : source.get(id);
    return a && a.kind !== "video" ? previewURL(a) : null;
  }

  function nearbyCandidateIds() {
    const active = selection.active;
    if (active == null) return [];
    if (fsActive && state.view === "survey") {
      const ids = surveyIds();
      const i = ids.indexOf(active);
      if (i < 0) return [];
      return [ids[i + lastDir], ids[i - lastDir], ids[i + 2 * lastDir]].filter((x) => x != null && x !== active);
    }
    if (fsActive || state.view === "loupe") {
      const i = source.indexOf(active);
      if (i < 0) return [];
      return [source.ids[i + lastDir], source.ids[i - lastDir], source.ids[i + 2 * lastDir]].filter((x) => x != null && x !== active);
    }
    if (state.view === "compare") {
      const cand = compare.candidate;
      if (cand == null) return [];
      const ids = source.ids;
      const start = source.indexOf(cand);
      if (start < 0) return [];
      const stepFrom = (from, d) => {
        let j = from + d;
        while (j >= 0 && j < ids.length && ids[j] === compare.select) j += d;
        return j >= 0 && j < ids.length ? ids[j] : null;
      };
      const first = stepFrom(start, lastDir);
      const opp = stepFrom(start, -lastDir);
      const second = first != null ? stepFrom(source.indexOf(first), lastDir) : null;
      return [first, opp, second].filter((x) => x != null && x !== cand && x !== compare.select);
    }
    if (state.view === "grid") return [active];
    return [];
  }

  function isCurrentPreviewSettled() {
    if (fsActive) {
      const a = selection.active == null ? null : source.get(selection.active);
      return Boolean(a && settledPreview.fs === assetKey(a));
    }
    if (state.view === "loupe") {
      const a = selection.active == null ? null : source.get(selection.active);
      return Boolean(a && settledPreview.loupe === assetKey(a));
    }
    if (state.view === "compare") {
      const a = compare.candidate == null ? null : source.get(compare.candidate);
      return Boolean(a && settledPreview.compare === assetKey(a));
    }
    return state.view === "grid";
  }

  function warmNearby() {
    const ids = nearbyCandidateIds();
    if (!ids.length) {
      nearby.pause();
      return;
    }
    // Just like Develop's first-frame gate, wait until the current photo's full preview
    // has settled before prefetching neighbour previews so speculative work never competes.
    if (!isCurrentPreviewSettled()) {
      nearby.pause({preserve: activePreviewUrl()});
      return;
    }
    const delay = !fsActive && state.view === "grid" ? 180 : 75;
    const urls = ids.map((id) => {
      const a = source.get(id);
      return a && a.kind !== "video" ? previewURL(a) : null;
    });
    nearby.update(urls, {delayMs: delay, preserve: activePreviewUrl()});
  }

  // ---- DOM ---------------------------------------------------------------------------------------
  const grid = createGrid({
    source, selection, thumbURL, inQuick, api, canWarm: canWarmPreviews,
    onClick: (id, index, e) => clickPhoto(id, e),
    onOpen: (id) => { selection.single(id); setView("loupe"); },
    onAct: (id, act, n) => cellAct(id, act, n),
    onContext: (id, e) => cellMenu(id, e),
    onDragStart: (id, e) => startAssetDrag(id, e, {selectUnselected: true}),
    onDragEnd: () => endAssetDrag(),
  });
  const film = createFilmstrip({
    source, selection, thumbURL, inQuick, api, canWarm: canWarmPreviews,
    onClick: (id, index, e) => clickPhoto(id, e),
    onOpen: (id) => { selection.single(id); setView("loupe"); },
    onAct: (id, act, n) => cellAct(id, act, n),
    onContext: (id, e) => cellMenu(id, e, {fromFilmstrip: true}),
    onDragStart: (id, e) => startAssetDrag(id, e, {selectUnselected: true}),
    onDragEnd: () => endAssetDrag(),
  });
  const viewer = createViewer({
    source, selection, thumbURL, previewURL, inQuick, api, canWarm: canWarmPreviews,
    previewCache: nearby,
    onSettled: (kind, a) => {
      if (kind === "loupe" && a?.id === selection.active) {
        settledPreview.loupe = assetKey(a);
        if (!fsActive && state.view === "loupe") warmNearby();
      } else if (kind === "compare" && a?.id === compare.candidate) {
        settledPreview.compare = assetKey(a);
        if (!fsActive && state.view === "compare") warmNearby();
      }
    },
    onAct: (id, act, n) => cellAct(id, act, n),
    onPick: (id, role) => {
      if (state.view === "compare") compare.focus = role;
      selection.active = id;
      if (state.view !== "survey") selection.ids.add(id);
      afterMove({reveal: false});
    },
    onDragStart: (id, e) => startAssetDrag(id, e, {selectUnselected: state.view !== "compare"}),
    onDragEnd: () => endAssetDrag(),
  });
  const fsViewer = createFullscreenViewer({
    source, thumbURL, previewURL, inQuick,
    previewCache: nearby,
    onSettled: (a) => {
      if (a?.id === selection.active) {
        settledPreview.fs = assetKey(a);
        if (fsActive) warmNearby();
      }
    },
    onAct: (id, act, n) => cellAct(id, act, n),
    onExit: () => exitFullscreen(),
  });

  const bar = createFilterBar({
    onChange: (patch) => setFilter(patch),
    onText: (q) => setFilter({q: q.trim()}),
    onToggleOff: () => toggleOff(),
    onToggleLock: () => toggleLock(),
    onClear: () => setFilter(M.emptyFilter()),
    onSave: () => saveCurrentFilter(),
  });

  let left;
  const folderCtl = createFolderController({
    api,
    ui: ctx.ui,
    getFolders: () => folders.folders,
    getLeft: () => left,
    onMutated: async ({affected}) => {
      await loadFolders();
      paintStatus();
      loadDetailSoon(true);
      if (affected > 0) {
        source.invalidateAll();
        reload({keep: true});
        loadFacetsSoon();
      }
    },
  });
  left = createLeftPanel({
    onSource: (src) => setSource(src),
    onRecursive: (on) => apply({...M.cloneState(state), recursive: on}),
    onSaved: (f) => applySaved(f),
    onSaveCurrent: () => saveCurrentFilter(),
    onSavedMenu: (f, at) => savedMenu(f, at),
    onCollectionMenu: (c, e) => collectionMenu(c, e),
    onQuickClear: () => clearQuick(),
    onQuickMenu: (e) => quickMenu(e),
    onCreateFolder: (parentId) => folderCtl.create(parentId),
    onRenameFolder: (f, name) => folderCtl.rename(f, name),
    onMoveFolder: (id, parentId) => folderCtl.move(id, parentId),
    onFolderMenu: (f, at) => folderCtl.menu(f, at),
    getDraggedAssets: () => draggingAssets,
    canDropAssets: (ids, targetFolderId) => canMoveAssetsToFolder(folders.folders, ids, targetFolderId, {
      getFolderId: (id) => source.get(id)?.folder_id ?? null,
      getCopyOf: (id) => source.get(id)?.copy_of ?? null,
      getStack: (id) => { const a = source.get(id); return a ? (a.stack || null) : undefined; },
      currentFolderId: state.folder,
      recursive: state.recursive,
    }),
    onDropAssets: (ids, targetFolderId) => moveAssetsToFolder(ids, targetFolderId),
  });
  const right = createRightPanel({
    onAddKeyword: (name) => keywordsChange({add: [name]}),
    onRemoveKeyword: (id) => keywordsChange({remove: [id]}),
    onKeywordFilter: (id) => setFilter({keyword: M.toggleValue(state.filter.keyword, id)}),
    onFolder: (id) => setSource({folder: id, collection: null}),
  });

  const leftPanel = sidebar(left.node, {side: "left", width: 250, min: 190, max: 440, storageKey: "okphotos.library.left", label: "Folders and collections"});
  const rightPanel = sidebar(right.node, {side: "right", width: 290, min: 220, max: 480, storageKey: "okphotos.library.right", label: "Metadata and keywords"});

  const viewSeg = segmented(M.VIEWS.map((v) => ({value: v, label: {grid: "Grid", loupe: "Loupe", compare: "Compare", survey: "Survey"}[v], glyph: v, keys: {grid: "G", loupe: "E", compare: "C", survey: "N"}[v]})),
    {value: state.view, label: "View", iconsOnly: true, onChange: (v) => setView(v)});
  const fullscreenBtn = iconButton("fullscreen", "Fullscreen photo view", () => toggleFullscreen(), {cls: "small lib-fullscreen-btn", keys: "F", pressed: false});
  const sortSel = select(SORTS, {value: state.sort, label: "Sort order", onChange: (v) => apply({...M.cloneState(state), sort: v})});
  sortSel.classList.add("lib-sort");
  const sizeRange = el("input.lib-size", {type: "range", min: "90", max: "420", step: "10", "aria-label": "Thumbnail size"});
  sizeRange.value = String(prefs.size);
  setTip(sizeRange, "Thumbnail size", "- / =");
  sizeRange.addEventListener("input", () => setThumbSize(Number(sizeRange.value)));
  const countNode = el("span.lib-count", {"aria-live": "polite"});
  const selNode = el("span.lib-selcount");
  const filterBtn = iconButton("filter", "Filter bar", () => toggleBar(), {cls: "small lib-filter-toggle", keys: "\\", pressed: prefs.bar});
  const filterBadge = el("span.lib-filter-badge");
  filterBtn.append(filterBadge);
  const leftBtn = iconButton("menu", "Left panel", () => togglePanel("left"), {cls: "small", keys: "F7", pressed: prefs.left});
  const rightBtn = iconButton("info", "Right panel", () => togglePanel("right"), {cls: "small", keys: "F8", pressed: prefs.right});
  const exportBtn = iconButton("upload", "Export the selection (or the view)", () => openExport(), {cls: "small lib-export", keys: "Mod+Shift+E"});
  const toolbar = el("div.lib-toolbar", leftBtn, viewSeg, fullscreenBtn, el("span.lib-tsep"), sortSel, el("span.lib-size-wrap", icon("grid"), sizeRange),
    el("span.lib-spacer"), selNode, countNode, exportBtn, filterBtn, rightBtn);

  const quickBarText = el("span.lib-quickbar-text");
  const quickRemoveBtn = button("Remove selected", () => removeQuickSelected(), {cls: "small lib-quickbar-remove", keys: "B", title: "Remove selected photos from Quick Collection (does not delete photos)"});
  const quickClearBtn = button("Clear", () => clearQuick(), {cls: "small quiet lib-quickbar-clear", title: "Clear Quick Collection (does not delete photos)"});
  const quickAllBtn = button("All photographs", () => setSource({folder: null, collection: null}), {cls: "small quiet lib-quickbar-all", title: "Switch back to All photographs"});
  const quickBar = el("div.lib-quickbar", {hidden: true, role: "region", "aria-label": "Quick Collection"},
    icon("collection"), quickBarText, el("span.lib-spacer"), quickRemoveBtn, quickClearBtn, quickAllBtn);

  const stage = el("div.lib-stage", grid.node, viewer.node);
  const errorNode = el("div.lib-error", {hidden: true});
  const center = el("div.lib-center", quickBar, bar.node, errorNode, stage, film.node);
  const body = el("div.lib-body", leftPanel, center, rightPanel);
  const node = el("div.lib", {dataset: {view: state.view}}, toolbar, body, fsViewer.node);

  // ---- route ---------------------------------------------------------------------------------------

  function writeHash({push = false} = {}) {
    const s = {...state, id: selection.active};
    const hash = M.routeHash(s);
    kept.state = M.cloneState(s);
    // "#library" (the module tab) is the default grid: no need to rewrite it.
    const here = location.hash === "#library" ? "#library/grid" : location.hash;
    if (hash === here || disposed) { lastHash = location.hash; return; }
    lastHash = hash;
    if (push) browserHistory.pushState(null, "", hash); else browserHistory.replaceState(null, "", hash);
  }
  let hashTimer = 0;
  const writeHashSoon = () => { clearTimeout(hashTimer); hashTimer = setTimeout(() => writeHash(), 150); };

  function onRoute(route) {
    if (route.hash === lastHash) return;
    clearTimeout(hashTimer);
    const next = initialState(route);
    if (next.id != null && next.id !== selection.active) selection.single(next.id);
    apply(next, {fromRoute: true});
  }

  // Moves to a new state: reloads the list when the query changed, switches the view, writes the URL.
  function apply(next, {fromRoute = false, push = false, t0 = performance.now(), keepActive = true} = {}) {
    pendingHandoffId = null;
    const prev = state;
    state = next;
    const queryChanged = M.apiQuery(prev) !== M.apiQuery(next) || !!prev.quick !== !!next.quick || source.query == null;
    paintChrome();
    if (prev.view !== next.view) showView();
    if (!fromRoute || location.hash !== M.routeHash({...state, id: selection.active})) writeHash({push: push && !fromRoute});
    if (queryChanged) {
      settledPreview.loupe = settledPreview.fs = settledPreview.compare = null;
      nearby.clear();
      // The grid first: facet counts are asked for once the cells in view are painted.
      clearTimeout(facetsTimer);
      facetsAfterReady = true;
      reload({keep: false, t0, keepActive});
    }
  }

  // ---- loading -------------------------------------------------------------------------------------

  let readyWait = null; // {t0, query, keep}: a list change waiting for its cells to be painted
  let loading = null;   // the reload in flight: {keep, t0, keepActive}
  async function reload({keep = true, t0 = performance.now(), keepActive = true} = {}) {
    // A refresh (an `assets` event) that lands while a filter change loads replaces its request
    // (latest wins), but must not turn it into a refresh: the new list still starts at the top
    // (or at the active photo) and counts as the filter change's repaint.
    if (keep && loading && !loading.keep) ({keep, t0, keepActive} = loading);
    const wantHandoff = pendingHandoffId;
    const me = loading = {keep, t0, keepActive};
    const query = M.apiQuery(state);
    let r;
    try {
      if (state.quick && quick.size === 0) {
        source.idsCtl?.abort();
        source.idsCtl = null;
        r = {ids: [], matched: 0, total: 0, query: "quick=1"};
      } else {
        const raw = await source.fetchIds(query, {quiet: true});
        if (state.quick) {
          const qcSet = new Set(quick.ids);
          const matchedIds = raw.ids.filter((id) => qcSet.has(id));
          if ((!M.filterActive(state.filter) || state.off) && !raw.truncated && matchedIds.length < quick.size) {
            const liveSet = new Set(matchedIds);
            quick.retain((id) => liveSet.has(id));
            paintQuickUI();
          }
          r = {ids: matchedIds, matched: matchedIds.length, total: quick.size, query: raw.query ? `quick=1&${raw.query}` : "quick=1", truncated: !!raw.truncated};
        } else {
          r = raw;
        }
      }
    } catch (err) {
      if (loading !== me) return;
      loading = null;
      if (wantHandoff != null) pendingHandoffId = null;
      if (err?.name === "AbortError" || disposed) return;
      facetsAfterReady = false;
      showError(err);
      return;
    }
    if (disposed || loading !== me) return;
    loading = null;
    if (wantHandoff != null) {
      pendingHandoffId = null;
      const restricted = state.folder != null || state.collection != null || state.quick || (M.filterActive(state.filter) && !state.off);
      if (restricted && !r.ids.includes(wantHandoff)) {
        state = {...M.defaultState(), view: state.view, sort: state.sort, id: wantHandoff};
        selection.single(wantHandoff);
        paintChrome();
        writeHash();
        return reload({keep: false, t0, keepActive: true});
      }
    }
    // Where the view is now (the user may have scrolled while the list was loading).
    const anchor = keep ? grid.anchor() : null;
    source.commit(r);
    showError(null);
    // On a refresh, a photo that left the list hands the active role to the one now in its place.
    const fallbackIdx = keep && selection.active != null ? Math.min(lastActiveIndex, source.count - 1) : -1;
    selection.retain((id) => source.has(id), fallbackIdx >= 0 ? source.ids[fallbackIdx] : null);
    if (state.view !== "grid" && selection.active == null && source.count) selection.single(source.ids[0]);
    if (keep) {
      grid.reset(anchor);
    } else {
      const idx = keepActive && selection.active != null ? source.indexOf(selection.active) : -1;
      grid.reset(null, {top: true, center: idx});
    }
    paintEmpty();
    if (state.view !== "grid") film.reset(selection.active == null ? -1 : source.indexOf(selection.active));
    loadDetailSoon();
    warmNearby();
    paintStatus();
    showView();
    if (fsActive) {
      if (!source.count || selection.active == null) exitFullscreen();
      else fsViewer.show(selection.active);
    }
    readyWait = {t0, query, keep};
    checkReady();
  }

  // The repaint is complete when every cell in view has its summary painted.
  function checkReady() {
    if (!readyWait) return;
    const g = grid.geometry;
    const top = grid.node.scrollTop;
    const r = M.visibleRange(top, grid.node.clientHeight, g, 0);
    if (fsActive) {
      if (selection.active != null && !source.fresh(selection.active)) return;
    } else if (state.view === "grid") {
      for (let i = r.first; i <= r.last; i++) if (!source.get(source.ids[i])) return;
    } else if (selection.active != null && !source.fresh(selection.active)) return;
    const w = readyWait;
    readyWait = null;
    requestAnimationFrame(() => {
      const ms = performance.now() - w.t0;
      metrics.lastRepaint = {ms, query: w.query, matched: source.matched, keep: w.keep};
      if (!w.keep) { metrics.filter.push(metrics.lastRepaint); if (metrics.filter.length > 50) metrics.filter.shift(); }
      node.dataset.repaintMs = ms.toFixed(1);
      node.dataset.ready = String(Date.now());
      if (facetsAfterReady) { facetsAfterReady = false; loadFacetsSoon(); }
    });
  }

  function showError(err) {
    loadError = err;
    errorNode.hidden = !err;
    if (!err) return;
    const notYet = err.code === "not_implemented";
    if (err.code === "no_library") {
      // First run: not an error. Say what to do and offer both ways to get a library.
      errorNode.replaceChildren(emptyState("library", "No library yet",
        "Set the three storage folders in Settings to start a new library, or restore a catalog backup.",
        el("button.primary", {type: "button", onclick: () => ctx.navigate("#settings")}, "Set storage folders"),
        el("button", {type: "button", onclick: () => ctx.navigate("#backup/restore")}, "Restore a backup")));
    } else {
      errorNode.replaceChildren(emptyState(notYet ? "pending" : "error",
        notYet ? "The Library endpoints are not available yet" : "The photo list could not be loaded",
        notYet ? `The daemon answers 501 for the library (work package ${err.data?.owner || "C2"}). Use ?mock=1 to work with the mock catalog.` : err.message,
        ...(notYet ? [] : [el("button", {type: "button", onclick: () => location.reload()}, "Reload")])));
    }
    grid.node.hidden = true;
    countNode.textContent = "–";
  }

  let facetsTimer = 0;
  let facetsCtl = null;
  let facetsAfterReady = false;
  function loadFacetsSoon() {
    clearTimeout(facetsTimer);
    if (!prefs.bar) return;
    facetsTimer = setTimeout(loadFacets, 120);
  }
  async function loadFacets() {
    facetsCtl?.abort();
    if (state.quick) { bar.setFacets(null); return; }
    const ctl = new AbortController();
    facetsCtl = ctl;
    try {
      // Facets use the filter even while it is switched off, so the bar still shows its counts.
      const r = await api.get(`/api/assets/facets${M.apiQuery({...state, off: false}, {sort: false})}`, {signal: ctl.signal, quiet: true});
      if (!ctl.signal.aborted && !disposed) bar.setFacets(r);
    } catch (err) {
      if (err?.name !== "AbortError" && !disposed) bar.setFacets(null);
    }
  }

  async function loadFolders() {
    try {
      folders = await api.get("/api/folders", {quiet: true, signal: ctx.signal});
      left.setFolders(folders);
      if (state.folder != null) left.reveal(state.folder);
      paintStatus();
    } catch (err) { if (err?.name !== "AbortError") left.setFolders({folders: [], total: null}); }
  }
  async function loadSaved() {
    try { savedFilters = (await api.get("/api/filters", {quiet: true, signal: ctx.signal})).filters; } catch { savedFilters = []; }
    paintChrome();
  }
  async function loadCollections() {
    try { collections = (await api.get("/api/collections", {quiet: true, signal: ctx.signal})).collections; } catch { collections = []; }
    left.setCollections(collections);
  }
  async function loadKeywords() {
    try { keywords = (await api.get("/api/keywords", {quiet: true, signal: ctx.signal})).keywords; } catch { keywords = []; }
    right.setKeywords(keywords, state.filter.keyword);
  }

  // Metadata of the active photo (detail form), fetched after the selection settles.
  let detailTimer = 0;
  let detailCtl = null;
  let detailId = null;
  function loadDetailSoon(force = false) {
    clearTimeout(detailTimer);
    const id = selection.active;
    if (!force && id === detailId) return;
    detailCtl?.abort();
    detailId = null;
    if (id == null) { right.setAsset(null); return; }
    detailTimer = setTimeout(() => loadDetail(id), 120);
  }
  async function loadDetail(id) {
    detailCtl?.abort();
    detailId = id;
    const ctl = new AbortController();
    detailCtl = ctl;
    try {
      const r = await api.get(`/api/assets/${id}`, {signal: ctl.signal, quiet: true});
      if (!ctl.signal.aborted && !disposed && id === selection.active) right.setAsset(r.asset, {targets: markTargets().length});
    } catch (err) {
      if (!ctl.signal.aborted && !disposed && id === selection.active) right.setAsset(null);
    }
  }

  // ---- painting ------------------------------------------------------------------------------------

  function paintChrome() {
    node.dataset.view = state.view;
    viewSeg.set(state.view);
    sortSel.value = state.sort;
    bar.set({filter: state.filter, off: state.off, lock: state.lock});
    const n = M.filterCount(state.filter);
    setText(filterBadge, n ? String(n) : "");
    filterBtn.classList.toggle("has-filter", n > 0);
    filterBtn.classList.toggle("filters-off", state.off && n > 0);
    const normal = M.normalQuery(state);
    const savedId = state.quick ? null : savedFilters.find((f) => M.normalQuery(f.query) === normal && (M.filterActive(state.filter) || state.sort !== M.DEFAULT_SORT))?.id ?? null;
    left.setCurrent({folder: state.folder, collection: state.collection, quick: state.quick, recursive: state.recursive, savedId});
    left.setSaved(savedFilters);
    right.setKeywords(keywords, state.filter.keyword);
    paintQuickUI();
    paintStatus();
  }

  function paintQuickUI() {
    left.setQuickCount(quick.size);
    quickBar.hidden = !state.quick;
    setText(quickBarText, `Quick Collection · ${plural(quick.size, "photo")} (temporary, session only)`);
    quickClearBtn.disabled = quick.size === 0;
    quickRemoveBtn.disabled = !state.quick || markTargets().length === 0;
  }

  function paintStatus() {
    if (loadError) return;
    paintSelection();
    const shown = source.matched;
    const total = source.total;
    countNode.replaceChildren(
      el("strong", count(shown)), el("span.muted", " of "), el("span", count(total)),
      el("span.muted", state.off && M.filterActive(state.filter) ? " · filters off" : shown !== total ? " shown" : ""));
    countNode.dataset.shown = String(shown ?? "");
    countNode.dataset.total = String(total ?? "");
    setTip(countNode, `${count(shown)} photos shown of ${count(total)} in ${sourceName()}${source.truncated ? " (list truncated at 1,000,000)" : ""}`);
  }

  function paintSelection() {
    const n = selection.size;
    setText(selNode, n > 1 ? `${count(n)} selected` : "");
    if (selection.active != null) lastActiveIndex = Math.max(0, source.indexOf(selection.active));
    node.dataset.active = selection.active ?? "";
    quickRemoveBtn.disabled = !state.quick || markTargets().length === 0;
  }

  function paintEmpty() {
    const filtered = M.filterActive(state.filter) && !state.off;
    if (state.quick && !filtered) {
      grid.setEmpty(emptyState("collection", "Quick Collection is empty",
        "Press B on selected photos in any folder to collect them here for this session.",
        button("Show all photographs", () => setSource({folder: null, collection: null}), {kind: "primary"})));
      return;
    }
    grid.setEmpty(emptyState(filtered ? "filter" : "image", filtered ? "No photos match the filter" : "No photos here",
      filtered ? `${count(source.total)} photos in ${sourceName()}; the filter hides all of them.` : "Import photos or choose another folder."));
  }

  function sourceName() {
    if (state.quick) return "Quick Collection";
    if (state.folder != null) return folders.folders.find((f) => f.id === state.folder)?.path || `folder ${state.folder}`;
    if (state.collection != null) return `collection ${collections.find((c) => c.id === state.collection)?.name || state.collection}`;
    return "the library";
  }

  function compareIds() {
    const ids = source.ids;
    if (compare.select == null || !source.has(compare.select)) compare.select = selection.active ?? ids[0] ?? null;
    if (compare.candidate == null || !source.has(compare.candidate) || compare.candidate === compare.select) {
      const others = [...selection.ids].filter((x) => x !== compare.select).sort((a, b) => source.indexOf(a) - source.indexOf(b));
      const i = source.indexOf(compare.select);
      compare.candidate = others[0] ?? ids[i + 1] ?? ids[i - 1] ?? null;
    }
    return [compare.select, compare.candidate];
  }

  function surveyIds() {
    let ids = [...selection.ids].filter((id) => source.has(id)).sort((a, b) => source.indexOf(a) - source.indexOf(b));
    if (ids.length < 2) {
      const i = Math.max(0, source.indexOf(selection.active));
      ids = source.ids.slice(i, i + 4);
    }
    return ids.slice(0, 48);
  }

  function showView() {
    const v = state.view;
    node.dataset.view = v;
    const hideGrid = v !== "grid" || !!loadError;
    grid.node.hidden = hideGrid;
    viewer.node.hidden = v === "grid";
    const enteringFilm = film.node.hidden && v !== "grid";
    film.node.hidden = v === "grid";
    if (hideGrid) grid.suspend();
    if (v === "grid") { film.suspend(); viewer.reset(); settledPreview.loupe = settledPreview.compare = null; grid.update({immediateWarm: true}); return; }
    if (selection.active == null && source.count) {
      // The view shows the first photo: make it the active one everywhere (metadata, filmstrip).
      selection.single(source.ids[0]);
      film.repaint();
      paintStatus();
      loadDetailSoon();
    }
    if (enteringFilm) film.reset(source.indexOf(selection.active));
    if (v === "loupe") viewer.show("loupe", [selection.active], selection.active);
    else if (v === "compare") viewer.show("compare", compareIds(), selection.active);
    else viewer.show("survey", surveyIds(), selection.active);
  }

  function setView(v, {push = true} = {}) {
    if (!M.VIEWS.includes(v)) return;
    if (fsActive) exitFullscreen({restoreFocus: false});
    if (v === "compare") { compare = {select: selection.active, candidate: null, focus: "select"}; }
    if (v === state.view) { showView(); return; }
    viewer.reset();
    settledPreview.loupe = settledPreview.compare = null;
    apply({...M.cloneState(state), view: v}, {push});
    warmNearby();
    requestAnimationFrame(() => {
      if (disposed || state.view !== v) return;
      if (v === "grid") grid.scrollToIndex(source.indexOf(selection.active));
      else film.reveal(source.indexOf(selection.active));
    });
    (v === "grid" ? grid.node : viewer.node).focus({preventScroll: true});
  }

  // ---- fullscreen photo view (F / top-left icon) -------------------------------------------------

  function enterFullscreen() {
    if (fsActive || disposed) return;
    if (!source.count) {
      ctx.ui.toast({kind: "info", id: "lib-fullscreen", title: "No photo to view", timeout: 1500});
      return;
    }
    if (selection.active == null) {
      selection.single(source.ids[0]);
      paintSelection();
      loadDetailSoon();
    }
    fsReturnFocus = document.activeElement;
    fsMoved = false;
    fsActive = true;
    fsBrowser = false;
    fsExiting = false;
    node.dataset.fullscreen = "1";
    node.dataset.fullscreenMode = "fallback";
    fullscreenBtn.setAttribute("aria-pressed", "true");
    fsViewer.node.hidden = false;
    fsViewer.show(selection.active);
    warmNearby();
    fsViewer.node.focus({preventScroll: true});
    const target = document.documentElement;
    if (document.fullscreenEnabled !== false && typeof target?.requestFullscreen === "function" && !document.fullscreenElement) {
      try {
        Promise.resolve(target.requestFullscreen()).then(() => {
          if (disposed || !fsActive) {
            if (document.fullscreenElement && typeof document.exitFullscreen === "function") {
              Promise.resolve(document.exitFullscreen()).catch(() => {});
            }
            return;
          }
          if (document.fullscreenElement) {
            fsBrowser = true;
            node.dataset.fullscreenMode = "browser";
          }
        }).catch(() => {
          if (!disposed && fsActive) node.dataset.fullscreenMode = "fallback";
        });
      } catch {
        node.dataset.fullscreenMode = "fallback";
      }
    }
  }

  function exitFullscreen({fromBrowser = false, restoreFocus = true} = {}) {
    if (!fsActive) return;
    fsActive = false;
    const hadBrowser = fsBrowser;
    fsBrowser = false;
    fsViewer.node.hidden = true;
    fsViewer.reset();
    settledPreview.fs = null;
    delete node.dataset.fullscreen;
    delete node.dataset.fullscreenMode;
    fullscreenBtn.setAttribute("aria-pressed", "false");
    if (!fromBrowser && hadBrowser && document.fullscreenElement && typeof document.exitFullscreen === "function") {
      fsExiting = true;
      Promise.resolve(document.exitFullscreen()).catch(() => {}).finally(() => { fsExiting = false; });
    }
    const idx = selection.active == null ? -1 : source.indexOf(selection.active);
    if (state.view === "compare" && fsMoved && selection.active != null && selection.active !== compare.select) {
      compare.candidate = selection.active;
      selection.ids = new Set([compare.select, compare.candidate].filter((x) => x != null));
    }
    if (state.view === "grid") {
      grid.repaintSelection();
      if (fsMoved && idx >= 0) grid.scrollToIndex(idx);
    } else {
      showView();
      film.repaintSelection();
      if (fsMoved && idx >= 0) film.reveal(idx);
    }
    warmNearby();
    paintSelection();
    if (restoreFocus && !disposed) {
      const target = (fsReturnFocus && fsReturnFocus.isConnected && !fsReturnFocus.closest("[hidden]"))
        ? fsReturnFocus
        : (state.view === "grid" ? grid.node : viewer.node);
      target.focus({preventScroll: true});
    }
    fsReturnFocus = null;
    fsMoved = false;
  }

  function toggleFullscreen() {
    if (fsActive) exitFullscreen();
    else enterFullscreen();
  }

  function onFullscreenChange() {
    if (disposed) return;
    if (document.fullscreenElement) {
      if (fsActive) { fsBrowser = true; node.dataset.fullscreenMode = "browser"; }
      return;
    }
    if (fsActive && fsBrowser && !fsExiting) {
      fsBrowser = false;
      exitFullscreen({fromBrowser: true});
    }
  }
  document.addEventListener("fullscreenchange", onFullscreenChange);

  // ---- selection and navigation -------------------------------------------------------------------

  function clickPhoto(id, e) {
    const prevIdx = selection.active != null ? source.indexOf(selection.active) : -1;
    const nextIdx = source.indexOf(id);
    if (prevIdx >= 0 && nextIdx >= 0 && nextIdx !== prevIdx) lastDir = nextIdx < prevIdx ? -1 : 1;
    selection.click(id, {shift: e.shiftKey, mod: isMac ? e.metaKey : e.ctrlKey}, source.ids, (x) => source.indexOf(x));
    if (state.view === "compare") { compare.candidate = id === compare.select ? compare.candidate : id; }
    afterMove({reveal: false});
  }

  function afterMove({reveal = true} = {}) {
    const idx = source.indexOf(selection.active);
    if (fsActive) fsViewer.show(selection.active);
    if (state.view === "grid") {
      grid.repaintSelection();
      if (reveal && !fsActive) grid.scrollToIndex(idx);
    } else {
      if (!fsActive) showView();
      film.repaintSelection();
      if (reveal && !fsActive) film.reveal(idx);
    }
    warmNearby();
    paintSelection();
    loadDetailSoon();
    writeHashSoon();
  }

  function move(delta, {extend = false} = {}) {
    const n = source.count;
    if (!n) return;
    if (delta !== 0) lastDir = delta < 0 ? -1 : 1;
    if (fsActive) {
      fsMoved = true;
      if (state.view === "survey") {
        const ids = surveyIds();
        const i = ids.indexOf(selection.active);
        const next = ids[Math.max(0, Math.min(ids.length - 1, (i < 0 ? 0 : i) + delta))];
        selection.active = next;
        return afterMove({reveal: false});
      }
      const cur = selection.active != null ? source.indexOf(selection.active) : -1;
      const idx = cur < 0 ? 0 : Math.max(0, Math.min(n - 1, cur + delta));
      selection.moveTo(source.ids[idx], {extend: false}, source.ids, (x) => source.indexOf(x));
      return afterMove({reveal: false});
    }
    if (state.view === "compare") return compareMove(delta);
    if (state.view === "survey") {
      const ids = surveyIds();
      const i = ids.indexOf(selection.active);
      const next = ids[Math.max(0, Math.min(ids.length - 1, (i < 0 ? 0 : i) + delta))];
      selection.active = next;
      return afterMove({reveal: false});
    }
    const cur = selection.active != null ? source.indexOf(selection.active) : -1;
    const idx = cur < 0 ? 0 : Math.max(0, Math.min(n - 1, cur + delta));
    selection.moveTo(source.ids[idx], {extend}, source.ids, (x) => source.indexOf(x));
    afterMove();
  }

  function compareMove(delta) {
    if (delta !== 0) lastDir = delta < 0 ? -1 : 1;
    compareIds();
    const ids = source.ids;
    let i = source.indexOf(compare.candidate);
    do { i += delta; } while (ids[i] === compare.select);
    if (i < 0 || i >= ids.length) return;
    compare.candidate = ids[i];
    selection.active = compare.candidate;
    selection.ids = new Set([compare.select, compare.candidate]);
    afterMove();
  }
  function compareSwap(promote) {
    compareIds();
    if (compare.candidate == null) return;
    const {select: s, candidate: c} = compare;
    if (promote) {
      compare.select = c;
      const i = source.indexOf(c);
      compare.candidate = source.ids[i + 1] ?? source.ids[i - 1] ?? null;
    } else {
      compare.select = c;
      compare.candidate = s;
    }
    selection.active = compare.select;
    selection.ids = new Set([compare.select, compare.candidate].filter((x) => x != null));
    afterMove();
  }

  function selectAll() {
    selection.all(source.ids);
    afterMove({reveal: false});
    ctx.ui.toast({kind: "info", id: "lib-select", title: `${count(source.count)} photos selected`, timeout: 1500});
  }

  // ---- drag photos to folders --------------------------------------------------------------------

  function clearDragGhost() {
    dragGhost?.remove();
    dragGhost = null;
  }

  function startAssetDrag(id, e, {selectUnselected = true} = {}) {
    if (selectUnselected && !selection.has(id)) {
      selection.single(id);
      afterMove({reveal: false});
    }
    const ids = draggedAssetIds(selection, id, (x) => source.indexOf(x));
    if (!ids.length) { e.preventDefault(); return; }
    draggingAssets = ids;
    const dragSet = new Set(ids);
    grid.setDragging(dragSet);
    film.setDragging(dragSet);
    if (e.dataTransfer) {
      e.dataTransfer.effectAllowed = "move";
      e.dataTransfer.setData(ASSET_DRAG_MIME, JSON.stringify(ids));
      const label = ids.length === 1 ? (source.get(ids[0])?.name || `photo ${ids[0]}`) : plural(ids.length, "photo");
      e.dataTransfer.setData("text/plain", label);
      if (typeof e.dataTransfer.setDragImage === "function") {
        clearDragGhost();
        dragGhost = el("div.lib-drag-ghost", icon("image"), el("span", `Move ${plural(ids.length, "photo")}`));
        document.body.append(dragGhost);
        try { e.dataTransfer.setDragImage(dragGhost, 12, 12); } catch { /* synthetic event */ }
        setTimeout(clearDragGhost, 0);
      }
    }
  }

  function endAssetDrag() {
    draggingAssets = null;
    clearDragGhost();
    grid.setDragging(null);
    film.setDragging(null);
    left.clearDropState();
  }

  async function moveAssetsToFolder(ids, targetFolderId) {
    endAssetDrag();
    if (!ids.length || targetFolderId == null) return;
    // Omit virtual copies whose master is also in `ids`: MoveAssets automatically moves a master's
    // virtual copies with it, so chunking cannot split a master and its virtual copy across requests.
    const idSet = new Set(ids);
    const payloadIds = ids.filter((id) => {
      const masterId = source.get(id)?.copy_of;
      return !(masterId && idSet.has(masterId));
    });
    if (!payloadIds.length) return;
    const target = folders.folders.find((f) => f.id === targetFolderId);
    const moved = [];
    try {
      for (let k = 0; k < payloadIds.length; k += MARK_CHUNK) {
        const chunk = payloadIds.slice(k, k + MARK_CHUNK);
        const r = await api.post("/api/assets/move", {ids: chunk, folder_id: targetFolderId}, {quiet: true});
        if (Array.isArray(r?.assets)) moved.push(...r.assets);
      }
    } catch (err) {
      const msg = err?.message || "Could not move photos.";
      ctx.ui.toast({kind: "error", id: "lib-move-assets", title: "Could not move photos", message: msg, timeout: 4000});
      throw err;
    }
    if (disposed) return;
    const movedIds = moved.length ? moved.map((a) => a.id) : ids;
    if (movedIds.length <= 500) source.invalidate(movedIds);
    else source.invalidateAll();
    await Promise.all([loadFolders(), reload({keep: true})]);
    if (disposed) return;
    loadFacetsSoon();
    loadDetailSoon(true);
    left.reveal(targetFolderId);
    const destLabel = target ? `“${target.path}”` : `folder ${targetFolderId}`;
    ctx.ui.toast({
      kind: "success",
      id: "lib-move-assets",
      title: `Moved ${plural(movedIds.length, "photo")} to ${destLabel}`,
      message: "Stored files move on the roots when storage sync runs.",
      timeout: 2600,
    });
  }

  const onWindowDragEnd = () => { if (draggingAssets) endAssetDrag(); };
  window.addEventListener("dragend", onWindowDragEnd);

  // ---- marks ----------------------------------------------------------------------------------------

  let markQueue = Promise.resolve();

  function markTargets() {
    if (fsActive) return selection.active == null ? [] : [selection.active];
    return selection.targets(state.view);
  }

  const MARK_FIELDS = ["rating", "flag", "label", "want_tier", "pending", "meta_rev", "tier", "damaged"];
  const pickFields = (a) => Object.fromEntries(MARK_FIELDS.filter((k) => a[k] !== undefined).map((k) => [k, a[k]]));

  function repaintMarks(ids) {
    const set = new Set(ids);
    if (state.view === "grid") grid.repaint(set);
    else { film.repaint(set); viewer.repaint(set); }
    if (fsActive) fsViewer.repaint(set);
  }

  // Applies a marks write to `ids` at once (prediction), then sends it and reconciles with the
  // server's answer. Requests go out one after another, and each write reserves a slot in the
  // global session history so cross-module undo/redo stays strictly chronological.
  function mark(write, {ids = markTargets(), advance = false} = {}) {
    if (!ids.length) { ctx.ui.toast({kind: "info", id: "lib-nothing", title: "No photo selected", timeout: 1500}); return Promise.resolve(); }
    const t0 = performance.now();
    const before = new Map();
    for (const id of ids) {
      const a = source.get(id);
      if (!a) continue;
      before.set(id, pickFields(a));
      source.override(id, M.predictMarks(a, write));
    }
    repaintMarks(ids);
    metrics.marks.push({paintMs: performance.now() - t0});
    if (metrics.marks.length > 50) metrics.marks.shift();
    if (advance && ctx.keys.capsLock && ids.length === 1) move(1);
    const afterOp = ctx.history.currentOp();
    const slot = ctx.history.reserve();
    const job = markQueue.then(async () => {
      await afterOp;
      const beforeItems = [];
      const afterItems = [];
      let failed = false;
      for (let k = 0; k < ids.length; k += MARK_CHUNK) {
        const chunk = ids.slice(k, k + MARK_CHUNK);
        try {
          const r = await api.post("/api/assets/marks", {ids: chunk, ...write});
          for (const a of r.assets) {
            source.settle(a.id, pickFields(a));
            before.delete(a.id);
            const p = a.prev;
            if (p && (p.rating !== a.rating || p.flag !== a.flag || p.label !== a.label)) {
              beforeItems.push({id: a.id, rating: p.rating, flag: p.flag, label: p.label});
              afterItems.push({id: a.id, rating: a.rating, flag: a.flag, label: a.label});
            }
          }
        } catch {
          failed = true;
          for (const id of chunk) { if (before.has(id)) { source.settle(id, before.get(id)); before.delete(id); } }
        }
      }
      for (const [id, f] of before) source.settle(id, f); // ids the server did not list
      if (beforeItems.length) {
        slot.commit(createMarksEntry({
          api,
          history: ctx.history,
          label: marksActionLabel(write, beforeItems.length),
          before: beforeItems,
          after: afterItems,
        }));
      } else {
        slot.cancel();
      }
      if (disposed) return !failed;
      repaintMarks(ids);
      if (selection.active != null && ids.includes(selection.active)) loadDetailSoon(true);
      return !failed;
    });
    markQueue = job.catch(() => false);
    return job;
  }

  function cellAct(id, act, n) {
    const a = source.get(id);
    if (!a) return;
    if (act === "star") mark({rating: starClick(a, n)}, {ids: [id]});
    else if (act === "flag") mark({flag: flagClick(a)}, {ids: [id]});
  }

  function labelKey(color) {
    const ids = markTargets();
    const assets = ids.map((id) => source.get(id)).filter(Boolean);
    mark({label: M.labelToggle(assets, color)}, {ids, advance: true});
  }

  // ---- filters --------------------------------------------------------------------------------------

  function setFilter(patch) {
    const t0 = performance.now();
    const s = M.cloneState(state);
    s.filter = {...s.filter, ...patch};
    if (patch.rating !== undefined) s.filter.rating = patch.rating;
    // Changing a condition while filters are off switches them on (what you see is what you set).
    s.off = false;
    apply(s, {t0});
  }

  function setSource({folder = null, collection = null, quick: isQuick = false}) {
    const s = M.changeSource(state, {folder, collection, quick: isQuick});
    apply(s, {keepActive: false});
    if (folder != null) left.reveal(folder);
  }

  // ---- Quick Collection (B, temporary, session-scoped) -------------------------------------------

  function repaintQuick(ids = null) {
    grid.repaintSelection();
    film.repaintSelection();
    const set = ids ? new Set(ids) : null;
    viewer.repaint(set);
    if (fsActive) fsViewer.repaint(set);
  }

  function ensureQuickCatalog() {
    if (quick.catalogKey) return;
    const st = ctx.store.get();
    if (st.status) quick.setCatalog(M.catalogKey(st.status, st.mode));
  }

  function recordQuick(action, changed, {cleared = false} = {}) {
    if (!changed?.length) return;
    ctx.history.push(createQuickCollectionEntry({quick, history: ctx.history, action, ids: changed, cleared}));
  }

  function toggleQuick(ids = markTargets()) {
    const ordered = [...new Set(ids)].sort((a, b) => source.indexOf(a) - source.indexOf(b));
    if (!ordered.length) {
      ctx.ui.toast({kind: "info", id: "lib-nothing", title: "No photo selected", timeout: 1500});
      return;
    }
    ensureQuickCatalog();
    const res = quick.toggle(ordered);
    paintQuickUI();
    repaintQuick(res.changed);
    if (res.action === "add") {
      recordQuick("add", res.changed);
      ctx.ui.toast({kind: "info", id: "lib-quick", title: res.changed.length === 1 ? "Added to Quick Collection" : `Added ${count(res.changed.length)} photos to Quick Collection`, message: `${plural(res.count, "photo")} in Quick Collection`, timeout: 1800});
    } else if (res.action === "remove") {
      recordQuick("remove", res.changed);
      ctx.ui.toast({kind: "info", id: "lib-quick", title: res.changed.length === 1 ? "Removed from Quick Collection" : `Removed ${count(res.changed.length)} photos from Quick Collection`, message: `${plural(res.count, "photo")} in Quick Collection`, timeout: 1800});
    }
    if (state.quick) reload({keep: true});
  }

  function removeQuickSelected() {
    const ids = markTargets();
    if (!ids.length) return;
    ensureQuickCatalog();
    const res = quick.remove(ids);
    if (!res.changed.length) return;
    recordQuick("remove", res.changed);
    paintQuickUI();
    repaintQuick(res.changed);
    ctx.ui.toast({kind: "info", id: "lib-quick", title: res.changed.length === 1 ? "Removed from Quick Collection" : `Removed ${count(res.changed.length)} photos from Quick Collection`, message: "Photos stay in your library.", timeout: 2000});
    if (state.quick) reload({keep: true});
  }

  function clearQuick() {
    ensureQuickCatalog();
    const prevIds = quick.ids;
    const n = quick.clear();
    if (!n) return;
    recordQuick("remove", prevIds, {cleared: true});
    paintQuickUI();
    repaintQuick();
    ctx.ui.toast({kind: "info", id: "lib-quick", title: `Cleared Quick Collection (${plural(n, "photo")})`, message: "Photos stay in your library.", timeout: 2200});
    if (state.quick) reload({keep: false});
  }

  function quickMenu(e) {
    const ids = selection.targets("grid");
    const addable = ids.filter((id) => !quick.has(id));
    const removable = ids.filter((id) => quick.has(id));
    ctx.ui.contextMenu(e, [
      {label: "Show Quick Collection", glyph: "collection", run: () => setSource({quick: true})},
      {label: `Add ${count(addable.length)} selected`, glyph: "plus", disabled: !addable.length, run: () => { ensureQuickCatalog(); const r = quick.add(addable); recordQuick("add", r.changed); paintQuickUI(); repaintQuick(r.changed); if (state.quick) reload({keep: true}); }},
      {label: `Remove ${count(removable.length)} selected`, glyph: "minus", disabled: !removable.length, run: () => { ensureQuickCatalog(); const r = quick.remove(removable); recordQuick("remove", r.changed); paintQuickUI(); repaintQuick(r.changed); if (state.quick) reload({keep: true}); }},
      "-",
      {label: "Clear Quick Collection", glyph: "x", disabled: quick.size === 0, run: () => clearQuick()},
    ], {label: "Quick Collection"});
  }

  function syncCatalog(status, mode) {
    const key = M.catalogKey(status, mode);
    if (!quick.setCatalog(key)) return;
    paintQuickUI();
    repaintQuick();
    if (state.quick && !disposed) reload({keep: false});
  }

  function toggleOff() {
    apply({...M.cloneState(state), off: !state.off});
    ctx.ui.toast({kind: "info", id: "lib-filters", title: state.off ? "Filters off" : "Filters on", message: state.off ? `${fmt("Mod+L")} turns them back on.` : "", timeout: 1600});
  }
  function toggleLock() {
    apply({...M.cloneState(state), lock: !state.lock});
  }

  function toggleBar(show = !prefs.bar) {
    prefs.bar = show;
    savePrefs();
    bar.node.hidden = !show;
    filterBtn.setAttribute("aria-pressed", String(show));
    if (show) loadFacetsSoon();
    requestAnimationFrame(() => grid.layout());
  }

  function togglePanel(side, show = !prefs[side]) {
    prefs[side] = show;
    savePrefs();
    (side === "left" ? leftPanel : rightPanel).hidden = !show;
    (side === "left" ? leftBtn : rightBtn).setAttribute("aria-pressed", String(show));
  }

  function setThumbSize(px) {
    prefs.size = grid.setSize(px);
    sizeRange.value = String(prefs.size);
    savePrefs();
    if (selection.active != null) grid.scrollToIndex(source.indexOf(selection.active));
  }

  function applySaved(f) {
    const s = M.stateFromQuery(f.query, state);
    s.view = state.view;
    s.lock = state.lock;
    s.off = false;
    apply(s, {keepActive: false});
  }

  async function saveCurrentFilter() {
    if (!M.filterActive(state.filter) && state.sort === M.DEFAULT_SORT) {
      ctx.ui.toast({kind: "info", id: "lib-save", title: "Nothing to save", message: "Set a filter or a sort order first.", timeout: 2500});
      return;
    }
    const query = M.savedQuery(state);
    const name = await ctx.ui.prompt({
      title: "Save filter", label: "Name", message: `Saves ${query || "the sort order"} as a saved filter (library-wide).`, confirmLabel: "Save",
      validate: (v) => (!v.trim() ? "Enter a name." : [...v.trim()].length > 100 ? "At most 100 characters." : null),
      submit: async (v) => { await api.post("/api/filters", {name: v.trim(), query}, {quiet: true}); },
    });
    if (name == null) return;
    await loadSaved();
    ctx.ui.toast({kind: "success", id: "lib-save", title: `Saved filter “${name.trim()}”`, timeout: 2200});
  }

  function savedMenu(f, at) {
    ctx.ui.contextMenu(at, [
      {label: "Apply", glyph: "filter", run: () => applySaved(f)},
      {label: "Update with the current filter", glyph: "refresh", run: async () => {
        await api.post("/api/filters", {id: f.id, name: f.name, query: M.savedQuery(state)});
        await loadSaved();
      }},
      {label: "Rename…", glyph: "edit", run: async () => {
        const name = await ctx.ui.prompt({title: "Rename saved filter", label: "Name", value: f.name, confirmLabel: "Rename",
          validate: (v) => (!v.trim() ? "Enter a name." : null),
          submit: async (v) => { await api.post("/api/filters", {id: f.id, name: v.trim(), query: f.query}, {quiet: true}); }});
        if (name != null) await loadSaved();
      }},
      "-",
      {label: "Delete…", glyph: "trash", danger: true, run: async () => {
        if (!(await ctx.ui.confirm({title: "Delete saved filter?", message: `“${f.name}” is removed. Photos are not affected.`, confirmLabel: "Delete", destructive: true}))) return;
        await api.del(`/api/filters/${f.id}`);
        await loadSaved();
      }},
    ], {label: `Saved filter ${f.name}`});
  }

  function collectionMenu(c, e) {
    const ids = selection.targets("grid");
    ctx.ui.contextMenu(e, [
      {label: "Show", glyph: "collection", run: () => setSource({collection: c.id})},
      {label: `Add ${count(ids.length)} selected`, glyph: "plus", disabled: !ids.length, run: () => collectionAssets(c, {add: ids})},
      {label: `Remove ${count(ids.length)} selected`, glyph: "minus", disabled: !ids.length, run: () => collectionAssets(c, {remove: ids})},
    ], {label: `Collection ${c.name}`});
  }
  async function collectionAssets(c, body) {
    const afterOp = ctx.history.currentOp();
    const slot = ctx.history.reserve();
    try {
      await afterOp;
      let memberSet = new Set();
      try {
        const cur = await api.get(`/api/assets/ids?collection=${c.id}&stacks=expand`, {quiet: true});
        memberSet = new Set(cur?.ids || []);
      } catch { /* fall back to requested ids if pre-read fails */ }
      const addedIds = [...new Set(body.add || [])].filter((id) => !memberSet.has(id));
      const removedIds = [...new Set(body.remove || [])].filter((id) => memberSet.has(id));
      const r = await api.post(`/api/collections/${c.id}/assets`, body);
      if (((r.added || 0) + (r.removed || 0) > 0) && (addedIds.length || removedIds.length)) {
        slot.commit(createCollectionEntry({
          api,
          history: ctx.history,
          collectionId: c.id,
          collectionName: c.name,
          addedIds,
          removedIds,
        }));
      } else {
        slot.cancel();
      }
      if (!disposed) {
        ctx.ui.toast({kind: "success", title: `${c.name}: ${r.added ? `${count(r.added)} added` : `${count(r.removed)} removed`}`, timeout: 2200});
        loadCollections();
        loadDetailSoon(true);
        if (state.collection === c.id) reload({keep: true});
      }
    } catch {
      slot.cancel();
    }
  }

  async function keywordsChange(body) {
    const ids = markTargets();
    if (!ids.length) return;
    const afterOp = ctx.history.currentOp();
    const slot = ctx.history.reserve();
    try {
      await afterOp;
      const kwList = (await api.get("/api/keywords", {quiet: true}).catch(() => ({keywords}))).keywords || [];
      if (body.add?.length) {
        const rawName = String(body.add[0] || "").trim();
        if (!rawName) { slot.cancel(); return; }
        const existing = kwList.find((k) => String(k.name).toLowerCase() === rawName.toLowerCase()) || null;
        let memberSet = new Set();
        if (existing) {
          const cur = await api.get(`/api/assets/ids?keyword=${existing.id}&stacks=expand`, {quiet: true}).catch(() => null);
          memberSet = new Set(cur?.ids || []);
        }
        const changedIds = ids.filter((id) => !memberSet.has(id));
        const r = await api.post("/api/assets/keywords", {ids, add: [rawName]});
        const canonicalName = r.keywords?.[0]?.name || existing?.name || rawName;
        if (changedIds.length) {
          slot.commit(createKeywordsEntry({api, history: ctx.history, op: "add", keywordName: canonicalName, assetIds: changedIds}));
        } else {
          slot.cancel();
        }
      } else if (body.remove?.length) {
        const kwId = body.remove[0];
        const existing = kwList.find((k) => k.id === kwId) || keywords.find((k) => k.id === kwId) || null;
        let memberSet = new Set();
        const cur = await api.get(`/api/assets/ids?keyword=${kwId}&stacks=expand`, {quiet: true}).catch(() => null);
        memberSet = new Set(cur?.ids || []);
        const changedIds = ids.filter((id) => memberSet.has(id));
        const r = await api.post("/api/assets/keywords", {ids, remove: [kwId]});
        const canonicalName = r.keywords?.[0]?.name || existing?.name || null;
        if (changedIds.length && canonicalName) {
          slot.commit(createKeywordsEntry({api, history: ctx.history, op: "remove", keywordName: canonicalName, assetIds: changedIds}));
        } else {
          slot.cancel();
        }
      } else {
        slot.cancel();
      }
      if (!disposed) {
        loadDetailSoon(true);
        loadKeywords();
      }
    } catch {
      slot.cancel();
    }
  }

  async function deletePhotos(ids = markTargets()) {
    const unique = [...new Set((ids || []).filter((n) => Number.isSafeInteger(n) && n > 0))];
    if (!unique.length) return;
    try {
      const res = await confirmAndDeleteAssets({api, ui: ctx.ui, ids: unique});
      if (res.cancelled || disposed) return;
      const gone = new Set(res.ids);
      if (quick.size) {
        const inQ = [...gone].filter((id) => quick.has(id));
        if (inQ.length) {
          quick.remove(inQ);
          paintQuickUI();
        }
      }
      source.invalidateAll();
      await Promise.all([reload({keep: true}), loadFolders()]);
      loadFacetsSoon();
      loadDetailSoon(true);
    } catch {
      /* api.js already reported the error toast */
    }
  }

  async function virtualCopyPhotos(ids = markTargets()) {
    const unique = [...new Set((ids || []).filter((n) => Number.isSafeInteger(n) && n > 0))];
    if (!unique.length) return;
    try {
      const created = await createVirtualCopies({api, ui: ctx.ui, ids: unique});
      if (!created?.length || disposed) return;
      if (state.quick) {
        quick.add(created.map((a) => a.id));
        paintQuickUI();
      }
      source.invalidateAll();
      await Promise.all([reload({keep: true}), loadFolders()]);
      if (created.length === 1 && source.has(created[0].id)) {
        selection.single(created[0].id);
        afterMove({reveal: true});
      }
      loadFacetsSoon();
      loadDetailSoon(true);
    } catch {
      /* api.js already reported the error toast */
    }
  }

  async function duplicatePhotos(ids = markTargets()) {
    const unique = [...new Set((ids || []).filter((n) => Number.isSafeInteger(n) && n > 0))];
    if (!unique.length) return;
    try {
      const created = await duplicateAssets({api, ui: ctx.ui, ids: unique});
      if (!created?.length || disposed) return;
      if (state.quick) {
        quick.add(created.map((a) => a.id));
        paintQuickUI();
      }
      source.invalidateAll();
      await Promise.all([reload({keep: true}), loadFolders()]);
      if (created.length === 1 && source.has(created[0].id)) {
        selection.single(created[0].id);
        afterMove({reveal: true});
      }
      loadFacetsSoon();
      loadDetailSoon(true);
    } catch {
      /* api.js already reported the error toast */
    }
  }

  function cellMenu(id, e, {fromFilmstrip = false} = {}) {
    if (!selection.has(id)) {
      selection.single(id);
      if (fromFilmstrip && state.view === "compare") {
        compare.candidate = id === compare.select ? compare.candidate : id;
      }
      afterMove({reveal: false});
    }
    const a = source.get(id);
    const ids = fromFilmstrip ? selection.targets("grid") : markTargets();
    ctx.ui.contextMenu(e, [
      {label: "Open in loupe", glyph: "loupe", keys: "E", disabled: fromFilmstrip && state.view === "loupe" && selection.active === id, run: () => {
        if (selection.active !== id) { selection.active = id; afterMove({reveal: false}); }
        setView("loupe");
      }},
      {label: "Open in Develop", glyph: "develop", keys: "D", disabled: a?.develop && !a.develop.ok, run: () => {
        if (selection.active !== id) { selection.active = id; afterMove({reveal: false}); }
        ctx.navigate("#develop");
      }},
      "-",
      exportMenuItem(ctx, {ids, openDialog: () => openExport(ids)}),
      "-",
      {label: "Create virtual copy", glyph: "layers", keys: fmt("Mod+'"), run: () => virtualCopyPhotos(ids)},
      {label: "Duplicate", glyph: "copy", run: () => duplicatePhotos(ids)},
      "-",
      {label: "Flag as pick", glyph: "flag", keys: "P", run: () => mark({flag: "pick"}, {ids})},
      {label: "Flag as reject", glyph: "reject", keys: "X", run: () => mark({flag: "reject"}, {ids})},
      {label: "Remove flag", glyph: "dot", keys: "U", run: () => mark({flag: "none"}, {ids})},
      "-",
      ...collections.slice(0, 8).map((c) => ({label: `Add to ${c.name}`, glyph: "collection", run: () => collectionAssets(c, {add: ids})})),
      {label: "Show its folder", glyph: "folder", disabled: !a, run: () => setSource({folder: a.folder_id})},
      "-",
      {label: "Delete…", glyph: "trash", danger: true, keys: "Backspace", run: () => deletePhotos(ids)},
    ], {label: "Photo"});
  }

  // Export (WP-D6): the photos marks apply to, or everything the view shows (sent as a filter,
  // or by explicit ids when viewing Quick Collection).
  function openExport(idsOverride = null) {
    const sel = idsOverride ?? markTargets();
    if (state.quick) {
      const viewIds = [...source.ids];
      import("./export/dialog.js").then((x) => x.openExport(ctx, {
        from: "library", ids: sel.length ? sel : viewIds, viewIds, filter: null, filterCount: viewIds.length,
      }));
      return;
    }
    const filter = M.apiQuery(state).replace(/^\?/, "");
    import("./export/dialog.js").then((x) => x.openExport(ctx, {from: "library", ids: sel, filter, filterCount: source.count}));
  }

  function developHash() {
    clearTimeout(hashTimer);
    writeHash(); // Back must restore even a move made inside the debounce window.
    return M.developHash(state, selection, source);
  }

  function developHandoff(targetId = null) {
    const id = Number.isInteger(targetId) && targetId > 0 ? targetId : selection.active;
    if (id == null) return null;
    const asset = source.get(id);
    const summaries = [];
    const seen = new Set();
    const add = (a) => {
      if (!a || seen.has(a.id)) return;
      seen.add(a.id);
      summaries.push({...a});
    };
    if (asset) add(asset);
    const idx = source.indexOf(id);
    if (idx >= 0) {
      const lo = Math.max(0, idx - 6);
      const hi = Math.min(source.ids.length - 1, idx + 12);
      for (let i = lo; i <= hi; i++) add(source.get(source.ids[i]));
    }
    return {id, asset: asset ? {...asset} : null, summaries};
  }

  // ---- keys ------------------------------------------------------------------------------------------

  const reg = (keys, label, group, run, extra = {}) => ctx.keys.register({keys, label, group, run, ...extra});
  reg("G", "Grid view", "Views", () => setView("grid"));
  reg("E", "Loupe view", "Views", () => setView("loupe"));
  reg("C", "Compare view", "Views", () => setView("compare"));
  reg("N", "Survey view", "Views", () => setView("survey"));
  reg("F", "Fullscreen photo view", "Views", () => toggleFullscreen(), {repeat: false});
  reg("Enter", "Loupe ↔ grid", "Views", () => setView(state.view === "grid" ? "loupe" : "grid"));
  reg("Esc", "Exit fullscreen or back to the grid", "Views", () => { if (fsActive) exitFullscreen(); else setView("grid"); }, {when: () => fsActive || state.view !== "grid"});
  reg("D", "Open the photo in Develop", "Views", () => ctx.navigate("#develop"));
  reg("B", "Add or remove from Quick Collection", "Quick Collection", () => toggleQuick(), {repeat: false});
  reg("P", "Flag as pick", "Marks", () => mark({flag: "pick"}, {advance: true}));
  reg("X", "Flag as reject", "Marks", () => mark({flag: "reject"}, {advance: true}));
  reg("U", "Remove flag", "Marks", () => mark({flag: "none"}, {advance: true}));
  reg("0", "Clear stars (the pick stays)", "Marks", () => mark({rating: 0}, {advance: true}));
  reg(["1", "2", "3", "4", "5"], "Set 1–5 stars (picks)", "Marks", (e, combo) => mark({rating: Number(combo)}, {advance: true}));
  reg("[", "Lower stars by one", "Marks", () => mark({rating_delta: -1}, {advance: true}));
  reg("]", "Raise stars by one (picks)", "Marks", () => mark({rating_delta: 1}, {advance: true}));
  reg(["6", "7", "8", "9"], "Label red, yellow, green, blue (again: clear)", "Marks", (e, combo) => labelKey(M.LABEL_KEYS[combo]));
  reg("Mod+Z", "Undo the last mark or edit", "Marks", () => { ctx.history.undo(); });
  reg(isMac ? ["Mod+Shift+Z", "Ctrl+Y", "Mod+Y"] : ["Mod+Shift+Z", "Ctrl+Y"], "Redo", "Marks", () => { ctx.history.redo(); });
  reg("\\", "Show or hide the filter bar", "Filters", () => { if (fsActive) exitFullscreen({restoreFocus: false}); toggleBar(); });
  reg("Mod+L", "Filters on or off", "Filters", () => toggleOff(), {allowInInput: true});
  reg("Mod+F", "Text search", "Filters", () => { if (fsActive) exitFullscreen({restoreFocus: false}); toggleBar(true); bar.focusText(); }, {allowInInput: true});
  reg("Left", "Previous photo", "Navigation", () => move(-1));
  reg("Right", "Next photo", "Navigation", () => move(1));
  reg("Up", "Row up (compare: candidate becomes select)", "Navigation", () => (fsActive ? move(-1) : state.view === "grid" ? move(-grid.cols) : state.view === "compare" ? compareSwap(true) : move(-1)));
  reg("Down", "Row down (compare: swap)", "Navigation", () => (fsActive ? move(1) : state.view === "grid" ? move(grid.cols) : state.view === "compare" ? compareSwap(false) : move(1)));
  reg("Shift+Left", "Extend the selection left", "Navigation", () => move(-1, {extend: state.view === "grid"}));
  reg("Shift+Right", "Extend the selection right", "Navigation", () => move(1, {extend: state.view === "grid"}));
  reg("Shift+Up", "Extend the selection up", "Navigation", () => move(-grid.cols, {extend: true}), {when: () => state.view === "grid"});
  reg("Shift+Down", "Extend the selection down", "Navigation", () => move(grid.cols, {extend: true}), {when: () => state.view === "grid"});
  reg("Home", "First photo", "Navigation", () => move(-source.count));
  reg("End", "Last photo", "Navigation", () => move(source.count));
  reg("PageUp", "Page up", "Navigation", () => move(-grid.cols * grid.rowsPerPage));
  reg("PageDown", "Page down", "Navigation", () => move(grid.cols * grid.rowsPerPage));
  reg("Mod+A", "Select all", "Selection", () => selectAll());
  reg(["Mod+D", "Mod+Shift+A"], "Select none (keep the active photo)", "Selection", () => { selection.single(selection.active); afterMove({reveal: false}); });
  reg(["=", "+"], "Larger thumbnails", "View", () => setThumbSize(grid.size + 30));
  reg("-", "Smaller thumbnails", "View", () => setThumbSize(grid.size - 30));
  reg("F7", "Show or hide the left panel", "View", () => togglePanel("left"));
  reg("F8", "Show or hide the right panel", "View", () => togglePanel("right"));
  reg("Mod+Shift+E", "Export the selection (or the view)…", "Export", () => openExport());
  reg("Mod+'", "Create virtual copy", "Photos", () => virtualCopyPhotos());
  reg(["Backspace", "Delete"], "Delete selected photo(s)… (asks first)", "Photos", () => deletePhotos(), {repeat: false});

  // ---- events ----------------------------------------------------------------------------------------

  let summaryTimer = 0;
  let refreshTimer = 0;
  let refreshFolders = false;
  function refreshSoon({foldersToo = false} = {}) {
    refreshFolders ||= foldersToo;
    clearTimeout(refreshTimer);
    refreshTimer = setTimeout(() => {
      const f = refreshFolders;
      refreshFolders = false;
      reload({keep: true});
      loadFacetsSoon();
      if (f) loadFolders();
      loadDetailSoon(true);
    }, 250);
  }
  ctx.events.on("assets", (d) => {
    if (Array.isArray(d.ids)) {
      source.invalidate(d.ids);
      if (d.reason === "edit" || d.reason === "thumbs") {
        grid.invalidateWarm(d.ids);
        film.invalidateWarm(d.ids);
        viewer.invalidateWarm(d.ids);
      }
    } else {
      source.invalidateAll();
      if (d.reason === "edit" || d.reason === "thumbs" || d.reason === "restore") {
        grid.invalidateWarm(null);
        film.invalidateWarm(null);
        viewer.invalidateWarm(null);
        if (d.reason === "restore") {
          settledPreview.loupe = settledPreview.fs = settledPreview.compare = null;
          nearby.clear();
        }
      }
    }
    if (!M.needsListRefresh(state, d.reason)) {
      // SSE echoes local writes but may also carry remote changes. Revalidate only
      // requested summaries, never discard the index, scroll anchor or selection.
      clearTimeout(summaryTimer);
      summaryTimer = setTimeout(() => {
        if (state.view === "grid") grid.update();
        else { film.update(); showView(); }
      }, 100);
      if (d.reason !== "thumbs") {
        loadFacetsSoon();
        if (!d.ids || d.ids.includes(selection.active)) loadDetailSoon(true);
      }
      return;
    }
    if (d.reason === "keywords") loadKeywords();
    if (d.reason === "collections") loadCollections();
    refreshSoon({foldersToo: ["import", "trash", "move", "restore", "copy", "duplicate"].includes(d.reason)});
  });
  let foldersTimer = 0;
  ctx.events.on("folders", () => { clearTimeout(foldersTimer); foldersTimer = setTimeout(loadFolders, 300); });
  ctx.events.on("reconnect", () => {
    source.invalidateAll();
    refreshSoon({foldersToo: true});
    loadSaved();
    loadCollections();
    loadKeywords();
  });

  ctx.onCleanup(ctx.history.registerHost("library", {
    onMarksApplied(assets) {
      if (disposed || !Array.isArray(assets) || !assets.length) return;
      const ids = [];
      for (const a of assets) {
        ids.push(a.id);
        const fields = pickFields(a);
        const cur = source.get(a.id);
        if (cur) source.put({...cur, ...fields});
        else source.invalidate([a.id]);
      }
      repaintMarks(ids);
      loadFacetsSoon();
      if (selection.active != null && ids.includes(selection.active)) loadDetailSoon(true);
      if (M.needsListRefresh(state, "marks")) refreshSoon();
    },
    onKeywordsChanged(ids) {
      if (disposed) return;
      loadKeywords();
      if (selection.active != null && (!ids || ids.includes(selection.active))) loadDetailSoon(true);
      if (!state.off && state.filter.keyword.length) refreshSoon();
    },
    onCollectionChanged(collectionId, ids) {
      if (disposed) return;
      loadCollections();
      if (selection.active != null && (!ids || ids.includes(selection.active))) loadDetailSoon(true);
      if (state.collection === collectionId) refreshSoon();
    },
    onQuickChanged(changedIds = null) {
      if (disposed) return;
      paintQuickUI();
      repaintQuick(changedIds);
      if (state.quick) reload({keep: true});
    },
    onDevelopEditChanged(ids) {
      if (disposed || !Array.isArray(ids) || !ids.length) return;
      source.invalidate(ids);
      grid.invalidateWarm(ids);
      film.invalidateWarm(ids);
      viewer.invalidateWarm(ids);
      if (ids.some((id) => source.has(id))) {
        if (state.view === "grid") grid.update();
        else { film.update(); showView(); }
      }
      if (selection.active != null && ids.includes(selection.active)) loadDetailSoon(true);
      if (M.needsListRefresh(state, "edit")) refreshSoon();
    },
  }));

  let lastWarmReady = canWarmPreviews();
  function syncStatus(status, mode) {
    latestStatus = status || null;
    syncCatalog(status, mode);
    const warmReady = canWarmPreviews();
    if (warmReady !== lastWarmReady) {
      lastWarmReady = warmReady;
      grid.onWarmConfigChange();
      film.onWarmConfigChange();
      viewer.onWarmConfigChange();
    }
  }
  const offStatus = ctx.store.select((s) => s.status, (st) => {
    syncStatus(st, ctx.store.get().mode);
  });
  ctx.onCleanup(offStatus);

  // ---- lifecycle -------------------------------------------------------------------------------------

  async function start() {
    ctx.css(CSS);
    ctx.css(FOLDERS_CSS);
    await Promise.all([cssReady(CSS), cssReady(FOLDERS_CSS)]);
    if (disposed) return;
    root.append(node);
    ctx.setTitle("Library");
    bar.node.hidden = !prefs.bar;
    leftPanel.hidden = !prefs.left;
    rightPanel.hidden = !prefs.right;
    grid.setSize(prefs.size);
    const st0 = ctx.store.get();
    const loadCatalog = st0.status
      ? (syncStatus(st0.status, st0.mode), Promise.resolve())
      : api.get("/api/status", {quiet: true, signal: ctx.signal}).then((st) => {
          if (!disposed && st) syncStatus(st, ctx.store.get().mode);
        }).catch(() => {});
    if (state.quick && !quick.catalogKey) {
      await loadCatalog;
      if (disposed) return;
    }
    if (state.id != null) {
      if (selection.has(state.id)) selection.active = state.id;
      else selection.single(state.id);
    }
    paintChrome();
    showView();
    writeHash();
    await Promise.all([loadCatalog, loadFolders(), loadSaved(), loadCollections(), loadKeywords(), reload({keep: false})]);
    if (disposed) return;
    loadFacetsSoon();
    loadDetailSoon(true);
    (state.view === "grid" ? grid.node : viewer.node).focus({preventScroll: true});
    // Test and debug hook (tests/ui/library.smoke.mjs).
    globalThis.okphotosLibrary = {
      get state() { return M.cloneState(state); }, selection, source, grid, film, viewer, nearby, metrics, quick,
      get fullscreen() { return fsActive; },
      get undoDepth() { return ctx.history.undoCount; },
      markQueue: () => markQueue.then(() => ctx.history.settled()),
    };
  }

  function dispose() {
    disposed = true;
    document.removeEventListener("fullscreenchange", onFullscreenChange);
    window.removeEventListener("dragend", onWindowDragEnd);
    endAssetDrag();
    if (fsActive) exitFullscreen({restoreFocus: false});
    kept.state = M.cloneState({...state, id: selection.active});
    clearTimeout(hashTimer);
    clearTimeout(refreshTimer);
    clearTimeout(foldersTimer);
    clearTimeout(facetsTimer);
    clearTimeout(detailTimer);
    facetsCtl?.abort();
    detailCtl?.abort();
    clearTimeout(summaryTimer);
    nearby.clear();
    film.dispose();
    viewer.dispose();
    fsViewer.dispose();
    source.dispose();
    grid.dispose();
    if (globalThis.okphotosLibrary?.source === source) delete globalThis.okphotosLibrary;
  }

  return {start, dispose, onRoute, developHash, developHandoff};
}
