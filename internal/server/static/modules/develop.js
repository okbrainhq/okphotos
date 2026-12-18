// modules/develop.js - the Develop module (WP-D3): canvas, panels, histogram, before/after, WB
// picker, crop tool, copy/paste/sync, presets, history, edit persistence (docs/API.md 6,
// docs/PARAMS.md). The parts live in modules/develop/*.js; this file holds the state and wires
// them to the API, the keyboard and the route.
//
// Route: #develop?id=<asset>[&ids=<id,id,…>][&<scope and filter params of API.md 3>]
//   id      the photo to develop. Without it the module shows its start page (a few photos to
//           pick from and the WP-00 chart), or the photo developed last in this tab.
//   ids     the Library selection: the filmstrip, Left/Right, and the targets of Sync.
//   folder, recursive, rating, flag, … , sort
//           without ids: the filmstrip lists GET /api/assets with these (the Library's current
//           filter). With neither, the filmstrip shows the photo's folder.
//
// State flow: a control changes `S.params` (the full document, PARAMS.md 1) and asks for a
// render. While a slider or a pan is dragged, renders are interactive (half resolution, never
// cancelling the one in flight); on release a full-quality render follows, the step goes into
// the history and the canonical document goes to the saver (debounced PUT with base_rev).
import {el, setText} from "../lib/dom.js";
import {icon} from "../lib/icons.js";
import {iconButton, segmented, sidebar, setTip, spinner, contextMenu} from "../lib/components.js";
import {
  PARAM, GROUPS, GROUP_NAMES, GROUP_LABELS, LAYER_LIMITS, LAYER_NEUTRAL_DEFAULTS,
  clone, fullParams, canonical, stripLayers, getPath, setPath, wbValues, pasteGroups, changedGroups,
  beforeParams, check, sameParams, sameTreatment, withTreatment,
  isLocalParamKey, layersOf, nextLayerName, createLayer, layerNeutralDefaults, utf8ByteLength, clampEditLabel,
} from "./develop/schema.js";
import * as G from "./develop/geometry.js";
import {docStrokeStats} from "./develop/mask.js";
import {createHistory} from "./develop/history.js";
import {createLatestWins} from "./develop/scheduler.js";
import {createSaver} from "./develop/saver.js";
import {createView} from "./develop/view.js";
import {createCropTool} from "./develop/crop-tool.js";
import {createBrushTool} from "./develop/brush-tool.js";
import {buildLayers} from "./develop/layers.js";
import {buildPanels} from "./develop/panels.js";
import {histogramView} from "./develop/histogram.js";
import {buildLeft} from "./develop/left.js";
import {buildFilmstrip, createStripLoader, createStripSelection, createPreviewPreloader} from "./develop/filmstrip.js";
import {isPreviewRootConfigured} from "../lib/img-scheduler.js";
import {chooseGroups, presetDialog, DEFAULT_COPY_GROUPS} from "./develop/dialogs.js";
import {chartCard} from "./develop/chart.js";
import {exportMenuItem} from "./export/presets.js";
import {confirmAndDeleteAssets, createVirtualCopies, duplicateAssets} from "../lib/fileops.js";
import {
  createDevelopEditEntry, executeDevelopPaste, executeDevelopReset, sameEditDoc,
} from "../lib/history.js";

const FILTER_KEYS = ["folder", "recursive", "stacks", "trashed", "rating", "flag", "label", "tier", "pending", "camera", "lens", "kind", "edited", "damaged", "from", "to", "iso", "focal", "aperture", "keyword", "collection", "q", "sort"];
const CLIPBOARD_KEY = "okphotos.develop.clipboard";
const LOG_MAX = 2000;
const now = () => performance.now();

// Module-level: survives leaving and re-entering Develop (not a reload).
let lastPhoto = null;   // {id, search}: what #develop without an id goes back to
let aspectId = "free";
let portrait = false;
let current = null;     // the mounted instance
let localSessionSeq = 0;
const orphans = new Set(); // savers of photos left with an unsaved edit; they retry until saved
const pendingCloses = new Map(); // assetId -> Set<Promise> of in-flight /api/develop/close requests
const flushRegistered = new WeakSet();

async function flushOrphanAsset(assetId) {
  for (const s of [...orphans]) {
    if (s.assetId === assetId) await Promise.race([s.flush(), new Promise((r) => setTimeout(r, 5000))]);
  }
}
function hasOrphanAsset(assetId) {
  for (const s of orphans) if (s.assetId === assetId) return true;
  return false;
}
function trackClose(assetId, promise) {
  if (assetId == null) return;
  let set = pendingCloses.get(assetId);
  if (!set) { set = new Set(); pendingCloses.set(assetId, set); }
  set.add(promise);
  promise.finally(() => {
    set.delete(promise);
    if (!set.size) pendingCloses.delete(assetId);
  });
}
async function waitPendingClose(assetId) {
  while (pendingCloses.has(assetId)) {
    await Promise.all([...pendingCloses.get(assetId)]);
  }
}

function loadClipboard() {
  try { return JSON.parse(localStorage.getItem(CLIPBOARD_KEY) || "null"); } catch { return null; }
}

// Debug and test hook (like globalThis.okphotosMock): state, request log, frame timings.
const debug = {
  requests: [], paints: [], timings: [], histograms: [], saves: [], errors: [], opens: [],
  get state() { return current?.state() ?? null; },
  push(list, item) { const a = debug[list]; a.push(item); if (a.length > LOG_MAX) a.splice(0, a.length - LOG_MAX); },
  reset() { for (const k of ["requests", "paints", "timings", "histograms", "saves", "errors", "opens"]) debug[k].length = 0; },
};
globalThis.okDevelop = debug;

export default {
  async mount(root, ctx) {
    current = createDevelop(root, ctx);
    debug.instance = current;
    await current.start();
  },
  async unmount() {
    const c = current;
    current = null;
    debug.instance = null;
    if (c) await c.stop();
  },
  libraryHash(target) { return current?.libraryHash?.(target) ?? null; },
  onRoute(route) { return current?.route(route); },
};

function createDevelop(root, ctx) {
  const api = ctx.api;
  ctx.css("./static/modules/develop.css");
  let clipboard = loadClipboard();

  const S = {
    route: ctx.route,
    id: null, asset: null, open: null, session: null, caps: null, sha: null,
    defaults: null, params: null, reset: false, W: 1, H: 1,
    history: null, localSessionId: null, saver: null, saved: [],
    tool: null, draft: null, angleBase: null,
    selectedLayer: -1,
    brush: {erase: false, size: 0.1, feather: 0.5, overlay: true},
    inspectMask: false,
    before: false, clipping: false,
    paintedSeq: -1, lastFinalKey: null, baseState: null,
    loadToken: 0, mode: "empty", switching: false, selection: [],
    stopped: false, presets: null,
  };

  const activeLayer = () => {
    const list = layersOf(S.params);
    return S.selectedLayer >= 0 && S.selectedLayer < list.length ? list[S.selectedLayer] : null;
  };
  const isMaskOverlayVisible = () => !S.before && !!activeLayer()
    && ((S.tool === "brush" && S.brush.overlay) || (S.tool !== "brush" && S.inspectMask));

  // ---- layout ---------------------------------------------------------------------------------
  const view = createView({onViewChange: (o) => onViewChange(o), onPick: (x, y) => pickWB(x, y)});
  const cropTool = createCropTool(view, {
    getDraft: () => S.draft || {crop: S.params.crop, rotate: S.params.rotate, flip_h: S.params.flip_h},
    getSize: () => ({W: S.W, H: S.H}),
    getRatio: () => cropRatio(),
    onChange: (crop, o) => onCropDraft(crop, o),
  });
  const brushTool = createBrushTool(view, {
    getParams: () => S.params,
    getSize: () => ({W: S.W, H: S.H}),
    getLayer: () => activeLayer(),
    getBrush: () => S.brush,
    getBudget: () => docStrokeStats(S.params),
    onStrokeStart: () => { if (S.before) { setBefore(false); requestRender(); requestHistogram(); } },
    onStroke: (stroke) => onBrushStroke(stroke),
    onLimit: (reason) => onBrushLimit(reason),
  });
  const hist = histogramView({onToggleClipping: () => toggleClipping()});
  const layersUI = buildLayers({
    onAdd: () => addBrushLayer(),
    onSelect: (idx) => selectLayer(idx),
    onToggleVisible: (idx) => toggleLayerVisible(idx),
    onStartBrush: (idx) => startBrush(idx),
    onFinishBrush: () => finishBrush(),
    onRename: (idx) => renameLayer(idx),
    onDelete: (idx) => deleteLayer(idx),
    onResetAdjustments: (idx) => resetLayerAdjustments(idx),
    onBrushChange: (patch) => updateBrush(patch),
    onToggleInspectOverlay: () => toggleMaskOverlay(),
  });
  const panels = buildPanels({
    params: () => activeLayer()?.adjustments || S.params,
    baseParams: () => S.params,
    defaults: () => (activeLayer() ? LAYER_NEUTRAL_DEFAULTS : (S.defaults || fullParams(null))),
    baseDefaults: () => S.defaults || fullParams(null),
    onSelectBase: () => selectLayer(-1),
    onParam: (key, value, o) => onParam(key, value, o),
    onPanelReset: (panel, keys, title) => resetPanel(panel, keys, title),
    onTreatment(source, label) {
      if (!canSingleEdit() || activeLayer() || sameTreatment(S.params, source)) return;
      if (S.before) setBefore(false);
      S.params = withTreatment(S.params, source);
      S.reset = sameParams(S.params, S.defaults);
      commit(label);
    },
    onPickWB: () => togglePicker(),
    crop: {
      toggle: () => toggleCrop(),
      done: () => commitCrop(),
      cancel: () => cancelCrop(),
      rotate: (dir) => rotateBy(dir),
      flip: () => flip(),
      aspect: (id) => setAspectId(id),
      portrait: () => { portrait = !portrait; setAspectId(aspectId); },
      reset: () => resetCrop(),
    },
  });
  const left = buildLeft({
    onUndo: () => undo(), onRedo: () => redo(), onHistory: (i) => goHistory(i), onSavedHistory: (s) => restoreSaved(s),
    onPreset: (p) => applyPreset(p), onPresetMenu: (p, at) => presetMenu(p, at), onSavePreset: () => savePreset(),
    onCopy: () => copySettings(), onPaste: () => pasteSettings(), onSync: () => syncSettings(), onReset: () => resetAll(),
  });
  const stripSel = createStripSelection();
  let latestStatus = ctx.store?.get?.().status || null;
  const canWarmPreviews = () => isPreviewRootConfigured(latestStatus);
  const previewPreloader = createPreviewPreloader({delayMs: 90, max: 2, readyMax: 8});
  let dragging = false;
  let priorityTimer = 0;
  let deferredTimer = 0;
  let deferredFollowup = null;
  let activeOpenRec = null;

  function activePreviewUrl() {
    const a = S.asset || (S.id != null ? strip.get(S.id) : null);
    if (a?.sha && a.edit_rev != null && a.kind !== "video") return api.previewURL(a);
    if (S.open?.sha && S.open.edit_rev != null) return api.previewURL(S.open);
    return null;
  }

  function warmUpcomingPreviews(upcomingIds, {id: activeId, dir = 1, order = []} = {}) {
    if (S.stopped || dragging || S.mode === "empty" || S.mode === "loading") return;
    if (S.mode === "edit" && S.paintedSeq < 0) return;
    const at = activeId != null ? order.indexOf(activeId) : -1;
    const step = dir < 0 ? -1 : 1;
    const candidates = [...(upcomingIds || [])];
    if (at >= 0) {
      for (const offset of [step, 2 * step, -step, 3 * step]) {
        const nid = order[at + offset];
        if (nid != null && nid !== activeId && !candidates.includes(nid)) candidates.push(nid);
      }
    }
    const urls = [];
    for (const cid of candidates) {
      const a = strip.get(cid);
      if (!a || !a.sha || a.edit_rev == null || a.kind === "video") continue;
      const u = api.previewURL(a);
      if (u && !urls.includes(u)) urls.push(u);
      if (urls.length >= 3) break;
    }
    if (!urls.length) {
      previewPreloader.pause({preserve: activePreviewUrl()});
      return;
    }
    previewPreloader.update(urls, {preserve: activePreviewUrl()});
  }

  function endPriorityLoading() {
    clearTimeout(priorityTimer);
    priorityTimer = 0;
    strip.setPriorityLoading(false);
  }

  function runDeferredFollowup() {
    clearTimeout(deferredTimer);
    deferredTimer = 0;
    const fn = deferredFollowup;
    deferredFollowup = null;
    fn?.();
  }

  const strip = buildFilmstrip({
    thumbURL: (a) => api.thumbURL(a),
    onSelect: (id, mods) => onStripSelect(id, mods),
    onStep: (d) => step(d),
    onContext: (id, e) => stripMenu(id, e),
    onSummaries: () => stripLoader.refresh(),
    api,
    canWarm: canWarmPreviews,
  });
  let lastWarmReady = canWarmPreviews();
  if (ctx.store?.select) {
    ctx.onCleanup(ctx.store.select((s) => s.status, (st) => {
      latestStatus = st || null;
      const warmReady = canWarmPreviews();
      if (warmReady !== lastWarmReady) {
        lastWarmReady = warmReady;
        strip.onWarmConfigChange();
      }
    }));
  }

  // toolbar
  const title = el("span.dev-title", "");
  const sub = el("span.dev-sub.muted", "");
  const zoomSeg = segmented([{value: "fit", label: "Fit"}, {value: "fill", label: "Fill"}, {value: "1:1", label: "1:1"}], {value: "fit", label: "Zoom", onChange: (v) => view.setMode(v)});
  const zoomPct = el("span.dev-zoom.muted", "");
  const beforeBtn = iconButton("swap", "Before and after", () => toggleBefore(), {keys: "\\", pressed: false, cls: "small"});
  const cropBtn = iconButton("crop", "Crop tool", () => toggleCrop(), {keys: "R", pressed: false, cls: "small"});
  const pickBtn = iconButton("eyedropper", "White-balance picker", () => togglePicker(), {keys: "W", pressed: false, cls: "small"});
  const brushBtn = iconButton("brush", "Add a brush layer and start painting", () => toggleBrush(), {keys: "K", pressed: false, cls: "small"});
  brushBtn.dataset.toolBtn = "brush";
  const clipBtn = iconButton("clip", "Show clipping", () => toggleClipping(), {keys: "J", pressed: false, cls: "small"});
  const fullscreenBtn = iconButton("fullscreen", "Fullscreen photo view", () => toggleFullscreen(), {keys: "F", pressed: false, cls: "small dev-fullscreen-btn"});
  const saveBadge = el("button.dev-save.badge", {type: "button", dataset: {state: "idle"}}, "–");
  saveBadge.addEventListener("click", () => S.saver?.flush());
  const exportBtn = iconButton("upload", "Export this photo", () => exportPhoto(), {keys: "Mod+Shift+E", cls: "small dev-export"});
  const devTools = el("div.dev-tools", zoomSeg, zoomPct, el("span.sep"), beforeBtn, cropBtn, pickBtn, brushBtn, clipBtn, fullscreenBtn, el("span.sep"), saveBadge, exportBtn);
  const toolbar = el("div.dev-toolbar", el("div.dev-heading", title, sub), devTools);

  const stripLoader = createStripLoader(api, strip, {
    onOrder: (ids) => stripSel.setOrder(ids),
    onUpcoming: (ids, info) => warmUpcomingPreviews(ids, info),
    isBusy: () => dragging || !renderLW.idle,
  });
  const opening = el("div.dev-opening");
  const fsExitBtn = iconButton("fullscreen-exit", "Exit fullscreen", () => exitFullscreen(), {cls: "small dev-fs-exit"});
  setTip(fsExitBtn, "Exit fullscreen", "F / Esc");
  fsExitBtn.hidden = true;
  const stageMsg = el("div.dev-stage-msg", {hidden: true, role: "status"});
  const beforeBadge = el("span.dev-before-badge", {hidden: true}, "Before");
  const baseBadge = el("span.dev-base-badge", {hidden: true}, spinner("Loading"), el("span", "Loading"));
  const toolHint = el("div.dev-tool-hint", {hidden: true});
  // WP-E3: opened from a proxy while the original's root is offline (capabilities.full_res false).
  const offlineBadge = el("span.dev-offline-badge", {hidden: true, role: "status",
    title: "The original is not on this machine and its storage root is offline. Editing and saving work; 1:1 and export need the original."},
    "Preview only · original offline");
  view.node.append(opening, fsExitBtn, beforeBadge, baseBadge, offlineBadge, toolHint, stageMsg);
  function paintFullRes() { offlineBadge.hidden = !(S.session && S.caps?.develop && S.caps.full_res === false); }

  const leftPanel = sidebar(left.node, {side: "left", width: 240, min: 200, max: 420, storageKey: "okphotos.develop.left", label: "Develop: presets and history"});
  const multiBannerTitle = el("strong", "");
  const multiBanner = el("div.dev-multi-banner", {hidden: true, role: "status"},
    el("div.dev-multi-banner-copy", multiBannerTitle, el("span.muted", "Adjustments are disabled. Use Sync or Reset on the left, or click one photo to edit.")));
  const rightScroll = el("div.dev-right", hist.node, layersUI.node, panels.node);
  const rightShell = el("div.dev-right-shell", multiBanner, rightScroll);
  const rightPanel = sidebar(rightShell, {side: "right", width: 310, min: 260, max: 520, storageKey: "okphotos.develop.right", label: "Develop panels"});
  const center = el("div.dev-center", toolbar, view.node, strip.node);
  const editor = el("div.develop", leftPanel, center, rightPanel);
  const startPage = el("div.page.dev-start", {hidden: true});
  root.append(editor, startPage);
  view.paintNow();

  // While transiently switching between editable photos, keep sidebar & toolbar controls visually
  // steady (no disabled opacity flash or focus loss) while blocking mutating clicks/keys on stale state.
  const blockWhileSwitching = (e) => {
    if (!S.switching || (e.target?.closest?.("summary") && !e.target?.closest?.(".panel-actions"))) return;
    if (e.type === "keydown") {
      const isNav = /^(Arrow|Home|End|Page|Delete|Backspace)/.test(e.key) && e.target?.matches?.("input, select, [role=radio], [role=application]");
      if (e.key !== "Enter" && e.key !== " " && !isNav) return;
    }
    e.preventDefault();
    e.stopImmediatePropagation();
  };
  for (const target of [left.node, rightScroll, devTools]) {
    for (const type of ["pointerdown", "click", "dblclick", "contextmenu", "input", "change", "keydown"]) {
      target.addEventListener(type, blockWhileSwitching, true);
    }
  }

  // ---- rendering -----------------------------------------------------------------------------
  const renderLW = createLatestWins({
    send: async (payload, seq, signal, job) => {
      const body = {...payload.body, seq};
      debug.push("requests", {seq, t: now(), interactive: job.interactive, body});
      const res = await api.raw("POST", "/api/develop/render", body, {signal, quiet: true, priority: "high"});
      job.tHeaders = now();
      const w = Number(res.headers.get("X-OKPhotos-Width"));
      const h = Number(res.headers.get("X-OKPhotos-Height"));
      const buf = await res.arrayBuffer();
      if (res.headers.get("X-OKPhotos-Format") !== "rgba8" || !(w > 0) || !(h > 0) || buf.byteLength !== w * h * 4) {
        throw Object.assign(new Error("The daemon returned a malformed frame."), {code: "bad_frame"});
      }
      return {w, h, buf, scale: Number(res.headers.get("X-OKPhotos-Scale")) || null};
    },
    deliver: async (r, job) => {
      job.tBody = now();
      const pixels = new Uint8ClampedArray(r.buf);
      const bitmap = await createImageBitmap(new ImageData(pixels, r.w, r.h));
      job.tDecoded = now();
      if (S.stopped || job.payload.token !== S.loadToken || job.seq <= S.paintedSeq) { bitmap.close?.(); return; }
      const firstPaint = S.paintedSeq < 0;
      S.paintedSeq = job.seq;
      if (openingKey || opening.childElementCount) clearOpening();
      const v = job.payload.body.view;
      view.present({bitmap, rect: {x: v.x, y: v.y, w: v.w, h: v.h}, w: r.w, h: r.h, seq: job.seq, geomKey: job.payload.geomKey, place: job.payload.place, pixels});
      job.tPainted = now();
      if (firstPaint) {
        if (activeOpenRec && activeOpenRec.token === job.payload.token) {
          activeOpenRec.tCanvas = job.tPainted - activeOpenRec.tStart;
          if (activeOpenRec.tPreview == null) activeOpenRec.tPreview = activeOpenRec.tCanvas;
        }
        endPriorityLoading();
        runDeferredFollowup();
      }
      stripLoader.painted();
      view.canvas.dataset.seq = String(job.seq);
      view.canvas.dataset.frames = String(Number(view.canvas.dataset.frames || 0) + 1);
      stageMsg.hidden = true;
      baseBadge.hidden = true;
      const rec = {
        seq: job.seq, interactive: job.interactive, t0: job.t0, tQueued: job.tQueued, tSent: job.tSent, tHeaders: job.tHeaders, tBody: job.tBody,
        tDecoded: job.tDecoded, tPainted: job.tPainted, waited: job.waited, w: r.w, h: r.h, scale: r.scale,
      };
      // Client time: from the input handler to the request (less any wait for the previous
      // request, which is server time), plus from the response headers to the painted canvas.
      // eventDelay (event timestamp → handler) is how long the main thread was busy elsewhere:
      // with the in-browser mock that includes the mock's own rendering (server time).
      rec.tHandler = job.meta?.tHandler ?? rec.tQueued;
      rec.eventDelay = Math.max(0, rec.tHandler - rec.t0);
      rec.issue = Math.max(0, rec.tSent - rec.tHandler - rec.waited);
      rec.server = rec.tHeaders - rec.tSent;
      rec.paint = rec.tPainted - rec.tHeaders;
      rec.client = rec.issue + rec.paint;
      debug.push("paints", {seq: job.seq, t: job.tPainted, params: job.payload.body.params, view: v});
      debug.push("timings", rec);
      requestAnimationFrame(() => { rec.tFrame = now(); });
      setText(zoomPct, `${view.zoomPercent()} %`);
    },
    fail: (err, job) => renderFailed(err, job),
  });

  const histLW = createLatestWins({
    send: async (payload, seq, signal) => {
      const body = {...payload.body, seq};
      return api.post("/api/develop/histogram", body, {signal, quiet: true});
    },
    deliver: async (h, job) => {
      if (S.stopped || job.payload.token !== S.loadToken) return;
      hist.set(h);
      panels.curve()?.setHistogram(h);
      debug.push("histograms", {seq: job.seq, t: now()});
    },
    fail: (err, job) => {
      if (err?.code === "session_gone") reopenSession();
      else {
        if (!S.stopped && job?.payload?.token === S.loadToken && !hist.data) {
          hist.set(null);
          panels.curve()?.setHistogram(null);
        }
        debug.push("errors", {where: "histogram", code: err?.code, message: err?.message, seq: job.seq});
      }
    },
  });

  // The params the canvas shows: the "before" picture, or the crop tool's draft geometry.
  function shownParams() {
    let p = S.before ? beforeParams(S.params, S.defaults) : S.params;
    if (S.tool === "crop" && S.draft) p = {...p, crop: S.draft.crop, rotate: S.draft.rotate, flip_h: S.draft.flip_h};
    return p;
  }

  // t0: the input event's timestamp; th: when its handler started (event-loop delay = th − t0).
  function requestRender({interactive = false, t0 = null, th = null} = {}) {
    if (!S.session || S.stopped) return;
    if (!view.ready && !view.measure()) return;
    const rect = view.request(interactive ? 0.5 : 1);
    const flags = S.tool === "crop" ? ["no_crop"] : [];
    const body = {session: S.session, params: canonical(shownParams()), view: {...rect, flags}, fmt: "rgba8"};
    // A final request equal to the last final one (a click that changed nothing) is skipped;
    // any interactive request in between makes the next final one necessary again.
    if (interactive) S.lastFinalKey = null;
    else {
      const key = JSON.stringify([body.session, body.params, body.view]);
      if (key === S.lastFinalKey && S.paintedSeq >= 0) return;
      S.lastFinalKey = key;
    }
    // `place`: where the frame belongs under the geometry it was asked for, should the geometry
    // change before it arrives (straightening outside the crop tool).
    const place = {view: {...view.view}, D: {...view.D}};
    renderLW.request({body, geomKey: view.geomKey, place, token: S.loadToken}, {interactive, t0, meta: {tHandler: th ?? now()}});
  }

  let histTimer = 0;
  let histLast = 0;
  function requestHistogram({interactive = false} = {}) {
    if (!S.session || S.stopped) return;
    clearTimeout(histTimer);
    const go = () => {
      histLast = now();
      const p = S.before ? beforeParams(S.params, S.defaults) : S.params;
      histLW.request({body: {session: S.session, params: canonical(p)}, token: S.loadToken}, {interactive});
    };
    if (interactive && now() - histLast < 150) { histTimer = setTimeout(go, 150); return; }
    go();
  }

  let notReadyTimer = 0;
  function renderFailed(err, job) {
    S.lastFinalKey = null;
    debug.push("errors", {where: "render", code: err?.code, message: err?.message, seq: job?.seq});
    if (job?.payload.token !== S.loadToken || S.stopped) return;
    endPriorityLoading();
    if (err?.code === "session_gone") { reopenSession(); return; }
    if (err?.code === "root_offline") {
      // This view needs the original (1:1, or lens switches the proxy was not built with): the
      // last frame stays, the badge says why.
      S.caps = {...S.caps, full_res: false};
      paintFullRes();
      return;
    }
    if (err?.code === "not_ready") {
      baseBadge.hidden = false;
      clearTimeout(notReadyTimer);
      notReadyTimer = setTimeout(() => { requestRender(); requestHistogram(); }, 1000);
      return;
    }
    runDeferredFollowup();
    showStageMessage(err?.code === "decode_failed" ? "This photo could not be decoded." : "The photo could not be rendered.", err);
  }

  let reopening = null;
  async function reopenSession() {
    if (reopening || !S.id) return reopening;
    const token = S.loadToken;
    reopening = (async () => {
      try {
        const open = await api.post("/api/develop/open", {id: S.id}, {quiet: true});
        if (token !== S.loadToken) return;
        showOpening(open);
    S.session = open.session;
        if (open.capabilities) { S.caps = open.capabilities; paintFullRes(); }
        S.lastFinalKey = null;
        requestRender();
        requestHistogram();
      } catch (err) {
        if (token === S.loadToken) showStageMessage("The Develop session could not be reopened.", err);
      } finally {
        reopening = null;
      }
    })();
    return reopening;
  }

  function showStageMessage(text, err = null) {
    clearOpening();
    stageMsg.hidden = false;
    stageMsg.replaceChildren(el("span.tile", icon(err ? "warn" : "info")), el("strong", text), err ? el("p.muted", `${err.code ? `${err.code}: ` : ""}${err.message || err}`) : null);
  }

  // ---- view and geometry -----------------------------------------------------------------------
  function onViewChange({interactive, t0, reason}) {
    const th = now();
    if (!interactive) zoomSeg.set(view.view.mode || "");
    setText(zoomPct, `${view.zoomPercent()} %`);
    if (reason === "resize" && S.tool === "crop") cropTool.redraw();
    requestRender({interactive, t0, th});
  }

  function updateGeometry({reset = false} = {}) {
    if (!S.params) return;
    const crop = S.tool === "crop";
    const p = crop ? {...S.params, rotate: S.draft.rotate, flip_h: S.draft.flip_h} : S.params;
    const D = G.developedSize(p, S.W, S.H, {noCrop: crop});
    const key = crop ? `nc:${p.rotate}:${p.flip_h}` : `c:${JSON.stringify(p.crop)}:${p.rotate}:${p.flip_h}`;
    view.setGeometry(D, key, {reset});
    zoomSeg.set(view.view.mode || "");
  }

  // ---- params ---------------------------------------------------------------------------------
  const desired = () => (S.reset ? null : canonical(S.params));
  const isMulti = () => S.selection.length > 1;
  const canSingleEdit = () => S.mode === "edit" && !isMulti();
  const canBatchEdit = () => S.mode === "edit" || (S.mode === "unsupported" && isMulti());

  function clampSelection() {
    const n = layersOf(S.params).length;
    if (S.selectedLayer >= n) S.selectedLayer = n - 1;
    if (S.selectedLayer < 0) {
      S.selectedLayer = -1;
      S.inspectMask = false;
      if (S.tool === "brush") setTool(null);
    }
  }

  function syncUI({invalidateMask = false} = {}) {
    clampSelection();
    const layer = activeLayer();
    const baseWB = S.params ? wbValues(S.params.wb, S.caps?.wb_as_shot) : null;
    if (S.params) {
      panels.sync(S.params, S.caps, {asShot: S.caps?.wb_as_shot, layer, baseWB});
      layersUI.sync({params: S.params, selectedLayer: S.selectedLayer, painting: S.tool === "brush", brush: S.brush, inspectMask: S.inspectMask});
    }
    brushBtn.setAttribute("aria-pressed", String(S.tool === "brush"));
    setTip(brushBtn, S.tool === "brush" ? "Finish painting mask" : layer ? `Edit mask of ${layer.name}` : "Add a brush layer and start painting", "K");
    setTip(cropBtn, layer ? "Crop tool (Global · Base only — switch to Base)" : "Crop tool", "R");
    brushTool.setState({painting: S.tool === "brush" && !!layer, showOverlay: isMaskOverlayVisible()});
    if (invalidateMask) brushTool.invalidateMask();
  }

  function onParam(key, value, {final = true, t0 = null, index = null, label = null} = {}) {
    const th = now();
    if (!S.params || !canSingleEdit()) return;
    const layer = activeLayer();
    if (layer) {
      // Never accidentally edit global Base parameters while a local layer is selected.
      if (!isLocalParamKey(key)) return;
      const adj = layer.adjustments;
      let resync = false;
      const baseWB = wbValues(S.params.wb, S.caps?.wb_as_shot);
      if (key === "wb.temp" || key === "wb.tint") {
        if (adj.wb.mode !== "custom") {
          const v = wbValues(adj.wb, baseWB);
          adj.wb = {mode: "custom", temp: v.temp, tint: v.tint};
          resync = true;
        }
        adj.wb[key === "wb.temp" ? "temp" : "tint"] = value;
      } else if (key === "wb.mode") {
        const prev = wbValues(adj.wb, baseWB);
        adj.wb = value === "custom" ? {mode: "custom", temp: prev.temp, tint: prev.tint} : {mode: value, temp: 5500, tint: 0};
        resync = true;
      } else if (index !== null) {
        getPath(adj, key)[index] = value;
      } else {
        setPath(adj, key, value);
      }
      S.reset = false;
      if (S.before) setBefore(false);
      if (!final) {
        dragging = true;
        previewPreloader.pause({preserve: activePreviewUrl()});
        if (resync) syncUI();
        requestRender({interactive: true, t0, th});
        requestHistogram({interactive: true});
        return;
      }
      dragging = false;
      const stepLabel = clampEditLabel(`${layer.name}: ${label || PARAM[key]?.label || "Edit"}`);
      const coalKey = `layer:${S.selectedLayer}:${index === null ? key : `${key}[${index}]`}`;
      commit(stepLabel, coalKey);
      return;
    }
    if (key === "crop.angle") return onAngle(value, {final, t0});
    const p = S.params;
    let resync = false;
    if (key === "wb.temp" || key === "wb.tint") {
      if (p.wb.mode !== "custom") {
        // PARAMS.md 3: moving a WB slider switches to custom, starting from the mode's values.
        const v = wbValues(p.wb, S.caps?.wb_as_shot);
        p.wb = {mode: "custom", temp: v.temp, tint: v.tint};
        resync = true;
      }
      p.wb[key === "wb.temp" ? "temp" : "tint"] = value;
    } else if (key === "wb.mode") {
      const prev = wbValues(p.wb, S.caps?.wb_as_shot);
      p.wb = value === "custom" ? {mode: "custom", temp: prev.temp, tint: prev.tint} : {mode: value, temp: 5500, tint: 0};
      resync = true;
    } else if (index !== null) {
      getPath(p, key)[index] = value;
    } else {
      setPath(p, key, value);
    }
    S.reset = false;
    if (S.before) setBefore(false);
    if (!final) {
      dragging = true;
      previewPreloader.pause({preserve: activePreviewUrl()});
      if (resync) syncUI();
      requestRender({interactive: true, t0, th});
      requestHistogram({interactive: true});
      return;
    }
    dragging = false;
    commit(label || PARAM[key]?.label || "Edit", index === null ? key : `${key}[${index}]`);
  }

  // A finished change: local history step, global history step, save, full render, panels.
  function commit(label, key = null) {
    const bad = check(S.params);
    if (bad) { debug.push("errors", {where: "check", ...bad}); console.warn("develop: invalid params kept local", bad); }
    const prevEntry = S.history.current();
    const prevIdx = S.history.index;
    const prevDoc = prevEntry ? (prevEntry.reset ? null : canonical(prevEntry.params)) : null;
    const nextDoc = desired();
    S.history.push(label, clone(S.params), {key, reset: S.reset});
    const nextIdx = S.history.index;
    S.saver.set(nextDoc, label);
    afterChange();
    const coalesceKey = key ? `develop:${S.id}:${S.localSessionId}:${key}` : null;
    const isNoop = prevEntry && sameEditDoc(prevDoc, nextDoc);
    if (!isNoop || (coalesceKey && ctx.history.canCoalesce(coalesceKey))) {
      ctx.history.push(createDevelopEditEntry({
        api,
        history: ctx.history,
        assetId: S.id,
        assetName: S.asset?.name || `Photo ${S.id}`,
        label,
        before: prevDoc,
        after: nextDoc,
        coalesceKey,
        localSessionId: S.localSessionId,
        localBeforeIndex: prevIdx,
        localAfterIndex: nextIdx,
      }));
    }
  }

  // Geometry first: the render request takes its size and the frame its placement from it.
  function afterChange() {
    if (openingKey) clearOpening();
    updateGeometry();
    syncUI({invalidateMask: true});
    paintHistory();
    paintCropInfo();
    requestRender();
    requestHistogram();
  }

  function applyState(params, reset, label) {
    if (S.tool === "crop") closeCrop();
    S.params = clone(params);
    S.reset = !!reset;
    S.saver.set(desired(), label);
    afterChange();
  }

  function undo() { return ctx.history.undo(); }
  function redo() { return ctx.history.redo(); }
  function goHistory(i) {
    if (!S.history || !canSingleEdit()) return;
    const prev = S.history.current();
    const prevIdx = S.history.index;
    if (i === prevIdx) return;
    const e = S.history.go(i);
    if (!e) return;
    const prevDoc = prev ? (prev.reset ? null : canonical(prev.params)) : null;
    const nextDoc = e.reset ? null : canonical(e.params);
    const label = clampEditLabel(`History: ${e.label}`);
    applyState(e.params, e.reset, label);
    if (!sameEditDoc(prevDoc, nextDoc)) {
      ctx.history.push(createDevelopEditEntry({
        api,
        history: ctx.history,
        assetId: S.id,
        assetName: S.asset?.name || `Photo ${S.id}`,
        label,
        before: prevDoc,
        after: nextDoc,
        coalesceKey: null,
        localSessionId: S.localSessionId,
        localBeforeIndex: prevIdx,
        localAfterIndex: i,
      }));
    }
  }
  function restoreSaved(item) {
    if (!S.params || !canSingleEdit()) return;
    if (S.tool === "crop") closeCrop();
    S.params = item.params ? fullParams(item.params) : clone(S.defaults);
    S.reset = item.params === null;
    commit(clampEditLabel(`Restore: ${item.label}`));
  }

  function paintHistory() {
    if (!S.history) return;
    left.setHistory(S.history.list(), S.history.index, S.saved);
  }

  function resetPanel(panel, keys, title) {
    if (!S.params || !canSingleEdit()) return;
    const layer = activeLayer();
    if (layer) {
      if (panel === "crop" || panel === "lens" || panel === "detail") return;
      if (S.before) setBefore(false);
      const tops = new Set(keys.filter(isLocalParamKey).map((k) => k.split(".")[0]));
      for (const t of tops) layer.adjustments[t] = clone(LAYER_NEUTRAL_DEFAULTS[t]);
      S.reset = false;
      commit(clampEditLabel(`${layer.name}: Reset ${title}`));
      return;
    }
    if (panel === "crop" && S.tool === "crop") { resetCrop(); return; }
    if (S.before) setBefore(false);
    const tops = new Set(keys.map((k) => k.split(".")[0]));
    for (const t of tops) S.params[t] = clone(S.defaults[t]);
    S.reset = false;
    commit(`Reset ${title}`);
  }

  async function resetActiveLive() {
    if (S.mode === "unsupported") return {status: "unsupported"};
    if (!S.params || S.mode !== "edit") return {status: "unchanged"};
    if (S.tool === "crop") closeCrop();
    if (S.tool === "brush") setTool(null);
    if (S.before) setBefore(false);
    const before = desired();
    if (before === null && S.reset) return {status: "unchanged"};
    const token = S.loadToken;
    S.selectedLayer = -1;
    S.inspectMask = false;
    S.params = clone(S.defaults);
    S.reset = true;
    S.history?.push("Reset", clone(S.params), {reset: true});
    S.saver?.set(null, "Reset");
    afterChange();
    if (S.saver && (S.saver.dirty || S.saver.state === "error")) {
      const saveState = await S.saver.flush();
      if (token !== S.loadToken || S.stopped) return {status: "updated", before, editRev: S.saver?.rev ?? null, name: S.asset?.name};
      if (saveState === "error") return {status: "error", error: S.saver.error};
    }
    return {status: "updated", before, editRev: S.saver?.rev ?? null, name: S.asset?.name};
  }

  let resetBusy = false;
  async function resetPhotos(ids) {
    if (resetBusy) return;
    const targets = [...new Set((ids || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
    if (!targets.length) return;
    if (targets.length === 1 && targets[0] === S.id) {
      if (!S.params || S.mode !== "edit") return;
      if (S.tool === "crop") closeCrop();
      if (S.tool === "brush") setTool(null);
      if (S.before) setBefore(false);
      S.selectedLayer = -1;
      S.inspectMask = false;
      S.params = clone(S.defaults);
      S.reset = true;
      commit("Reset");
      return;
    }
    resetBusy = true;
    try {
      let painted = 0;
      const {updated, skipped, records, failedCount, error} = await executeDevelopReset({
        api,
        history: ctx.history,
        ids: targets,
        nameFor: (id) => (id === S.id ? S.asset?.name : strip.get(id)?.name) || `Photo ${id}`,
        activeId: S.id,
        resetActiveLive,
        onAssetUpdated: (u) => {
          if (painted >= 200) return;
          strip.update({id: u.id, edit_rev: u.edit_rev, edited: false});
          painted++;
        },
      });
      const unsupported = skipped.filter((s) => s.reason === "unsupported_file").length;
      const unchanged = skipped.filter((s) => s.reason === "unchanged").length;
      const otherSkipped = skipped.length - unsupported - unchanged;
      const details = [
        unchanged ? `${unchanged} already at defaults` : null,
        unsupported ? `${unsupported} cannot be developed` : null,
        otherSkipped ? `${otherSkipped} skipped` : null,
      ].filter(Boolean).join(", ");
      if (error) {
        if (updated.length) {
          ctx.ui.toast({
            kind: "warn",
            id: "dev-reset",
            title: `Reset settings on ${updated.length} photo${updated.length === 1 ? "" : "s"}`,
            message: [details || null, `${failedCount} failed (${error?.message || String(error)})`, records.length ? "Applied changes can be undone." : null].filter(Boolean).join(". "),
          });
        } else {
          ctx.ui.toast({kind: "error", id: "dev-reset", title: "Reset failed", message: error?.message || String(error)});
        }
        return;
      }
      ctx.ui.toast(updated.length
        ? {kind: "success", id: "dev-reset", title: `Reset settings on ${updated.length} photo${updated.length === 1 ? "" : "s"}`, message: details}
        : {kind: unsupported && !unchanged ? "warn" : "info", id: "dev-reset", title: unsupported && unsupported === skipped.length ? "No selected photos can be developed" : "No photos updated", message: details});
    } finally {
      resetBusy = false;
    }
  }

  function resetAll() {
    if (isMulti()) {
      if (!canBatchEdit()) return;
      return resetPhotos(S.selection);
    }
    if (!S.params || S.mode !== "edit") return;
    if (S.tool === "crop") closeCrop();
    if (S.tool === "brush") setTool(null);
    if (S.before) setBefore(false);
    S.selectedLayer = -1;
    S.inspectMask = false;
    S.params = clone(S.defaults);
    S.reset = true;
    commit("Reset");
  }

  // ---- before / after, clipping, fullscreen ----------------------------------------------------------
  let fsActive = false;
  let fsBrowser = false;
  let fsExiting = false;
  let fsReturnFocus = null;

  function enterFullscreen() {
    if (fsActive || S.stopped) return;
    if (S.mode === "empty" || !S.id) {
      ctx.ui.toast({kind: "info", id: "dev-fullscreen", title: "No photo to view", timeout: 1500});
      return;
    }
    if (S.tool === "crop") {
      ctx.ui.toast({kind: "info", id: "dev-tool", title: "Finish the crop first", message: "Apply (Enter) or cancel (Esc) the crop, then enter fullscreen."});
      return;
    }
    if (S.tool === "brush") finishBrush();
    else if (S.tool === "wb") setTool(null);
    fsReturnFocus = document.activeElement;
    fsActive = true;
    fsBrowser = false;
    fsExiting = false;
    editor.dataset.fullscreen = "1";
    editor.dataset.fullscreenMode = "fallback";
    fullscreenBtn.setAttribute("aria-pressed", "true");
    fsExitBtn.hidden = false;
    view.node.focus({preventScroll: true});
    const target = document.documentElement;
    if (document.fullscreenEnabled !== false && typeof target?.requestFullscreen === "function" && !document.fullscreenElement) {
      try {
        Promise.resolve(target.requestFullscreen()).then(() => {
          if (S.stopped || !fsActive) {
            if (document.fullscreenElement && typeof document.exitFullscreen === "function") {
              Promise.resolve(document.exitFullscreen()).catch(() => {});
            }
            return;
          }
          if (document.fullscreenElement) {
            fsBrowser = true;
            editor.dataset.fullscreenMode = "browser";
          }
        }).catch(() => {
          if (!S.stopped && fsActive) editor.dataset.fullscreenMode = "fallback";
        });
      } catch {
        editor.dataset.fullscreenMode = "fallback";
      }
    }
  }
  function exitFullscreen({fromBrowser = false, restoreFocus = true} = {}) {
    if (!fsActive) return;
    fsActive = false;
    const hadBrowser = fsBrowser;
    fsBrowser = false;
    fsExitBtn.hidden = true;
    delete editor.dataset.fullscreen;
    delete editor.dataset.fullscreenMode;
    fullscreenBtn.setAttribute("aria-pressed", "false");
    if (!fromBrowser && hadBrowser && document.fullscreenElement && typeof document.exitFullscreen === "function") {
      fsExiting = true;
      Promise.resolve(document.exitFullscreen()).catch(() => {}).finally(() => { fsExiting = false; });
    }
    if (restoreFocus && !S.stopped) {
      const target = (fsReturnFocus && fsReturnFocus.isConnected && !fsReturnFocus.closest("[hidden]"))
        ? fsReturnFocus
        : view.node;
      target.focus({preventScroll: true});
    }
    fsReturnFocus = null;
  }
  function toggleFullscreen() {
    if (fsActive) exitFullscreen();
    else enterFullscreen();
  }
  function onFullscreenChange() {
    if (S.stopped) return;
    if (document.fullscreenElement) {
      if (fsActive) { fsBrowser = true; editor.dataset.fullscreenMode = "browser"; }
      return;
    }
    if (fsActive && fsBrowser && !fsExiting) {
      fsBrowser = false;
      exitFullscreen({fromBrowser: true});
    }
  }
  document.addEventListener("fullscreenchange", onFullscreenChange);

  function setBefore(on) {
    S.before = on;
    beforeBtn.setAttribute("aria-pressed", String(on));
    beforeBadge.hidden = !on;
    view.node.classList.toggle("before", on);
    brushTool.setState({painting: S.tool === "brush" && !!activeLayer(), showOverlay: isMaskOverlayVisible()});
  }
  function toggleBefore() {
    if (!canSingleEdit()) return;
    setBefore(!S.before);
    requestRender();
    requestHistogram();
  }
  function toggleClipping() {
    if (isMulti()) return;
    S.clipping = !S.clipping;
    clipBtn.setAttribute("aria-pressed", String(S.clipping));
    hist.setClipping(S.clipping);
    view.setClipping(S.clipping);
  }

  // ---- tools: white-balance picker & selective brush --------------------------------------------------
  function paintBrushHint() {
    const verb = S.brush.erase ? "Erase" : "Paint";
    const altVerb = S.brush.erase ? "paint" : "erase";
    toolHint.replaceChildren(
      icon(S.brush.erase ? "eraser" : "brush"),
      el("span", `${verb} · `),
      el("kbd", "Alt"), el("span", ` ${altVerb} · `),
      el("kbd", "["), el("kbd", "]"), el("span", " size · "),
      el("kbd", "Space"), el("span", " pan · "),
      el("kbd", "Enter"), el("span", " done"),
    );
  }

  function setTool(t) {
    if (t) clearOpening();
    S.tool = t;
    view.setTool(t);
    view.setInset(t === "crop" ? 18 : 0);
    cropBtn.setAttribute("aria-pressed", String(t === "crop"));
    pickBtn.setAttribute("aria-pressed", String(t === "wb"));
    brushBtn.setAttribute("aria-pressed", String(t === "brush"));
    panels.setPicking(t === "wb");
    toolHint.hidden = !t;
    if (t === "wb") {
      const layer = activeLayer();
      toolHint.replaceChildren(icon("eyedropper"), el("span", layer ? `Click a neutral point for ${layer.name}. ` : "Click a neutral grey or white point. "), el("kbd", "Esc"), el("span", " to stop."));
    }
    if (t === "crop") toolHint.replaceChildren(icon("crop"), el("span", "Drag the corners or edges, drag inside to move, outside to straighten. "), el("kbd", "Enter"), el("span", " apply, "), el("kbd", "Esc"), el("span", " cancel."));
    if (t === "brush") paintBrushHint();
    brushTool.setState({painting: t === "brush" && !!activeLayer(), showOverlay: isMaskOverlayVisible()});
  }
  function togglePicker() {
    if (!canSingleEdit()) return;
    if (S.tool === "crop") { ctx.ui.toast({kind: "info", id: "dev-tool", title: "Finish the crop first", message: "Apply (Enter) or cancel (Esc) the crop, then pick the white balance."}); return; }
    if (fsActive) exitFullscreen({restoreFocus: false});
    setTool(S.tool === "wb" ? null : "wb");
    syncUI();
  }
  async function pickWB(x, y) {
    if (S.tool !== "wb" || !S.session) return;
    const token = S.loadToken;
    try {
      const res = await api.post("/api/develop/wb-pick", {session: S.session, params: canonical(shownParams()), x, y, flags: []}, {quiet: true});
      if (token !== S.loadToken) return;
      if (!res.wb) {
        ctx.ui.toast({kind: "warn", id: "dev-wb", title: "Pick another point", message: res.reason === "clipped" ? "That point is clipped: a channel is at the white level." : "That point is too dark to judge its colour."});
        return;
      }
      const layer = activeLayer();
      const target = layer ? layer.adjustments : S.params;
      target.wb = {mode: res.wb.mode, temp: res.wb.temp, tint: res.wb.tint};
      S.reset = false;
      if (S.before) setBefore(false);
      setTool(null);
      commit(layer ? clampEditLabel(`${layer.name}: White balance picker`) : "White balance picker", layer ? `layer:${S.selectedLayer}:wb.pick` : "wb.pick");
    } catch (err) {
      if (err?.code === "session_gone") { reopenSession(); return; }
      ctx.ui.toast({kind: "error", id: "dev-wb", title: "White-balance picker failed", message: err?.message || String(err)});
    }
  }

  // ---- selective brush layers ------------------------------------------------------------------------
  function toggleBrush() {
    if (!canSingleEdit()) return;
    if (S.tool === "crop") {
      ctx.ui.toast({kind: "info", id: "dev-tool", title: "Finish the crop first", message: "Apply (Enter) or cancel (Esc) the crop, then paint masks."});
      return;
    }
    if (S.tool === "brush") { finishBrush(); return; }
    if (fsActive) exitFullscreen({restoreFocus: false});
    if (activeLayer()) startBrush(S.selectedLayer);
    else addBrushLayer();
  }

  function addBrushLayer() {
    if (!canSingleEdit() || !S.params) return;
    if (S.tool === "crop") {
      ctx.ui.toast({kind: "info", id: "dev-tool", title: "Finish the crop first", message: "Apply (Enter) or cancel (Esc) the crop, then add a brush layer."});
      return;
    }
    if (S.tool === "wb") setTool(null);
    const list = layersOf(S.params);
    if (list.length >= LAYER_LIMITS.maxLayers) {
      ctx.ui.toast({kind: "warn", id: "dev-layer-limit", title: "Layer limit reached", message: `A photo can have at most ${LAYER_LIMITS.maxLayers} brush layers.`});
      return;
    }
    if (S.before) setBefore(false);
    const name = nextLayerName(S.params);
    const layer = createLayer(name);
    if (!Array.isArray(S.params.layers)) S.params.layers = [];
    S.params.layers.push(layer);
    S.selectedLayer = S.params.layers.length - 1;
    S.inspectMask = false;
    S.reset = false;
    commit(clampEditLabel(`Add ${name}`));
    startBrush(S.selectedLayer);
  }

  function selectLayer(idx) {
    if (!canSingleEdit() || !S.params) return;
    if (S.tool === "crop") {
      ctx.ui.toast({kind: "info", id: "dev-tool", title: "Finish the crop first", message: "Apply (Enter) or cancel (Esc) the crop first."});
      return;
    }
    const list = layersOf(S.params);
    const next = idx >= 0 && idx < list.length ? idx : -1;
    if (next === S.selectedLayer) return;
    S.selectedLayer = next;
    if (next < 0) {
      S.inspectMask = false;
      if (S.tool === "brush") setTool(null);
    } else if (S.tool === "brush") {
      paintBrushHint();
    }
    syncUI({invalidateMask: true});
  }

  function startBrush(idx = S.selectedLayer) {
    if (!canSingleEdit() || !S.params) return;
    if (S.tool === "crop") {
      ctx.ui.toast({kind: "info", id: "dev-tool", title: "Finish the crop first", message: "Apply (Enter) or cancel (Esc) the crop first."});
      return;
    }
    const list = layersOf(S.params);
    if (idx < 0 || idx >= list.length) return addBrushLayer();
    if (S.before) setBefore(false);
    S.selectedLayer = idx;
    S.brush.overlay = true;
    setTool("brush");
    syncUI({invalidateMask: true});
    brushTool.previewCursor(500);
  }

  function finishBrush() {
    if (S.tool !== "brush") return;
    S.inspectMask = false;
    setTool(null);
    syncUI({invalidateMask: true});
    S.lastFinalKey = null;
    requestRender();
    requestHistogram();
  }

  function onBrushStroke(stroke) {
    const layer = activeLayer();
    if (!layer || !canSingleEdit()) return;
    const budget = docStrokeStats(S.params);
    if (budget.remainingStrokes <= 0) { onBrushLimit("strokes"); return; }
    if (stroke.points.length > budget.remainingPoints) { onBrushLimit("points"); return; }
    if (S.before) setBefore(false);
    layer.strokes.push(stroke);
    S.reset = false;
    // Never coalesce brush strokes so every stroke is individually undoable/redoable.
    commit(clampEditLabel(`${layer.name}: ${stroke.erase ? "Erase" : "Brush"} stroke`));
  }

  function onBrushLimit(reason) {
    ctx.ui.toast({
      kind: "warn",
      id: "dev-mask-limit",
      title: reason === "strokes" ? "Mask stroke limit reached" : "Mask point limit reached",
      message: reason === "strokes"
        ? `At most ${LAYER_LIMITS.maxStrokes} strokes are allowed per photo. Undo or delete a layer to free space.`
        : `At most ${LAYER_LIMITS.maxPoints} stroke points are allowed per photo. Undo or delete a layer to free space.`,
    });
  }

  function toggleLayerVisible(idx) {
    const layer = layersOf(S.params)[idx];
    if (!layer || !canSingleEdit()) return;
    if (S.before) setBefore(false);
    layer.visible = !layer.visible;
    S.reset = false;
    commit(clampEditLabel(`${layer.visible ? "Show" : "Hide"} ${layer.name}`));
  }

  async function renameLayer(idx) {
    const layer = layersOf(S.params)[idx];
    if (!layer || !canSingleEdit()) return;
    const token = S.loadToken;
    const res = await ctx.ui.prompt({
      title: "Rename layer",
      label: "Layer name",
      value: layer.name,
      confirmLabel: "Rename",
      validate: (v) => {
        const trimmed = String(v).trim();
        if (!trimmed) return "Give the layer a name.";
        if (trimmed.includes("\0")) return "Layer name contains an invalid character.";
        const bytes = utf8ByteLength(trimmed);
        if (bytes > LAYER_LIMITS.maxNameBytes) return `Layer name must be at most ${LAYER_LIMITS.maxNameBytes} UTF-8 bytes (${bytes} bytes).`;
        return null;
      },
    });
    if (res === null || token !== S.loadToken || S.stopped || !canSingleEdit()) return;
    const trimmed = res.trim();
    const cur = layersOf(S.params)[idx];
    if (!cur || cur.name === trimmed) return;
    cur.name = trimmed;
    S.reset = false;
    commit(clampEditLabel(`Rename layer: ${trimmed}`));
    if (S.tool === "brush") paintBrushHint();
  }

  function deleteLayer(idx) {
    const list = layersOf(S.params);
    if (idx < 0 || idx >= list.length || !canSingleEdit()) return;
    if (S.before) setBefore(false);
    const [removed] = list.splice(idx, 1);
    if (!list.length) delete S.params.layers;
    if (S.selectedLayer === idx) {
      S.selectedLayer = list.length ? Math.min(idx, list.length - 1) : -1;
      if (S.tool === "brush") setTool(null);
    } else if (S.selectedLayer > idx) {
      S.selectedLayer--;
    }
    S.reset = false;
    commit(clampEditLabel(`Delete ${removed.name}`));
  }

  function resetLayerAdjustments(idx) {
    const layer = layersOf(S.params)[idx];
    if (!layer || !canSingleEdit()) return;
    if (S.before) setBefore(false);
    layer.adjustments = layerNeutralDefaults();
    S.reset = false;
    commit(clampEditLabel(`Reset ${layer.name}`));
  }

  function updateBrush(patch) {
    const prevSize = S.brush.size;
    const prevFeather = S.brush.feather;
    Object.assign(S.brush, patch);
    S.brush.size = Math.min(LAYER_LIMITS.maxSize, Math.max(LAYER_LIMITS.minSize, Number(S.brush.size) || 0.1));
    S.brush.feather = Math.min(LAYER_LIMITS.maxFeather, Math.max(LAYER_LIMITS.minFeather, Number(S.brush.feather) || 0));
    if (S.tool === "brush") paintBrushHint();
    syncUI();
    if (S.tool === "brush" && (S.brush.size !== prevSize || S.brush.feather !== prevFeather)) {
      brushTool.previewCursor(650);
    }
  }

  function toggleMaskOverlay() {
    if (!canSingleEdit() || !activeLayer()) return;
    if (S.tool === "brush") updateBrush({overlay: !S.brush.overlay});
    else { S.inspectMask = !S.inspectMask; syncUI({invalidateMask: true}); }
  }

  // ---- crop tool ------------------------------------------------------------------------------------
  function cropRatio() {
    const a = G.ASPECTS.find((x) => x.id === aspectId);
    const rot = S.draft ? S.draft.rotate : S.params.rotate;
    return G.uprightRatio(a, {W: S.W, H: S.H, rotate: rot, portrait});
  }
  function paintCropInfo() {
    if (!S.params) return;
    const c = S.tool === "crop" && S.draft ? S.draft : S.params;
    const D = G.developedSize(c, S.W, S.H);
    panels.setCropInfo({aspect: aspectId, portrait, text: `${D.w} × ${D.h}`});
  }
  function focusCropPanel() {
    const cropSec = panels.sections.get("crop");
    if (!cropSec) return;
    cropSec.open = true;
    const scroller = rightPanel.scroller;
    if (scroller) {
      const stickyH = hist.node.offsetHeight || 0;
      const sr = scroller.getBoundingClientRect();
      const cr = cropSec.getBoundingClientRect();
      scroller.scrollTop = Math.max(0, scroller.scrollTop + (cr.top - sr.top) - stickyH);
    }
    const active = document.activeElement;
    if (!cropSec.contains(active) || active === panels.cropUI.toggle) {
      cropSec.focus({preventScroll: true});
    }
  }
  function toggleCrop() {
    if (!canSingleEdit()) return;
    if (S.tool === "crop") return commitCrop();
    if (activeLayer()) {
      ctx.ui.toast({
        kind: "info",
        id: "dev-global-crop",
        title: "Crop is global (Base only)",
        message: "Switch to Base to crop, straighten, rotate, or flip the photo.",
        actions: [{label: "Switch to Base & Crop", run: () => { if (!canSingleEdit()) return; selectLayer(-1); toggleCrop(); }}],
      });
      return;
    }
    if (fsActive) exitFullscreen({restoreFocus: false});
    if (S.tool === "wb") setTool(null);
    if (S.before) setBefore(false);
    S.draft = {crop: clone(S.params.crop), rotate: S.params.rotate, flip_h: S.params.flip_h};
    setTool("crop");
    panels.setCropActive(true);
    focusCropPanel();
    updateGeometry({reset: true});
    cropTool.open();
    paintCropInfo();
    requestRender();
  }
  function closeCrop() {
    S.draft = null;
    S.angleBase = null;
    cropTool.close();
    setTool(null);
    panels.setCropActive(false);
    updateGeometry({reset: true});
    syncUI({invalidateMask: true});
    paintCropInfo();
  }
  function commitCrop() {
    if (S.tool !== "crop") return;
    const d = S.draft;
    const changed = JSON.stringify([d.crop, d.rotate, d.flip_h]) !== JSON.stringify([S.params.crop, S.params.rotate, S.params.flip_h]);
    S.params.crop = clone(d.crop);
    S.params.rotate = d.rotate;
    S.params.flip_h = d.flip_h;
    closeCrop();
    if (changed) { S.reset = false; commit("Crop"); } else requestRender();
  }
  function cancelCrop() {
    if (S.tool !== "crop") return;
    closeCrop();
    requestRender();
  }
  function onCropDraft(crop, {final}) {
    if (!S.draft) return;
    S.draft.crop = crop;
    cropTool.redraw();
    panels.sliders.get("crop.angle")?.set(crop.angle);
    if (final) paintCropInfo();
  }
  function onAngle(value, {final}) {
    if (!canSingleEdit()) return;
    const target = S.tool === "crop" ? S.draft : S.params;
    if (!S.angleBase) S.angleBase = G.cropToFrame(target.crop, S.W, S.H);
    const f = G.setAngle(S.angleBase, value, S.W, S.H);
    target.crop = G.frameToCrop(f, S.W, S.H);
    if (S.tool === "crop") {
      cropTool.redraw();
      if (final) { S.angleBase = null; paintCropInfo(); }
      return;
    }
    S.reset = false;
    if (!final) { updateGeometry(); requestRender({interactive: true}); return; }
    S.angleBase = null;
    updateGeometry();
    commit("Straighten", "crop.angle");
  }
  function rotateBy(dir) {
    if (!canSingleEdit() || activeLayer()) return;
    const t = S.tool === "crop" ? S.draft : S.params;
    t.rotate = (t.rotate + (dir > 0 ? 90 : 270)) % 360;
    if (S.tool === "crop") { updateGeometry({reset: true}); cropTool.redraw(); paintCropInfo(); requestRender(); return; }
    S.reset = false;
    updateGeometry({reset: true});
    commit(dir > 0 ? "Rotate right" : "Rotate left");
  }
  function flip() {
    if (!canSingleEdit() || activeLayer()) return;
    const t = S.tool === "crop" ? S.draft : S.params;
    t.flip_h = !t.flip_h;
    if (S.tool === "crop") { updateGeometry(); cropTool.redraw(); requestRender(); return; }
    S.reset = false;
    updateGeometry();
    commit("Flip horizontal");
  }
  function setAspectId(id) {
    aspectId = id;
    if (!canSingleEdit() || activeLayer()) return;
    if (S.tool !== "crop") toggleCrop();
    const r = cropRatio();
    if (r) {
      const f = G.setAspect(G.cropToFrame(S.draft.crop, S.W, S.H), r, S.W, S.H);
      S.draft.crop = G.frameToCrop(f, S.W, S.H);
    }
    cropTool.redraw();
    paintCropInfo();
  }
  function resetCrop() {
    if (!canSingleEdit() || activeLayer()) return;
    if (S.tool === "crop") {
      S.draft = {crop: clone(S.defaults.crop), rotate: S.defaults.rotate, flip_h: S.defaults.flip_h};
      S.angleBase = null;
      panels.sliders.get("crop.angle")?.set(S.defaults.crop.angle);
      updateGeometry({reset: true});
      cropTool.redraw();
      paintCropInfo();
      requestRender();
      return;
    }
    resetPanel("crop", ["crop", "rotate", "flip_h"], "Crop");
  }

  // ---- presets ------------------------------------------------------------------------------------
  async function loadPresets() {
    left.setPresets(null, {busy: true});
    try {
      const res = await api.get("/api/presets", {quiet: true, signal: ctx.signal});
      S.presets = res.presets;
      left.setPresets(res.presets);
    } catch (err) {
      if (err?.name === "AbortError") return;
      S.presets = null;
      left.setPresets(null);
    }
  }
  function applyPreset(p) {
    if (isMulti()) {
      if (!canBatchEdit()) return;
      return applyPresetToAll(p);
    }
    if (S.mode !== "edit") return;
    if (S.tool === "crop") closeCrop();
    if (S.before) setBefore(false);
    S.params = pasteGroups(S.params, p.params, p.groups);
    S.reset = false;
    commit(clampEditLabel(`Preset: ${p.name}`));
  }
  const others = () => S.selection.filter((id) => id !== S.id);
  function presetMenu(p, at) {
    const multi = isMulti();
    const selN = S.selection.length;
    contextMenu(at, [
      multi
        ? {label: `Apply to all ${selN.toLocaleString("en-US")} selected photos`, glyph: "check", disabled: !canBatchEdit(), run: () => applyPresetToAll(p)}
        : {label: "Apply to this photo", glyph: "check", disabled: S.mode !== "edit", run: () => applyPreset(p)},
      {label: "Update with current settings", glyph: "refresh", disabled: !canSingleEdit(), run: () => updatePreset(p)},
      "-",
      {label: "Delete preset", glyph: "trash", danger: true, run: () => deletePreset(p)},
    ], {label: `Preset ${p.name}`});
  }
  async function savePreset() {
    if (!canSingleEdit()) return;
    const changed = changedGroups(S.params, S.defaults);
    const hasLayers = layersOf(S.params).length > 0;
    const res = await presetDialog({
      initial: changed.length ? changed.filter((g) => g !== "crop") : DEFAULT_COPY_GROUPS, changed,
      note: hasLayers ? "Brush layers are photo-local and are not saved in presets." : null,
      submit: async ({name, groups}) => {
        try {
          await api.post("/api/presets", {name, groups, params: stripLayers(S.params)}, {quiet: true});
        } catch (err) {
          throw new Error(err?.code === "conflict" ? `A preset named "${name}" exists already.` : err?.message || String(err));
        }
      },
    });
    if (res) { ctx.ui.toast({kind: "success", title: `Preset "${res.name}" saved`, message: res.groups.map((g) => GROUP_LABELS[g] || g).join(", ")}); loadPresets(); }
  }
  async function updatePreset(p) {
    if (!canSingleEdit()) return;
    try {
      await api.post("/api/presets", {id: p.id, name: p.name, groups: p.groups, params: stripLayers(S.params)}, {quiet: true});
      ctx.ui.toast({kind: "success", title: `Preset "${p.name}" updated`});
      loadPresets();
    } catch (err) {
      ctx.ui.toast({kind: "error", title: "Could not update the preset", message: err?.message || String(err)});
    }
  }
  async function deletePreset(p) {
    const ok = await ctx.ui.confirm({title: `Delete preset "${p.name}"?`, message: "Photos it was applied to keep their settings.", confirmLabel: "Delete", destructive: true});
    if (!ok) return;
    try {
      await api.del(`/api/presets/${p.id}`, {quiet: true});
      ctx.ui.toast({kind: "success", title: `Preset "${p.name}" deleted`});
    } catch (err) {
      ctx.ui.toast({kind: "error", title: "Could not delete the preset", message: err?.message || String(err)});
    }
    loadPresets();
  }
  async function applyPresetToAll(p) {
    await pasteTo(S.selection, {params: p.params, groups: p.groups}, `Preset "${p.name}"`);
  }

  // ---- copy / paste / sync ----------------------------------------------------------------------------
  function clipboardText(c) {
    return c ? `Clipboard: ${c.groups.length === GROUP_NAMES.length ? "all settings" : c.groups.map((g) => GROUP_LABELS[g] || g).join(", ")}${c.name ? ` from ${c.name}` : ""}` : "";
  }
  async function copySettings() {
    if (!canSingleEdit()) return;
    const changed = changedGroups(S.params, S.defaults);
    const hasLayers = layersOf(S.params).length > 0;
    const groups = await chooseGroups({
      title: "Copy settings",
      message: "Choose the settings to copy from this photo.",
      note: hasLayers ? "Brush layers are photo-local and are not copied." : null,
      confirmLabel: "Copy",
      initial: clipboard?.groups || DEFAULT_COPY_GROUPS,
      changed,
      cls: "copy-dialog",
    });
    if (!groups) return;
    clipboard = {params: stripLayers(S.params), groups, from: S.id, name: S.asset?.name || null};
    try { localStorage.setItem(CLIPBOARD_KEY, JSON.stringify(clipboard)); } catch { /* private mode */ }
    left.setClipboard(clipboardText(clipboard));
    ctx.ui.toast({kind: "success", id: "dev-clip", title: "Settings copied", message: groups.map((g) => GROUP_LABELS[g] || g).join(", ")});
  }
  async function pasteSettings() {
    if (isMulti()) {
      if (!canBatchEdit()) return;
      return pasteToTargets(S.selection);
    }
    if (S.mode !== "edit") return;
    if (!clipboard) { ctx.ui.toast({kind: "info", id: "dev-clip", title: "Nothing to paste", message: `Copy settings first (${ctx.keys.format("Mod+Shift+C")}).`}); return; }
    if (S.tool === "crop") closeCrop();
    if (S.before) setBefore(false);
    S.params = pasteGroups(S.params, clipboard.params, clipboard.groups);
    S.reset = false;
    commit("Paste settings");
    ctx.ui.toast({kind: "success", id: "dev-clip", title: "Settings pasted", message: clipboard.groups.map((g) => GROUP_LABELS[g] || g).join(", ")});
  }
  async function syncSettings(targetOverride = null) {
    if (S.mode !== "edit") return;
    const targets = targetOverride
      ? [...new Set(targetOverride)].filter((id) => Number.isSafeInteger(id) && id > 0 && id !== S.id)
      : others();
    if (!targets.length) { ctx.ui.toast({kind: "info", id: "dev-sync", title: "Nothing to sync to", message: "Select multiple photos in the filmstrip (Ctrl/Cmd+click or Shift+click) or Library to sync."}); return; }
    if (S.tool === "crop") commitCrop();
    const token = S.loadToken;
    const changed = changedGroups(S.params, S.defaults);
    const hasLayers = layersOf(S.params).length > 0;
    const groups = await chooseGroups({
      title: `Sync settings to ${targets.length} photo${targets.length === 1 ? "" : "s"}`,
      message: `The chosen settings of ${S.asset?.name || "this photo"} replace theirs; their other settings stay.`,
      note: hasLayers ? "Brush layers are photo-local: source layers are not synced and target layers are preserved." : null,
      confirmLabel: "Synchronize",
      initial: changed.length ? changed.filter((g) => g !== "crop") : DEFAULT_COPY_GROUPS,
      changed,
      cls: "sync-dialog",
    });
    if (!groups || token !== S.loadToken || S.stopped || S.mode !== "edit") return;
    if (S.saver && (S.saver.dirty || S.saver.state === "error")) {
      const saveState = await S.saver.flush();
      if (token !== S.loadToken || S.stopped || S.mode !== "edit") return;
      if (saveState === "error") {
        ctx.ui.toast({kind: "error", id: "dev-sync", title: "Could not save this photo first", message: S.saver.error?.message || "Save the active photo's edits before syncing."});
        return;
      }
    }
    await pasteTo(targets, {params: stripLayers(S.params), groups}, "Settings");
  }
  async function pasteTo(ids, {params, groups}, what) {
    const targets = [...new Set((ids || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
    if (!targets.length) return;
    const token = S.loadToken;
    if (targets.includes(S.id) && S.mode === "edit") {
      if (S.tool === "crop") commitCrop();
      if (S.saver && (S.saver.dirty || S.saver.state === "error")) {
        const saveState = await S.saver.flush();
        if (token !== S.loadToken || S.stopped) return;
        if (saveState === "error") {
          ctx.ui.toast({kind: "error", id: "dev-sync", title: "Could not save this photo first", message: S.saver.error?.message || "Save the active photo's edits before applying settings."});
          return;
        }
      }
    }
    let painted = 0;
    const {updated, skipped, records, afterDocs, failedCount, error, afterError} = await executeDevelopPaste({
      api,
      history: ctx.history,
      ids: targets,
      params,
      groups,
      what,
      nameFor: (id) => (id === S.id ? S.asset?.name : strip.get(id)?.name) || `Photo ${id}`,
      onChunkUpdated: (chunkUpdated) => {
        for (const u of chunkUpdated) {
          if (painted >= 200) break;
          strip.update({id: u.id, edit_rev: u.edit_rev});
          painted++;
        }
      },
    });
    if (token === S.loadToken && !S.stopped && S.mode === "edit" && S.id != null && afterDocs?.has(S.id)) {
      const doc = afterDocs.get(S.id);
      if (S.saver && typeof doc.edit_rev === "number") S.saver.adopt(doc.edit_rev, doc.params);
      if (S.asset && typeof doc.edit_rev === "number") S.asset.edit_rev = doc.edit_rev;
      if (S.tool === "crop") closeCrop();
      if (S.before) setBefore(false);
      S.params = doc.params ? fullParams(doc.params) : clone(S.defaults);
      S.reset = doc.params === null;
      S.history?.push(clampEditLabel(what === "Settings" ? "Paste settings" : what), clone(S.params), {reset: S.reset});
      afterChange();
      paintSave("saved");
    }
    const unsupported = skipped.filter((s) => s.reason === "unsupported_file").length;
    const unchanged = skipped.filter((s) => s.reason === "unchanged").length;
    const otherSkipped = skipped.length - unsupported - unchanged;
    const details = [
      unchanged ? `${unchanged} unchanged` : null,
      unsupported ? `${unsupported} cannot be developed` : null,
      otherSkipped ? `${otherSkipped} skipped` : null,
    ].filter(Boolean).join(", ");
    if (error) {
      if (updated.length) {
        const msg = [
          details || null,
          `${failedCount} not synced (${error?.message || String(error)})`,
          records.length ? "Applied changes can be undone." : null,
        ].filter(Boolean).join(". ");
        ctx.ui.toast({
          kind: "warn",
          id: "dev-sync",
          title: `${what} partially applied to ${updated.length} photo${updated.length === 1 ? "" : "s"}`,
          message: msg,
        });
      } else {
        ctx.ui.toast({kind: "error", id: "dev-sync", title: "Sync failed", message: error?.message || String(error)});
      }
      return;
    }
    if (afterError && updated.length && !records.length) {
      ctx.ui.toast({
        kind: "warn",
        id: "dev-sync",
        title: `${what} applied to ${updated.length} photo${updated.length === 1 ? "" : "s"}`,
        message: [details || null, "Undo history could not be recorded for this sync."].filter(Boolean).join(". "),
      });
      return;
    }
    ctx.ui.toast(updated.length
      ? {kind: "success", id: "dev-sync", title: `${what} applied to ${updated.length} photo${updated.length === 1 ? "" : "s"}`, message: details}
      : {kind: unsupported && !unchanged ? "warn" : "info", id: "dev-sync", title: unsupported && unsupported === skipped.length ? "No selected photos can be developed" : "No photos updated", message: details});
  }

  // ---- saving ---------------------------------------------------------------------------------------
  const SAVE_TEXT = {saved: "Saved", pending: "Unsaved", saving: "Saving…", error: "Not saved", idle: "–"};
  const SAVE_TONE = {saved: "good", pending: "attention", saving: "attention", error: "error", idle: "dim"};
  function paintSave(state, info) {
    saveBadge.dataset.state = state;
    saveBadge.className = `dev-save badge ${SAVE_TONE[state] || ""}`;
    setText(saveBadge, SAVE_TEXT[state] || state);
    setTip(saveBadge, state === "error" ? `Saving failed: ${info?.error?.message || S.saver?.error?.message || ""}. Click to retry.` : state === "saved" ? `Saved (revision ${S.saver?.rev ?? 0})` : "Saving automatically");
  }

  // ---- photos ---------------------------------------------------------------------------------------
  function routeSearch(route, id, {idsOverride = undefined} = {}) {
    const p = new URLSearchParams(route.params);
    if (id != null) p.set("id", String(id));
    else p.delete("id");
    if (idsOverride !== undefined) {
      if (idsOverride.length) p.set("ids", idsOverride.join(","));
      else p.delete("ids");
    }
    return p.toString();
  }
  async function flushActiveBeforeClone(targetIds) {
    if (!targetIds.includes(S.id)) return true;
    if (S.tool === "crop") commitCrop();
    if (S.saver && (S.saver.dirty || S.saver.state === "error")) {
      const saveState = await S.saver.flush();
      if (saveState === "error") {
        ctx.ui.toast({kind: "error", id: "dev-clone-save", title: "Could not save this photo first", message: S.saver.error?.message || "Save edits before copying."});
        return false;
      }
    }
    return true;
  }
  function updateStripRouteAfterInsert(targetIds, created) {
    const newIds = created.map((a) => a.id);
    const rawIds = S.route.params.get("ids");
    const hasExplicitIds = Boolean(rawIds && rawIds.trim());
    let nextIds;
    if (hasExplicitIds) {
      const cur = [...new Set(rawIds.split(",").map(Number).filter((n) => Number.isSafeInteger(n) && n > 0))];
      nextIds = cur.slice();
      for (let k = 0; k < created.length; k++) {
        const srcId = targetIds[k] ?? S.id;
        const pos = nextIds.indexOf(srcId);
        if (pos >= 0) nextIds.splice(pos + 1, 0, created[k].id);
        else nextIds.push(created[k].id);
      }
    }
    stripLoader.invalidate();
    if (created.length === 1) {
      const openId = created[0].id;
      stripSel.syncRoute(openId, {scope: null, routeIds: hasExplicitIds ? nextIds : []});
      ctx.navigate(`#develop?${routeSearch(S.route, openId, hasExplicitIds ? {idsOverride: nextIds} : {})}`);
    } else if (hasExplicitIds) {
      ctx.navigate(`#develop?${routeSearch(S.route, S.id, {idsOverride: nextIds})}`, {replace: true});
    } else {
      loadStrip(S.asset);
    }
  }
  async function stripVirtualCopy(targetIds) {
    try {
      const created = await createVirtualCopies({
        api, ui: ctx.ui, ids: targetIds,
        beforeRun: () => flushActiveBeforeClone(targetIds),
      });
      if (!created?.length || S.stopped) return;
      updateStripRouteAfterInsert(targetIds, created);
    } catch {
      /* api.js already reported the error toast */
    }
  }
  async function stripDuplicate(targetIds) {
    try {
      const created = await duplicateAssets({
        api, ui: ctx.ui, ids: targetIds,
        beforeRun: () => flushActiveBeforeClone(targetIds),
      });
      if (!created?.length || S.stopped) return;
      updateStripRouteAfterInsert(targetIds, created);
    } catch {
      /* api.js already reported the error toast */
    }
  }
  async function stripDelete(targetIds) {
    try {
      const res = await confirmAndDeleteAssets({
        api, ui: ctx.ui, ids: targetIds,
        beforeDelete: async (plan) => {
          // Preserve unsaved edits on any recoverable photo (an original, a paired stack member,
          // or a virtual copy being trashed alongside its master) so restoring from Trash keeps them.
          // Standalone virtual copies (mastersCount === 0) are hard-deleted, so flushing is skipped.
          if (plan.mastersCount <= 0 || !S.id) return true;
          const activeAffected = targetIds.includes(S.id)
            || plan.affectedMasterIds.includes(S.id)
            || (S.asset?.copy_of && plan.affectedMasterIds.includes(S.asset.copy_of));
          if (!activeAffected) return true;
          return flushActiveBeforeClone([S.id]);
        },
      });
      if (res.cancelled || S.stopped) return;
      const gone = new Set(res.ids);
      const order = stripLoader.order.length ? stripLoader.order : strip.order;
      const curIdx = order.indexOf(S.id);
      const surviving = order.filter((id) => !gone.has(id));
      const rawIds = S.route.params.get("ids");
      const hasExplicitIds = Boolean(rawIds && rawIds.trim());
      const nextExplicitIds = hasExplicitIds
        ? [...new Set(rawIds.split(",").map(Number).filter((n) => Number.isSafeInteger(n) && n > 0 && !gone.has(n)))]
        : undefined;

      // Close saver after delete (recoverable edits were already flushed above; standalone VC edits are discarded).
      if (gone.has(S.id)) {
        if (S.saver) { S.saver.close(); S.saver = null; }
        lastPhoto = null;
      }
      stripLoader.invalidate();

      if (gone.has(S.id)) {
        const nextId = surviving[Math.min(Math.max(0, curIdx), surviving.length - 1)] ?? null;
        if (nextId != null) {
          stripSel.syncRoute(nextId, {scope: null, routeIds: hasExplicitIds ? nextExplicitIds : []});
          ctx.navigate(`#develop?${routeSearch(S.route, nextId, hasExplicitIds ? {idsOverride: nextExplicitIds} : {})}`, {replace: true});
        } else {
          stripSel.clear();
          ctx.navigate("#develop", {replace: true});
        }
      } else {
        const keptSel = S.selection.filter((id) => !gone.has(id));
        if (keptSel.length !== S.selection.length) {
          stripSel.syncRoute(S.id, {scope: null, routeIds: keptSel.length > 1 ? keptSel : []});
          paintSelection();
        }
        if (hasExplicitIds) {
          ctx.navigate(`#develop?${routeSearch(S.route, S.id, {idsOverride: nextExplicitIds})}`, {replace: true});
        } else {
          loadStrip(S.asset);
        }
      }
    } catch {
      /* api.js already reported the error toast */
    }
  }
  function syncInteractionState() {
    const multi = isMulti();
    if (multi) {
      if (S.tool === "crop" && S.mode === "edit" && S.draft) commitCrop();
      if (S.tool === "brush" || S.tool === "wb") {
        S.inspectMask = false;
        setTool(null);
      }
      if (S.before && S.mode === "edit") {
        setBefore(false);
        requestRender();
        requestHistogram();
      }
    }
    const switching = S.mode === "loading" && S.switching;
    const singleEditable = canSingleEdit();
    const multiLock = multi && S.mode !== "empty" && S.mode !== "error";
    const rightDisabled = switching ? multiLock : !singleEditable;
    const leftDisabled = switching ? false : S.mode !== "edit";
    const leftAllowBatch = switching ? multi : canBatchEdit();
    const toolsDisabled = switching ? multi : !singleEditable;

    if (switching) {
      editor.dataset.switching = "true";
      left.node.setAttribute("aria-busy", "true");
      rightScroll.setAttribute("aria-busy", "true");
    } else {
      delete editor.dataset.switching;
      left.node.removeAttribute("aria-busy");
      rightScroll.removeAttribute("aria-busy");
    }

    panels.setDisabled(rightDisabled);
    layersUI.setDisabled(rightDisabled);
    hist.setDisabled(rightDisabled);
    rightScroll.classList.toggle("is-multi-disabled", multiLock);
    rightScroll.setAttribute("aria-disabled", String(rightDisabled));
    rightScroll.inert = multiLock;
    multiBanner.hidden = !multiLock;
    if (multiLock) setText(multiBannerTitle, `${S.selection.length.toLocaleString("en-US")} photos selected`);

    left.setDisabled(leftDisabled, {allowBatch: leftAllowBatch});
    const syncActiveId = stripSel.active ?? S.id;
    const syncOthers = S.selection.filter((id) => id !== syncActiveId).length;
    left.setSync(syncOthers, S.selection.length);

    for (const b of [beforeBtn, cropBtn, pickBtn, brushBtn]) b.disabled = toolsDisabled;
    clipBtn.disabled = multiLock;
    fullscreenBtn.disabled = S.mode === "empty" || !S.id;
    setTip(exportBtn, multi ? `Export ${S.selection.length.toLocaleString("en-US")} selected photos` : "Export this photo", "Mod+Shift+E");

    if (S.mode === "edit") syncUI({invalidateMask: true});
    else brushTool.setState({painting: false, showOverlay: false});
  }
  function paintSelection() {
    S.selection = stripSel.ids;
    strip.setSelection(S.selection, stripSel.active ?? S.id);
    syncInteractionState();
  }
  async function pasteToTargets(ids) {
    if (!clipboard) {
      ctx.ui.toast({kind: "info", id: "dev-clip", title: "Nothing to paste", message: `Copy settings first (${ctx.keys.format("Mod+Shift+C")}).`});
      return;
    }
    const list = [...new Set((ids || []).filter((n) => Number.isSafeInteger(n) && n > 0))];
    if (!list.length) return;
    if (list.length === 1 && list[0] === S.id) {
      if (S.mode === "edit") {
        if (S.tool === "crop") closeCrop();
        if (S.before) setBefore(false);
        S.params = pasteGroups(S.params, clipboard.params, clipboard.groups);
        S.reset = false;
        commit("Paste settings");
        ctx.ui.toast({kind: "success", id: "dev-clip", title: "Settings pasted", message: clipboard.groups.map((g) => GROUP_LABELS[g] || g).join(", ")});
      }
      return;
    }
    await pasteTo(list, {params: clipboard.params, groups: clipboard.groups}, "Settings");
  }
  function stripMenu(id, e) {
    const item = strip.get(id) || (id === S.id ? S.asset : null);
    const isActive = id === S.id;
    const inSelection = stripSel.has(id);
    const targetIds = inSelection ? (S.selection.length ? S.selection.slice() : [id]) : [id];
    const targetMulti = targetIds.length > 1;
    const canEdit = S.mode === "edit";
    const canDevelop = !(item?.develop && !item.develop.ok);
    const syncTargets = inSelection ? others() : (id !== S.id ? [id] : []);
    const canSync = canEdit && syncTargets.length > 0 && (inSelection || canDevelop);
    const canPaste = !!clipboard && (inSelection
      ? (canEdit || targetIds.some((tid) => tid !== S.id && strip.get(tid)?.develop?.ok !== false))
      : (isActive ? canEdit : canDevelop));
    const canReset = inSelection
      ? (targetMulti ? canBatchEdit() : canEdit)
      : (isActive ? canEdit : canDevelop);
    const flushIfActive = targetIds.includes(S.id) ? () => S.saver?.flush() : null;

    const items = [];
    if (!isActive) {
      items.push({label: "Open in Develop", glyph: "develop", run: () => onStripSelect(id, {})});
    }
    items.push({label: "Show in Library", glyph: "grid", keys: "G", run: () => ctx.navigate(`#library/grid?id=${id}`)});
    items.push("-");
    items.push(exportMenuItem(ctx, {
      ids: targetIds,
      openDialog: () => exportPhotos(targetIds),
      beforeRun: flushIfActive,
    }));
    items.push("-");
    items.push({
      label: "Copy settings…",
      glyph: "copy",
      keys: ctx.keys.format("Mod+Shift+C"),
      disabled: !isActive || !canSingleEdit(),
      run: () => copySettings(),
    });
    items.push({
      label: "Paste settings",
      glyph: "paste",
      keys: ctx.keys.format("Mod+Shift+V"),
      disabled: !canPaste,
      run: () => pasteToTargets(targetIds),
    });
    items.push({
      label: inSelection ? "Sync settings…" : "Sync settings to this photo…",
      glyph: "refresh",
      keys: inSelection ? ctx.keys.format("Mod+Shift+S") : null,
      disabled: !canSync,
      run: () => syncSettings(inSelection ? null : syncTargets),
    });
    if (isActive || targetMulti || canDevelop) {
      items.push("-");
      items.push({
        label: targetMulti ? "Reset settings on all selected" : "Reset settings",
        glyph: "undo",
        danger: true,
        disabled: !canReset,
        run: () => resetPhotos(targetIds),
      });
    }
    items.push("-");
    items.push({
      label: "Create virtual copy",
      glyph: "layers",
      keys: ctx.keys.format("Mod+'"),
      run: () => stripVirtualCopy(targetIds),
    });
    items.push({
      label: "Duplicate",
      glyph: "copy",
      run: () => stripDuplicate(targetIds),
    });
    items.push("-");
    items.push({
      label: "Delete…",
      glyph: "trash",
      danger: true,
      run: () => stripDelete(targetIds),
    });
    contextMenu(e, items, {label: item?.name ? `Photo ${item.name}` : "Photo"});
  }
  function onStripSelect(id, mods) {
    const res = stripSel.click(id, mods, stripLoader.order.length ? stripLoader.order : strip.order);
    paintSelection();
    if (res.active != null && res.active !== S.id) goTo(res.active);
  }
  function selectAllStrip() {
    const order = stripLoader.order.length ? stripLoader.order : strip.order;
    if (order.length <= 1) return;
    stripSel.selectAll(order);
    paintSelection();
  }
  function goTo(id) {
    if (id === S.id) return;
    ctx.navigate(`#develop?${routeSearch(S.route, id)}`);
  }
  function step(d) {
    const n = strip.neighbour(d);
    if (!n) return;
    stripSel.stepTo(n.id);
    paintSelection();
    goTo(n.id);
  }

  // Leave the open photo: apply an open crop, stop its renders, save its edit. A saver that
  // cannot finish (daemon away, a slow PUT) is not dropped: it keeps retrying in the background
  // (`orphans`, module level) and says so, so no edit is lost by moving on.
  // When switching to a different photo (`waitSave: false`), the flush starts immediately in the
  // background instead of stalling the next photo's /api/develop/open.
  async function closePhoto({waitSave = true} = {}) {
    panels.finishInteraction({commit: S.mode === "edit"});
    dragging = false;
    endPriorityLoading();
    clearTimeout(deferredTimer);
    deferredTimer = 0;
    deferredFollowup = null;
    if (S.tool === "crop") commitCrop();
    if (S.tool === "brush") setTool(null);
    S.selectedLayer = -1;
    S.inspectMask = false;
    brushTool.setState({painting: false, showOverlay: false});
    const saver = S.saver;
    const session = S.session;
    const closedId = S.id;
    const name = S.asset?.name || (S.id ? `photo ${S.id}` : "");
    S.session = null;
    S.saver = null;
    paintFullRes();
    renderLW.cancel();
    histLW.cancel();
    clearTimeout(notReadyTimer);
    clearTimeout(histTimer);
    if (session) trackClose(closedId, api.post("/api/develop/close", {session}, {quiet: true, priority: "low"}).catch(() => {}));
    if (!saver) return;
    if (!saver.dirty && saver.state !== "error") {
      saver.close();
      return;
    }
    if (!waitSave) {
      orphans.add(saver);
      saver.orphanName = name;
      Promise.race([saver.flush(), new Promise((r) => setTimeout(r, 5000))]).then(() => {
        if (saver.dirty || saver.state === "error") {
          ctx.ui.toast({kind: "warn", id: `dev-orphan-${name}`, title: `The last edit of ${name} is not saved yet`, message: "It is retried in the background until the daemon takes it."});
        } else {
          orphans.delete(saver);
          saver.close();
        }
      });
      return;
    }
    await Promise.race([saver.flush(), new Promise((r) => setTimeout(r, 5000))]);
    if (saver.dirty || saver.state === "error") {
      orphans.add(saver);
      saver.orphanName = name;
      ctx.ui.toast({kind: "warn", id: `dev-orphan-${name}`, title: `The last edit of ${name} is not saved yet`, message: "It is retried in the background until the daemon takes it."});
    } else {
      saver.close();
    }
  }

  function setMode(mode) {
    if (mode === "empty" && fsActive) exitFullscreen({restoreFocus: false});
    if (mode !== "loading") S.switching = false;
    S.mode = mode;
    editor.hidden = mode === "empty";
    startPage.hidden = mode !== "empty";
    syncInteractionState();
    root.dataset.state = mode;
  }

  function clearNonEditablePanels() {
    hist.set(null);
    panels.curve()?.setHistogram(null);
    panels.clearLayerLock();
    layersUI.sync({params: null, selectedLayer: -1, painting: false, brush: S.brush, inspectMask: false});
    left.setHistory([], -1, []);
    paintSave("idle");
  }

  // Separate from the editable canvas. Only a current revision may cover the
  // empty canvas, never a rendered frame, a tool overlay or an error.
  let openingKey = null;
  let openingGen = 0;
  let openingRecs = []; // [{kind, url, img, loaded, visible}]
  function releaseOpeningRec(rec) {
    rec.img.onload = null;
    rec.img.onerror = null;
    if (rec.img.parentNode === opening) rec.img.remove();
    if (rec.kind === "preview" && rec.loaded && rec.url && previewPreloader.retain(rec.url, rec.img)) return;
    rec.img.removeAttribute("src");
  }
  function clearOpening() {
    openingGen++;
    openingKey = null;
    for (const rec of openingRecs) releaseOpeningRec(rec);
    openingRecs = [];
    for (const img of [...opening.children]) {
      img.onload = null;
      img.onerror = null;
      img.removeAttribute("src");
    }
    opening.replaceChildren();
  }
  function decodeOpeningImg(img) {
    if (typeof img?.decode !== "function") return Promise.resolve(true);
    return img.decode().then(() => true, () => false);
  }
  function showOpening(a) {
    if (!a?.sha || a.edit_rev == null || S.paintedSeq >= 0 || S.stopped) return;
    const key = `${S.id}:${a.sha}:${a.edit_rev}`;
    if (key === openingKey) return;
    const samePhoto = openingKey && openingKey.startsWith(`${S.id}:`);
    const priorVisible = samePhoto ? openingRecs.filter((r) => r.visible && r.loaded) : [];
    const dropNow = openingRecs.filter((r) => !priorVisible.includes(r));
    for (const rec of dropNow) releaseOpeningRec(rec);
    openingRecs = priorVisible.slice();
    openingKey = key;
    const myGen = ++openingGen;
    const myToken = S.loadToken;
    const tUrl = api.thumbURL(a);
    const pUrl = api.previewURL(a);
    const cachedFull = Boolean(pUrl && previewPreloader.isReady(pUrl));
    let fullShown = false;

    const notePreview = () => {
      if (activeOpenRec && activeOpenRec.token === myToken && activeOpenRec.tPreview == null) {
        activeOpenRec.tPreview = now() - activeOpenRec.tStart;
      }
    };
    const clearPrior = () => {
      for (const old of priorVisible.splice(0)) {
        const idx = openingRecs.indexOf(old);
        if (idx >= 0) openingRecs.splice(idx, 1);
        releaseOpeningRec(old);
      }
    };
    const reveal = (rec) => {
      if (myGen !== openingGen || myToken !== S.loadToken || S.paintedSeq >= 0 || S.stopped) return;
      if (!openingRecs.includes(rec)) return;
      if (rec.kind === "thumb" && fullShown) return;
      if (rec.kind === "preview") {
        fullShown = true;
        previewPreloader.retain(rec.url, rec.img);
      }
      rec.loaded = true;
      rec.visible = true;
      rec.img.hidden = false;
      clearPrior();
      if (S.mode === "loading") stageMsg.hidden = true;
      notePreview();
    };
    const startImg = (kind, url, {syncDecode = false} = {}) => {
      if (!url) return;
      const img = el("img", {alt: "", decoding: syncDecode ? "sync" : "async", hidden: true});
      if ("fetchPriority" in img) {
        try { img.fetchPriority = "high"; } catch { /* ignore */ }
      }
      const rec = {kind, url, img, loaded: false, visible: false};
      openingRecs.push(rec);
      opening.append(img);
      const onLoaded = () => {
        if (myGen !== openingGen || myToken !== S.loadToken || S.paintedSeq >= 0 || S.stopped) return;
        if (syncDecode && img.complete && img.naturalWidth > 0) {
          reveal(rec);
          return;
        }
        decodeOpeningImg(img).then((ok) => {
          if (!ok) return;
          reveal(rec);
        });
      };
      img.onload = onLoaded;
      img.onerror = () => {
        if (myGen !== openingGen || myToken !== S.loadToken) return;
        if (kind === "preview" && cachedFull && tUrl && !openingRecs.some((r) => r.kind === "thumb")) {
          startImg("thumb", tUrl);
        }
      };
      img.src = url;
      if (img.complete && img.naturalWidth > 0) {
        img.onload = null;
        if (kind === "preview" && cachedFull) {
          reveal(rec);
        } else if (kind === "thumb") {
          // Cached filmstrip/grid thumbnail: show immediately without waiting an extra microtask.
          reveal(rec);
        } else {
          onLoaded();
        }
      }
    };

    if (cachedFull) {
      startImg("preview", pUrl, {syncDecode: true});
      return;
    }
    if (tUrl) startImg("thumb", tUrl);
    if (pUrl) startImg("preview", pUrl);
  }

  let detailCtl;
  async function openPhoto(id) {
    const token = ++S.loadToken;
    const tStart = now();
    stripLoader.cancel();
    detailCtl?.abort();
    detailCtl = new AbortController();

    // Seed summaries & find already-known metadata synchronously (filmstrip cache or Library handoff)
    // so the selected photo displays immediately before any network round-trip.
    const handoff = S.route.handoff?.module === "develop" ? S.route.handoff : null;
    if (handoff?.summaries?.length) strip.seed(handoff.summaries);
    const known = (handoff?.asset?.id === id ? handoff.asset : null)
      || strip.get(id)
      || (S.asset?.id === id ? S.asset : null);
    const knownPreviewUrl = known?.sha && known.edit_rev != null && known.kind !== "video" ? api.previewURL(known) : null;

    // Selected photo priority: abort speculative preloads for other photos (keeping this photo's
    // preview if already warming/decoded) and briefly pause non-selected filmstrip thumb loads.
    previewPreloader.pause({preserve: knownPreviewUrl});
    strip.setPriorityLoading(true);
    clearTimeout(priorityTimer);
    priorityTimer = setTimeout(() => endPriorityLoading(), 350);

    const openRec = {
      id,
      token,
      tStart,
      tPreview: null,
      tOpen: null,
      tCanvas: null,
      fromCache: Boolean(known),
      fromHandoff: Boolean(handoff?.asset?.id === id),
      previewCached: Boolean(knownPreviewUrl && previewPreloader.isReady(knownPreviewUrl)),
    };
    activeOpenRec = openRec;
    debug.push("opens", openRec);

    const prevAsset = S.asset;
    const preserveUI = S.mode === "edit" || (S.mode === "loading" && S.switching);
    clearOpening();
    closePhoto({waitSave: false});
    S.switching = preserveUI;
    Object.assign(S, {id, asset: null, open: null, caps: null, params: null, defaults: null, history: null, saved: [], before: false, selectedLayer: -1, inspectMask: false, paintedSeq: -1, lastFinalKey: null});
    stripSel.ensureActive(id);
    S.selection = stripSel.ids;
    strip.setSelection(S.selection, stripSel.active ?? S.id);
    setMode("loading");
    setBefore(false);
    if (S.tool) setTool(null);
    view.clear();
    if (preserveUI) hist.beginSwitch();
    else {
      hist.set(null);
      panels.curve()?.setHistogram(null);
    }
    if (known) setAsset(!known.folder && prevAsset?.folder && prevAsset.folder_id === known.folder_id ? {...known, folder: prevAsset.folder} : known);
    else {
      setText(title, `Photo ${id}`);
      setText(sub, "");
      hist.setInfo("");
      left.setInfo([["File", "–"], ["Folder", "–"], ["Camera", "–"], ["Lens", "–"], ["Exposure", "–"], ["Captured", "–"], ["Size", "–"]]);
    }
    if (!preserveUI || saveBadge.dataset.state !== "saved") paintSave("idle");
    stageMsg.hidden = false;
    stageMsg.replaceChildren(spinner(), el("span.muted", "Opening…"));
    if (known) showOpening(known);
    lastPhoto = {id, search: routeSearch(S.route, id)};
    root.dataset.id = String(id);

    const current = () => token === S.loadToken && !S.stopped;
    // Only wait for a background save or close if we are reopening that exact same photo.
    if (hasOrphanAsset(id)) await flushOrphanAsset(id);
    if (pendingCloses.has(id)) await waitPendingClose(id);
    await ctx.history.currentOp();
    if (!current()) return;

    let open;
    let detail;
    try {
      // Send /api/develop/open FIRST at high priority before metadata detail & strip requests.
      const request = api.post("/api/develop/open", {id}, {quiet: true, priority: "high"});
      detail = api.get(`/api/assets/${id}`, {quiet: true, signal: detailCtl.signal}).then((r) => {
        if (!current() || r.asset.id !== id) return;
        const a = r.asset;
        if (S.saver && S.saver.rev > a.edit_rev) a.edit_rev = S.saver.rev;
        setAsset(a);
        if (S.mode === "loading") showOpening(a);
        if (S.mode === "unsupported") showUnsupportedPreview(a);
      }, () => {});
      // Explicit selections, filters, or already-known folder metadata start the strip right away.
      if (!loadStrip(S.asset)) detail.then(() => {
        if (current() && !loadStrip(S.asset)) strip.set([], id);
      });
      open = await request;
      // While a remote original is in flight the defaults are placeholders. Open joins
      // the same session and waits for its source; don't start an edit with generic colour
      // (or the wrong crop) just because the first request timed out waiting for it.
      const deadline = now() + 30000;
      while (open.base?.state === "fetching" && token === S.loadToken && !S.stopped) {
        if (now() >= deadline) throw new Error("Still fetching the original. Try opening this photo again.");
        setText(stageMsg.lastChild, "Fetching the original…");
        await new Promise((resolve) => setTimeout(resolve, 150));
        if (token !== S.loadToken || S.stopped) break;
        open = await api.post("/api/develop/open", {id}, {quiet: true, priority: "high"});
      }
    } catch (err) {
      if (open?.session && open.session !== S.session && S.id !== id) {
        trackClose(id, api.post("/api/develop/close", {session: open.session}, {quiet: true, priority: "low"}).catch(() => {}));
      }
      if (!current()) return;
      endPriorityLoading();
      clearNonEditablePanels();
      setMode("error");
      showStageMessage(err?.code === "not_implemented" ? "Develop is not available from the daemon yet." : err?.code === "root_offline" ? "The original is on a storage root that is offline." : "This photo could not be opened.", err);
      debug.push("errors", {where: "open", code: err?.code, message: err?.message});
      return;
    }
    if (!current()) {
      // Moved on while it opened (holding Right in the filmstrip): free the session unless we
      // already navigated back to this same photo (whose open may reuse the same session id).
      if (open?.session && open.session !== S.session && S.id !== id) {
        trackClose(id, api.post("/api/develop/close", {session: open.session}, {quiet: true, priority: "low"}).catch(() => {}));
      }
      return;
    }
    openRec.tOpen = now() - tStart;
    S.open = open;
    S.caps = open.capabilities;
    S.sha = open.sha;
    if (!open.capabilities?.develop) {
      endPriorityLoading();
      clearNonEditablePanels();
      setMode("unsupported");
      const reason = open.capabilities?.reason || "other";
      stageMsg.hidden = false;
      const msg = {jpeg: "JPEG files are not developed in v1.", tiff: "TIFF files are not developed in v1.", video: "Videos cannot be developed.", other: "This file cannot be developed.", unsupported_raw: "This RAW format has no decoder in v1.", damaged: "This file is damaged."}[reason] || "This file cannot be developed.";
      clearOpening();
      stageMsg.replaceChildren(el("strong", msg), el("p.muted", `Reason: ${reason}`));
      if (S.asset) showUnsupportedPreview(S.asset);
      stripLoader.painted();
      return;
    }
    showOpening(open);
    S.session = open.session;
    paintFullRes();
    S.defaults = fullParams(open.defaults);
    S.reset = open.params === null;
    S.params = open.params ? fullParams(open.params) : clone(S.defaults);
    const up = G.uprightSize(open.full, S.params.rotate);
    S.W = up.w;
    S.H = up.h;
    S.localSessionId = ++localSessionSeq;
    S.history = createHistory({label: "Open", params: clone(S.params), reset: S.reset});
    const openSha = open.sha;
    const saver = S.saver = createSaver({
      rev: open.edit_rev, stored: open.params,
      put: async (body) => {
        const t = now();
        const res = await api.put(`/api/assets/${id}/edit`, body, {quiet: true, expect: ["edit_conflict"]});
        debug.push("saves", {t, dt: now() - t, body, rev: res.edit_rev});
        return res;
      },
      onState: (st, info) => {
        if (orphans.has(saver)) { if (st === "saved") { orphans.delete(saver); saver.close(); } return; }
        if (S.saver === saver) paintSave(st, info);
      },
      onSaved: (res) => {
        if (S.asset && S.asset.id === res.id) S.asset.edit_rev = res.edit_rev;
        if (!S.stopped) strip.update({id: res.id, edit_rev: res.edit_rev, sha: openSha});
      },
      onConflict: (data) => {
        if (orphans.has(saver) || S.saver !== saver) return;
        const mine = S.loadToken;
        ctx.ui.toast({kind: "warn", id: "dev-conflict", title: `${S.asset?.name || "This photo"} was changed elsewhere`, message: "Your settings were kept and saved over the other change.",
          actions: [{label: "Use the other version", run: () => {
            // Only for the photo it was about, and only while it is still open.
            if (mine !== S.loadToken || S.stopped || S.mode !== "edit") return;
            restoreSaved({params: data.params, label: "Changed elsewhere"});
          }}]});
      },
      onError: (err) => debug.push("errors", {where: "save", code: err?.code, message: err?.message}),
    });
    saver.assetId = id;
    paintSave("saved");
    S.baseState = open.base?.state || null;
    baseBadge.hidden = S.baseState === "ready" || !S.baseState;
    baseBadge.lastChild.textContent = S.baseState === "fetching" ? "Fetching the original…" : "Decoding…";
    setMode("edit");
    stageMsg.hidden = true;
    updateGeometry({reset: true});
    paintHistory();
    paintCropInfo();
    left.setClipboard(clipboardText(clipboard));
    // Measure stage synchronously if ResizeObserver has not fired yet so first render starts immediately.
    if (!view.ready) view.measure();
    requestRender();
    // Defer histogram & saved-history until the first canvas frame paints (with a 300 ms safety ceiling)
    // so nothing contends with the first editable frame on the base render lock or HTTP pool.
    deferredFollowup = () => {
      if (!current()) return;
      requestHistogram();
      api.get(`/api/assets/${id}/edit/history?limit=50`, {quiet: true, priority: "low"}).then((res) => {
        if (token !== S.loadToken) return;
        S.saved = res.items || [];
        paintHistory();
      }).catch(() => {});
    };
    clearTimeout(deferredTimer);
    deferredTimer = setTimeout(() => runDeferredFollowup(), 300);
  }

  function setAsset(a) {
    S.asset = a;
    setText(title, a.name || `Photo ${a.id}`);
    const exp = [a.iso ? `ISO ${a.iso}` : null, a.shutter ? (a.shutter >= 1 ? `${a.shutter} s` : `1/${Math.round(1 / a.shutter)} s`) : null, a.aperture ? `f/${a.aperture}` : null, a.focal ? `${a.focal} mm` : null].filter(Boolean).join("  ");
    setText(sub, [a.copy_of ? `Virtual copy (${a.copy_name || "Copy"})` : null, a.model, exp].filter(Boolean).join(" · "));
    hist.setInfo(exp);
    ctx.setTitle(`${a.name} · Develop`);
    left.setInfo([
      ["File", a.name],
      ["Folder", a.folder || null], ["Camera", a.model || "–"], ["Lens", a.lens || "–"], ["Exposure", exp || "–"],
      ["Captured", a.captured_at ? a.captured_at.replace("T", " ") : "–"], ["Size", a.width ? `${a.width} × ${a.height}` : "–"],
      a.copy_of ? ["Copy", `${a.copy_name || "Copy"}${a.copy_master_name ? ` (shares ${a.copy_master_name})` : ""}`] : null,
    ].filter(Boolean));
  }

  // The filmstrip and the selection for Sync, from the route (see the header).
  function loadStrip(asset) {
    const params = S.route.params;
    const ids = [...new Set((params.get("ids") || "").split(",").map(Number).filter((n) => Number.isSafeInteger(n) && n > 0))];
    const filter = {};
    for (const k of FILTER_KEYS) if (params.has(k)) filter[k] = params.get(k);
    if (!ids.length && !Object.keys(filter).length) {
      if (!asset) return false;
      if (asset.folder_id) filter.folder = String(asset.folder_id);
    }
    const scope = JSON.stringify(ids.length ? ids : filter);
    stripSel.syncRoute(S.id, {scope, routeIds: ids});
    paintSelection();
    stripLoader.load(S.id, ids, Object.keys(filter).length ? filter : null);
    return true;
  }

  function showUnsupportedPreview(a) {
    const src = api.previewURL(a);
    if (!src) return;
    const existing = stageMsg.querySelector("img.dev-preview");
    if (existing) {
      if (existing.getAttribute("src") === src) return;
      existing.remove();
    }
    stageMsg.prepend(el("img.dev-preview", {alt: a.name || "", src}));
  }

  // ---- start page (no photo) -----------------------------------------------------------------------
  let chart = null;
  async function showStart() {
    hist.set(null);
    panels.curve()?.setHistogram(null);
    setMode("empty");
    ctx.setTitle("Develop");
    if (startPage.childElementCount) return;
    const grid = el("div.dev-pick-grid", spinner());
    const head = el("header.page-head", el("div", el("p.eyebrow", "Module"), el("h1", {tabindex: "-1"}, "Develop"), el("p", "Non-destructive RAW development. Open a photo from the Library, or pick one below.")));
    const pick = el("div.card", el("div.card-head", el("h2", "Open a photo"), el("p", "Recent RAW photos. In the Library, select photos and press D to develop them with the selection as the filmstrip.")), el("div.inset", grid));
    if (api.backendMode() === "mock") {
      chart = chartCard(ctx);
      startPage.append(head, pick, chart);
    } else {
      startPage.append(head, pick);
    }
    try {
      const res = await api.get(`/api/assets${api.query({kind: "raw", limit: 24})}`, {quiet: true, signal: ctx.signal});
      grid.replaceChildren();
      if (!res.items.length) grid.append(el("p.muted", "No RAW photos in the library yet. Import some first."));
      for (const a of res.items) {
        const img = el("img", {alt: "", loading: "lazy", src: api.thumbURL(a) || ""});
        const b = el("button.dev-pick", {type: "button", dataset: {id: String(a.id)}}, img, el("span", a.name));
        b.addEventListener("click", () => ctx.navigate(`#develop?id=${a.id}`));
        grid.append(b);
      }
    } catch (err) {
      if (err?.name === "AbortError") return;
      grid.replaceChildren(el("p.muted", `Photos cannot be listed yet: ${err?.code ? `${err.code}: ` : ""}${err?.message || err}`));
    }
  }

  // ---- route --------------------------------------------------------------------------------------
  async function route(r) {
    S.route = r;
    const id = Number(r.params.get("id"));
    if (!Number.isInteger(id) || id <= 0) {
      if (lastPhoto) { ctx.navigate(`#develop?${lastPhoto.search}`, {replace: true}); return; }
      await closePhoto();
      S.id = null;
      return showStart();
    }
    // A photo that failed to open is retried when it is navigated to again.
    if (id !== S.id || S.mode === "empty" || S.mode === "error") return openPhoto(id);
    lastPhoto = {id, search: routeSearch(r, id)};
    loadStrip(S.asset);
  }

  // ---- keys ---------------------------------------------------------------------------------------
  // Keys of PLAN 9 and a few more. Keys that keymap.js reserves for Develop must not use `when`:
  // a binding whose `when` is false lets the keyboard manager fall back to the reservation (a
  // "reserved" toast). They return false instead, which passes the key on as unhandled.
  const isMac = ctx.keys.format("Mod+A").startsWith("⌘");
  const undoKeyLabel = ctx.keys.format("Mod+Z");
  const redoKeysLabel = `${ctx.keys.format("Mod+Shift+Z")} / ${ctx.keys.format("Ctrl+Y")}`;
  const paintGlobalUndo = (hs = ctx.history.state()) => left.setGlobalUndoRedo(hs, {undoKey: undoKeyLabel, redoKeys: redoKeysLabel});
  ctx.onCleanup(ctx.history.subscribe(paintGlobalUndo));
  paintGlobalUndo();
  if (!flushRegistered.has(ctx.history)) {
    flushRegistered.add(ctx.history);
    ctx.history.registerFlushHook(flushOrphanAsset);
  }
  ctx.onCleanup(ctx.history.registerHost("develop", {
    applyLiveEdit({assetId, fromDoc, toDoc, label, direction, localSessionId, localTargetIndex}) {
      if (S.stopped || S.mode !== "edit" || S.id !== assetId || !S.params) return null;
      if (!sameEditDoc(desired(), fromDoc)) {
        return {
          status: "skipped",
          reason: "conflict",
          message: `${S.asset?.name || "This photo"} has newer edits; skipped to avoid overwriting them.`,
        };
      }
      if (S.tool === "crop") closeCrop();
      const nextReset = toDoc === null;
      const nextParams = nextReset ? clone(S.defaults) : fullParams(toDoc);
      const entries = S.history ? S.history.list() : [];
      const canJump = localSessionId != null
        && localSessionId === S.localSessionId
        && Number.isInteger(localTargetIndex)
        && localTargetIndex >= 0
        && localTargetIndex < entries.length
        && sameEditDoc(entries[localTargetIndex].reset ? null : canonical(entries[localTargetIndex].params), toDoc);
      if (canJump) {
        S.history.go(localTargetIndex);
      } else if (S.history) {
        const prefix = direction === "undo" ? "Undo" : "Redo";
        S.history.push(clampEditLabel(`${prefix}: ${label}`), clone(nextParams), {reset: nextReset});
      }
      S.params = nextParams;
      S.reset = nextReset;
      const verb = direction === "undo" ? "Undo" : "Redo";
      S.saver.set(desired(), clampEditLabel(`${verb}: ${label}`));
      afterChange();
      return {status: "applied", silent: true};
    },
    onExternalEditApplied(assetId, editRev) {
      if (!S.stopped && editRev != null) strip.update({id: assetId, edit_rev: editRev});
    },
    async flushAsset(assetId) {
      if (S.saver && S.saver.assetId === assetId) {
        await Promise.race([S.saver.flush(), new Promise((r) => setTimeout(r, 5000))]);
      }
    },
  }));

  const editing = () => canSingleEdit();
  const only = (cond, fn) => () => (cond() ? (fn(), true) : false);
  const keys = [
    {keys: "\\", label: "Before and after", group: "View", run: only(editing, () => toggleBefore())},
    {keys: "R", label: "Crop tool", group: "Tools", run: only(editing, () => toggleCrop())},
    {keys: "W", label: "White-balance picker", group: "Tools", run: only(editing, () => togglePicker())},
    {keys: "K", label: "Brush layer (paint mask)", group: "Tools", run: only(editing, () => toggleBrush())},
    {keys: "O", label: "Show or hide mask overlay", group: "Tools", run: only(() => editing() && !!activeLayer(), () => toggleMaskOverlay())},
    {keys: "X", label: "Switch paint / erase", group: "Tools", run: () => updateBrush({erase: !S.brush.erase}), when: () => S.tool === "brush"},
    {keys: "[", label: "Smaller brush", group: "Tools", run: () => updateBrush({size: S.brush.size * 0.8}), when: () => S.tool === "brush"},
    {keys: "]", label: "Larger brush", group: "Tools", run: () => updateBrush({size: S.brush.size * 1.25}), when: () => S.tool === "brush"},
    {keys: "{", label: "Less brush feather", group: "Tools", run: () => updateBrush({feather: Math.round((S.brush.feather - 0.1) * 100) / 100}), when: () => S.tool === "brush"},
    {keys: "}", label: "More brush feather", group: "Tools", run: () => updateBrush({feather: Math.round((S.brush.feather + 0.1) * 100) / 100}), when: () => S.tool === "brush"},
    {keys: "J", label: "Show clipping", group: "View", run: only(() => !isMulti(), () => toggleClipping())},
    {keys: "Z", label: "Zoom: fit or 1:1", group: "View", run: only(() => S.mode === "edit" && S.tool !== "crop", () => view.toggleZoom())},
    {keys: "F", label: "Fullscreen photo view", group: "View", run: only(() => S.mode !== "empty" && !!S.id, () => toggleFullscreen()), repeat: false},
    {keys: "Enter", label: "Apply crop or finish painting", group: "Tools", run: () => (S.tool === "crop" ? commitCrop() : finishBrush()), when: () => S.tool === "crop" || S.tool === "brush"},
    {keys: "Esc", label: "Cancel crop, finish painting, stop picker, or exit fullscreen", group: "Tools", run: () => (S.tool === "crop" ? cancelCrop() : S.tool === "brush" ? finishBrush() : S.tool ? setTool(null) : exitFullscreen()), when: () => !!S.tool || fsActive},
    {keys: "Mod+A", label: "Select all photos in filmstrip", group: "Photos", run: only(() => S.mode !== "empty" && (stripLoader.order.length > 1 || strip.order.length > 1), () => selectAllStrip())},
    {keys: "Mod+Shift+C", label: "Copy settings", group: "Settings", run: only(editing, () => copySettings())},
    {keys: "Mod+Shift+V", label: "Paste settings", group: "Settings", run: only(() => editing() || (isMulti() && canBatchEdit()), () => pasteSettings())},
    {keys: "Mod+Shift+S", label: "Sync settings to the selection", group: "Settings", run: only(() => S.mode === "edit", () => syncSettings())},
    {keys: "Mod+Shift+N", label: "New preset", group: "Settings", run: only(editing, () => savePreset())},
    {keys: "Mod+Z", label: "Undo the last edit", group: "Settings", run: () => { undo(); }},
    {keys: isMac ? ["Mod+Shift+Z", "Ctrl+Y", "Mod+Y"] : ["Mod+Shift+Z", "Ctrl+Y"], label: "Redo", group: "Settings", run: () => { redo(); }},
    {keys: "Left", label: "Previous photo", group: "Photos", run: only(() => S.mode !== "empty" && S.tool !== "crop" && S.tool !== "brush", () => step(-1))},
    {keys: "Right", label: "Next photo", group: "Photos", run: only(() => S.mode !== "empty" && S.tool !== "crop" && S.tool !== "brush", () => step(1))},
    {keys: "Mod+'", label: "Create virtual copy", group: "Photos", run: only(() => !!S.id && S.mode !== "empty", () => stripVirtualCopy(isMulti() ? S.selection : [S.id]))},
  ];
  for (const k of keys) ctx.keys.register(k);
  // Export (WP-D6): the open photo (or chosen filmstrip target(s)), after any open edit is saved
  // (the export reads the stored edit).
  async function exportPhotos(ids = null) {
    const list = Array.isArray(ids) && ids.length ? [...new Set(ids)] : (S.id ? [S.id] : []);
    if (!list.length || S.mode === "empty") return;
    const token = S.loadToken;
    const activeId = S.id;
    if (activeId != null && list.includes(activeId)) {
      if (S.tool === "crop") commitCrop();
      const saver = S.saver;
      if (saver && (saver.dirty || saver.state === "error")) {
        const saveState = await saver.flush();
        if (token !== S.loadToken || S.stopped || S.mode !== "edit" || S.saver !== saver) return;
        if (saveState === "error" || saver.state === "error" || saver.dirty) {
          ctx.ui.toast({
            kind: "error",
            id: "dev-export",
            title: "Could not save this photo first",
            message: saver.error?.message || "Save the active photo's edits before exporting.",
          });
          return;
        }
      }
    }
    for (const id of list) {
      if (hasOrphanAsset(id)) await flushOrphanAsset(id);
    }
    if (token !== S.loadToken || S.stopped || S.mode === "empty") return;
    const name = list.length === 1
      ? (list[0] === activeId ? (S.asset?.name || null) : (strip.get(list[0])?.name || null))
      : null;
    const x = await import("./export/dialog.js");
    if (token !== S.loadToken || S.stopped || S.mode === "empty") return;
    x.openExport(ctx, {from: "develop", ids: list, name});
  }
  async function exportPhoto() {
    if (!S.id || S.mode === "empty") return;
    return exportPhotos(isMulti() ? S.selection : [S.id]);
  }
  ctx.keys.register({keys: "Mod+Shift+E", label: "Export selected photos…", group: "Photos", run: only(() => !!S.id && S.mode !== "empty", () => exportPhoto())});

  // ---- events -------------------------------------------------------------------------------------
  let assetsTimer = 0;
  ctx.events.on("assets", (data) => {
    if (data.reason !== "edit" || !S.id) return;
    if (data.ids) {
      const othersEdited = data.ids.filter((id) => id !== S.id && strip.hasId(id)).slice(0, 1000);
      if (othersEdited.length) api.post("/api/assets/batch", {ids: othersEdited}, {quiet: true}).then((r) => r.items.forEach((a) => strip.update(a))).catch(() => {});
      if (!data.ids.includes(S.id)) return;
    }
    clearTimeout(assetsTimer);
    assetsTimer = setTimeout(() => checkExternalEdit(), 400);
  });
  async function checkExternalEdit() {
    const saver = S.saver;
    if (!saver || saver.dirty || S.mode !== "edit") return;
    const token = S.loadToken;
    try {
      const res = await api.get(`/api/assets/${S.id}/edit`, {quiet: true});
      if (token !== S.loadToken || saver !== S.saver || saver.dirty || res.edit_rev <= saver.rev) return;
      saver.adopt(res.edit_rev, res.params);
      if (S.asset && S.asset.id === S.id) S.asset.edit_rev = res.edit_rev;
      strip.update({id: S.id, edit_rev: res.edit_rev, sha: S.sha || S.asset?.sha});
      if (S.tool === "crop") closeCrop();
      S.params = res.params ? fullParams(res.params) : clone(S.defaults);
      S.reset = res.params === null;
      S.history.push("Changed elsewhere", clone(S.params), {reset: S.reset});
      afterChange();
      paintSave("saved");
    } catch { /* the next event or save will tell */ }
  }
  ctx.events.on("develop", (data) => {
    if (!S.session || data.session !== S.session) return;
    S.baseState = data.state;
    if (typeof data.full_res === "boolean" && S.caps) {
      const back = data.full_res && S.caps.full_res === false;
      S.caps = {...S.caps, full_res: data.full_res};
      paintFullRes();
      if (back && S.mode === "edit") { S.lastFinalKey = null; requestRender(); }
    }
    baseBadge.hidden = data.state === "ready";
    if (data.state === "ready" && S.mode === "edit" && !hist.data) requestHistogram();
    if (data.state === "fetching") baseBadge.lastChild.textContent = "Fetching the original…";
    if (data.state === "decoding") baseBadge.lastChild.textContent = "Decoding…";
    if (data.state === "failed") showStageMessage("The photo could not be decoded.", {code: "decode_failed", message: data.error || ""});
  });
  ctx.events.on("reconnect", () => { if (S.mode === "edit") { S.lastFinalKey = null; requestRender(); requestHistogram(); } });

  // A reload or a closed tab must not lose the last change: send it with keepalive.
  const onPageHide = () => {
    for (const saver of [S.saver, ...orphans]) {
      const body = saver?.pendingBody();
      if (!body) continue;
      if (api.backendMode() === "real") {
        try {
          fetch(`/api/assets/${saver.assetId}/edit`, {method: "PUT", keepalive: true, credentials: "omit", headers: {"X-OKPhotos": "1", "Content-Type": "application/json"}, body: JSON.stringify(body)});
        } catch { /* nothing more can be done at unload */ }
      } else {
        saver.flush();
      }
    }
  };
  addEventListener("pagehide", onPageHide);
  ctx.onCleanup(() => removeEventListener("pagehide", onPageHide));

  return {
    async start() {
      setMode("empty");
      editor.hidden = true;
      const initial = route(ctx.route);
      loadPresets();
      await initial;
    },
    async stop() {
      S.stopped = true;
      document.removeEventListener("fullscreenchange", onFullscreenChange);
      if (fsActive) exitFullscreen({restoreFocus: false});
      endPriorityLoading();
      clearTimeout(deferredTimer);
      deferredTimer = 0;
      deferredFollowup = null;
      stripLoader.cancel();
      previewPreloader.clear();
      strip.dispose();
      detailCtl?.abort();
      clearOpening();
      S.loadToken++;
      chart?.stop();
      clearTimeout(assetsTimer);
      await closePhoto({waitSave: true});
      brushTool.destroy();
      view.destroy();
      hist.destroy();
      panels.destroy();
    },
    route,
    libraryHash(target = "#library") {
      if (!S.id || S.mode === "empty") return null;
      const base = String(target || "#library").split("?")[0] || "#library";
      return `${base}?id=${S.id}`;
    },
    // For tests and the debug hook.
    state: () => ({
      id: S.id, mode: S.mode, session: S.session, params: S.params && clone(S.params), canonical: S.params && canonical(S.params), reset: S.reset,
      defaults: S.defaults && clone(S.defaults), tool: S.tool, draft: S.draft && clone(S.draft), before: S.before, clipping: S.clipping, fullscreen: fsActive,
      selectedLayer: S.selectedLayer, brush: {...S.brush}, inspectMask: S.inspectMask, maskOverlayVisible: isMaskOverlayVisible(),
      strokeStats: S.params ? docStrokeStats(S.params) : null, cursor: brushTool.cursorState(),
      saveState: S.saver?.state ?? null, rev: S.saver?.rev ?? null, history: S.history ? {index: S.history.index, labels: S.history.list().map((e) => e.label)} : null,
      view: {...view.view, C: view.C, D: view.D}, paintedSeq: S.paintedSeq, selection: S.selection.slice(), stripCount: strip.order.length,
      multiDisabled: rightScroll.classList.contains("is-multi-disabled"), W: S.W, H: S.H,
      render: renderLW.stats(), histogram: histLW.stats(), renderBusy: !renderLW.idle,
      frameCurrent: !!view.frame && view.frame.geomKey === view.geomKey, clipboard: clipboard && clone(clipboard), aspect: aspectId,
    }),
    setParam: (key, value, opts) => onParam(key, value, {final: true, ...opts}),
    revealStrip: (id) => strip.reveal(id),
    flush: () => S.saver?.flush(),
    stripStats: () => strip.stats(),
    previewCacheStats: () => previewPreloader.stats(),
    isPreviewReady: (url) => previewPreloader.isReady(url),
    updateStrip: (asset) => strip.update(asset),
  };
}
