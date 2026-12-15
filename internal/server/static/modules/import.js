// modules/import.js - the Import module (WP-D4, PLAN.md 6.14): import from any directory.
//
// One flow in five steps, all reachable from the keyboard:
//   1. Source: a typed path, a shortcut (cards, drives, home, recent: keys 1-9) or the folder
//      browser (GET /api/fs/list, GET /api/import/sources).
//   2. Destination: a library folder, existing or new; the source's subfolders are kept below it.
//   3. Scan (POST /api/import/scan, a job): live counts of new, duplicate, damaged and colliding
//      files, the kinds found, the inbox space check; cancellable.
//   4. Review: a virtualised grid of the scanned files with scan thumbnails and status badges,
//      filters by status and folder, include / exclude per file, per folder, all or none; the
//      damaged-file report. Duplicates and empty files are never imported, and say why.
//   5. Import (POST /api/import, a job): files, bytes, rate, current file, stored count, the
//      back-pressure pause and its reason; cancel with confirmation; the result summary and
//      "Show in Library", which opens the destination folder in the Library grid.
// A source inside a tier root offers "Add in place" (POST /api/import/in-place) instead.
//
// The module keeps its session (source, destination, scan, import job) in localStorage, so a
// reload re-attaches to a running scan or import, or shows the result of the last one. Running
// imports started elsewhere (another tab, or resumed by the daemon after a restart as a new job
// with the same import_id) are picked up from `job` and `import` events.
//
// Pure logic: import/model.js. Data: import/data.js. Parts: import/source.js, import/dest.js,
// import/grid.js, import/progress.js. Styles: modules/import.css.
import {el, setText, render} from "../lib/dom.js";
import {icon} from "../lib/icons.js";
import {button, segmented, sidebar, setTip, kbd} from "../lib/components.js";
import {bytes, count, plural, jobProgressText} from "../lib/format.js";
import * as M from "./import/model.js";
import {ScanItems, loadSession, saveSession, sessionOwner} from "./import/data.js";
import {createSource, fsErrorText} from "./import/source.js";
import {createDest} from "./import/dest.js";
import {createGrid} from "./import/grid.js";
import {createProgress, resultView, openDamagedReport} from "./import/progress.js";
import {openCreateFolderDialog} from "./library/folders.js";

const CSS = "./static/modules/import.css";
const FOLDERS_CSS = "./static/modules/library/folders.css";
const POLL_MS = 400;
const FILTER_LABELS = {all: "All", new: "New", duplicate: "Duplicates", damaged: "Damaged", collision: "Renamed"};

let instance = null;

export default {
  async mount(root, ctx) {
    instance = createImport(root, ctx);
    await instance.start();
  },
  unmount() {
    instance?.dispose();
    instance = null;
  },
  onRoute(route) { instance?.onRoute(route); },
};

function cssReady(href) {
  const link = [...document.querySelectorAll("link[rel=stylesheet]")].find((l) => l.getAttribute("href") === href);
  if (!link || link.sheet) return Promise.resolve();
  return new Promise((resolve) => { link.addEventListener("load", resolve, {once: true}); link.addEventListener("error", resolve, {once: true}); setTimeout(resolve, 3000); });
}

function createImport(root, ctx) {
  const api = ctx.api;
  const fmt = (k) => ctx.keys.format(k);
  const KEYS = {next: "Mod+Enter", cancel: "Esc", show: "G", reset: "N", report: "Shift+D", source: "S", browse: "B", dest: "F", files: "V"};
  const hint = Object.fromEntries(Object.entries(KEYS).map(([k, v]) => [k, fmt(v)]));

  // ---- state ---------------------------------------------------------------------------------------
  let phase = "setup";      // setup | scanning | review | importing | done
  let view = "browse";      // center: browse | scan
  let scan = null;          // GET /api/import/scan/{id} body (or the 202 ids while starting)
  let scanJob = null;       // its job (2.3)
  let scanNote = null;      // why the scan was dropped ("source changed", "expired")
  let importJob = null;     // the import or add-in-place job followed
  let importKind = null;    // "import" | "in_place"
  let importId = null;
  let importOwn = true;     // the followed import belongs to this session (we know its scan)
  let importEvt = null;     // the last `import` event of the followed job
  let importCtx = null;     // {source, dest, scanId, totalFiles, totalBytes, inPlaceFolder}
  let cancelling = false;
  let cache = null;         // the last cache body (API.md 8.5), for the pause reason
  let folders = [];
  let filter = "all";
  let folderFilter = null;
  let disposed = false;
  let pollTimer = 0;
  let pollBusy = false;
  let owner = null;         // whose session this is (backend and library, import/data.js)
  let session = {};         // loaded in start() once the owner is known
  const rate = new M.RateMeter();
  const sel = new M.ScanSelection([]);
  let viewPositions = [];
  const metrics = {scanStarted: 0, scanDone: 0, itemsLoaded: 0, filterMs: []};

  const items = new ScanItems(api, {onChange: (why) => itemsChanged(why)});

  // ---- parts -----------------------------------------------------------------------------------------
  const src = createSource({api, signal: ctx.signal, onChoose: (path, listing) => sourceChosen(path, listing), onListing: () => paintSteps(),
    // Enter in the path field: on to the destination.
    onSubmitted: () => { dest.input.focus(); dest.input.select(); },
    onLeave: () => leaveField()});
  const dest = createDest({
    onChange: () => destChanged(),
    onLeave: () => leaveField(),
    onCreateFolder: () => createDestFolder(),
  });
  // Esc in a field: back to where the keys work (the folder list, or the scanned files).
  function leaveField() { (view === "scan" && scan ? grid.node : src.list).focus({preventScroll: true}); }
  const grid = createGrid({
    thumbURL: (it) => (scan?.scan_id ? api.scanThumbURL(scan.scan_id, it.index) : null),
    onToggle: (pos, {folder}) => (folder ? toggleFolderOf(pos) : toggleItem(pos)),
    onActivate: () => paintActive(),
  });
  const progress = createProgress({onCancel: () => cancelImport(), keys: hint});

  // ---- DOM -------------------------------------------------------------------------------------------
  const stepNodes = ["Source", "Destination", "Scan", "Review", "Import"].map((t, i) => el("li.imp-step", {dataset: {step: String(i + 1)}}, el("span.imp-step-n", String(i + 1)), el("span", t)));
  const primaryBtn = el("button.primary.imp-primary", {type: "button"}, el("span", "Scan"));
  setTip(primaryBtn, "The next step", hint.next);
  primaryBtn.addEventListener("click", () => next());
  const statusLine = el("p.imp-status", {role: "status", "aria-live": "polite"});
  const head = el("header.imp-head",
    el("ol.imp-steps", {"aria-label": "Import steps"}, stepNodes),
    statusLine,
    el("span.imp-spacer"),
    primaryBtn);

  const scanBtn = button("Scan", () => { if (phase === "setup" || phase === "review") startScan(); }, {glyph: "search", cls: "imp-scan-btn"});
  const inPlaceBox = el("div.imp-inplace", {hidden: true});
  const lockNote = el("p.imp-lock.muted", {hidden: true}, "Locked while the import runs.");
  const foldersBox = el("div.imp-folders");
  const sideSections = el("div.imp-side-body",
    el("section.imp-sec.imp-sec-source", {"aria-label": "Source"},
      el("h3.imp-sec-title", el("span.imp-step-n", "1"), "Source", el("span.imp-sec-keys", kbd(hint.source), " ", kbd(hint.browse))),
      src.field,
      el("p.eyebrow.imp-sc-title", "Shortcuts"), src.shortcutList),
    el("section.imp-sec.imp-sec-dest", {"aria-label": "Destination"},
      el("h3.imp-sec-title", el("span.imp-step-n", "2"), "Destination", el("span.imp-sec-keys", kbd(hint.dest))),
      dest.field),
    el("section.imp-sec.imp-sec-scan", {"aria-label": "Scan"},
      el("h3.imp-sec-title", el("span.imp-step-n", "3"), "Scan"),
      el("p.muted.imp-sec-note", "The scan reads the source and changes nothing. Nothing is copied until you start the import."),
      el("div.actions", scanBtn), inPlaceBox, lockNote),
    el("section.imp-sec.imp-sec-folders", {"aria-label": "Source folders"},
      el("h3.imp-sec-title", el("span.imp-step-n", "4"), "Source folders"),
      foldersBox));
  const side = sidebar(sideSections, {side: "left", width: 380, min: 300, max: 560, storageKey: "okphotos.import.side", label: "Import source and destination"});

  // center
  const viewSwitch = segmented([{value: "browse", label: "Browse", glyph: "folder", title: "Folder browser", keys: hint.browse}, {value: "scan", label: "Scan result", glyph: "grid", title: "The scanned files", keys: hint.files}], {value: "browse", label: "Center view", onChange: (v) => setView(v, {focus: true})});
  const browsePane = el("div.imp-pane.imp-browse-pane", src.browser);
  const summary = el("section.imp-summary.card", {"aria-label": "Scan summary"});
  const topBox = el("div.imp-top");
  const filterSeg = segmented(M.FILTERS.map((f, i) => ({value: f, label: FILTER_LABELS[f], title: `Show ${FILTER_LABELS[f].toLowerCase()}`, keys: fmt(`Shift+${i + 1}`)})), {value: "all", label: "Show", onChange: (v) => setFilter(v)});
  const folderChip = el("span.imp-folder-chip", {hidden: true});
  const selSummary = el("span.imp-selsum");
  const allBtn = button("All", () => selectAll(true), {cls: "small", title: "Include every importable file", keys: fmt("Mod+A")});
  const noneBtn = button("None", () => selectAll(false), {cls: "small", title: "Exclude every file", keys: fmt("Mod+Shift+A")});
  const reportBtn = button("Damaged report", () => showReport(), {cls: "small", glyph: "warn", keys: hint.report});
  const gridBar = el("div.imp-gridbar", filterSeg, folderChip, el("span.imp-spacer"), selSummary, allBtn, noneBtn, reportBtn);
  const activeLine = el("p.imp-active", {"aria-live": "off"});
  const scanPane = el("div.imp-pane.imp-scan-pane", topBox, gridBar, grid.node, activeLine);
  const main = el("div.imp-main", el("div.imp-main-head", viewSwitch), browsePane, scanPane);
  // First run: there is no library to import into yet (the daemon answers 409 no_library).
  const noLibrary = el("div.notice.imp-nolib", {hidden: true, role: "status"},
    el("strong", "No library yet. "), "Imports need the three storage folders: set them in Settings, or restore a catalog backup. You can browse sources meanwhile.",
    el("span.imp-nolib-actions",
      el("button.small.primary", {type: "button", onclick: () => ctx.navigate("#settings")}, "Set storage folders"),
      el("button.small", {type: "button", onclick: () => ctx.navigate("#backup/restore")}, "Restore a backup")));
  let startStatus = null; // GET /api/status at start, until the store has one
  const hasNoLibrary = () => { const s = ctx.store.get().status || startStatus; return !!s && s.library == null; };
  const paintNoLibrary = () => {
    const missing = hasNoLibrary();
    noLibrary.hidden = !missing;
    dest.setCreateDisabled(missing);
  };
  ctx.onCleanup(ctx.store.subscribe(paintNoLibrary));
  const node = el("div.imp", head, noLibrary, el("div.imp-body", side, main));

  // ---- source and destination ------------------------------------------------------------------------
  function sourceChosen(path, listing) {
    if (phase === "importing") return;
    if (path) {
      dest.setSource(path);
      if (listing?.in_root?.role !== "backup" && listing?.in_root?.role !== "previews") dest.suggest(M.suggestDest(path));
    }
    if (scan && (phase === "review" || phase === "setup") && path !== scan.source) dropScan("The source changed: scan again.");
    if (phase === "done" && path) resetFlow({keepFields: true});
    src.markChosen();
    saveState();
    paint();
  }

  function destChanged() {
    if (phase === "importing") return;
    if (scan && phase === "review" && dest.value !== scan.dest_folder && !dest.problem) dropScan("The destination changed: scan again (name collisions depend on it).");
    if (phase === "done") resetFlow({keepFields: true});
    saveState();
    paint();
  }

  async function loadFolders() {
    try {
      const r = await api.get("/api/folders", {quiet: true, signal: ctx.signal});
      folders = r.folders || [];
    } catch (err) {
      if (err?.name === "AbortError") return;
      folders = [];
    }
    dest.setFolders(folders);
  }

  async function createDestFolder() {
    if (phase === "importing" || phase === "scanning") return null;
    if (hasNoLibrary()) { paintNoLibrary(); noLibrary.querySelector("button")?.focus(); return null; }
    const defaultParentId = M.defaultNewFolderParentId(folders, dest.value);
    const created = await openCreateFolderDialog({
      ui: ctx.ui,
      folders,
      defaultParentId,
      onSubmit: async ({parentId, name}) => {
        const r = await api.post("/api/folders", {op: "create", parent_id: parentId, name}, {quiet: true});
        return r.folder;
      },
    });
    if (!created || disposed) return null;
    if (!folders.some((f) => f.id === created.id)) {
      folders = [...folders, created].sort((a, b) => (a.path < b.path ? -1 : a.path > b.path ? 1 : 0));
      dest.setFolders(folders);
    }
    dest.set(created.path, {user: true});
    dest.closeList();
    await loadFolders();
    if (disposed) return created;
    ctx.ui.toast({kind: "success", id: "imp-folder", title: `Created folder “${created.path}”`, timeout: 2200});
    announce(`Created destination folder ${created.path}.`);
    return created;
  }

  // ---- the primary action ------------------------------------------------------------------------------
  async function next() {
    if (phase === "setup") return startScan();
    if (phase === "scanning") return cancelScan();
    if (phase === "review") {
      if (scan?.state !== "done") return startScan();
      return canInPlace() ? startInPlace() : startImport();
    }
    if (phase === "importing") return cancelImport();
    if (phase === "done") return showInLibrary();
  }

  function canInPlace() { const r = scan?.in_root?.role; return r === "working" || r === "picked"; }
  // The tier root the chosen source (or the scan) is in, for "Add in place".
  function sourceInRoot() {
    if (scan) return scan.in_root;
    const l = src.listing;
    return l && src.chosen && l.path === src.chosen ? l.in_root : null;
  }

  // ---- scan ------------------------------------------------------------------------------------------------
  async function startScan() {
    if (hasNoLibrary()) { paintNoLibrary(); noLibrary.querySelector("button")?.focus(); return; }
    let source = src.chosen;
    if (!source) {
      if (src.input.value.trim()) { const r = await src.submitField(); source = r?.path || null; }
      if (!source) {
        if (!src.input.value.trim()) src.showError("Choose a folder to import from: type a path, pick a shortcut (1–9) or browse (B).");
        src.input.focus();
        return;
      }
    }
    if (dest.problem) { dest.input.focus(); return; }
    if (src.listing?.path === source && (src.listing.in_root?.role === "backup" || src.listing.in_root?.role === "previews")) { src.showError(`The ${src.listing.in_root.role} root cannot be imported from.`); src.input.focus(); return; }
    stopPoll();
    items.reset(null);
    sel.setItems([]);
    viewPositions = [];
    grid.setData([], [], sel, {top: true});
    scanNote = null;
    filter = "all";
    folderFilter = null;
    filterSeg.set("all");
    const body = {source, dest_folder: dest.value};
    let r;
    try {
      r = await api.post("/api/import/scan", body, {quiet: true});
    } catch (err) {
      const param = err?.data?.param;
      if (param === "dest_folder") { dest.input.focus(); ctx.ui.toast({kind: "warn", title: "Destination folder", message: err.message}); }
      else { src.showError(fsErrorText(err, source)); src.input.focus(); }
      return;
    }
    if (disposed) return;
    metrics.scanStarted = performance.now();
    scan = {scan_id: r.scan_id, state: "running", source, dest_folder: dest.value, in_root: null, counts: {total: 0, new: 0, duplicate: 0, damaged: 0, collision: 0}, ignored: 0, bytes: {total: 0, to_import: 0}, space: null, folders: []};
    scanJob = {id: r.job_id, kind: "import_scan", state: "queued", progress: {done: 0, total: 0, unit: "files", message: ""}};
    items.reset(r.scan_id);
    phase = "scanning";
    saveState();
    setView("scan");
    paint();
    grid.node.focus({preventScroll: true});
    poll();
  }

  function stopPoll() { clearTimeout(pollTimer); pollTimer = 0; }
  function pollSoon(ms = POLL_MS) { stopPoll(); pollTimer = setTimeout(poll, ms); }

  async function poll() {
    if (disposed || !scan || pollBusy) return;
    pollBusy = true;
    const id = scan.scan_id;
    try {
      const s = await api.get(`/api/import/scan/${encodeURIComponent(id)}`, {quiet: true, signal: ctx.signal});
      if (disposed || scan?.scan_id !== id) return;
      scan = s;
      if (s.state === "running") {
        items.follow();
        paintScan();
        pollSoon();
      } else {
        metrics.scanDone = performance.now();
        phase = "review";
        await items.load();
        if (disposed || scan?.scan_id !== id) return;
        if (session.scanId === id && session.exclude) sel.applyExcludeList(session.exclude);
        saveState();
        paint();
        if (s.state === "done") announce(`Scan done: ${plural(s.counts.total, "file")}, ${count(sel.totals().files)} to import.`);
      }
    } catch (err) {
      if (err?.name === "AbortError" || disposed) return;
      if (err?.code === "scan_not_found") { dropScan("The scan is gone (scans are kept for an hour after they finish, and until imported): scan again."); paint(); }
      else { scanNote = `Could not read the scan: ${err.message}`; paintScan(); pollSoon(2000); }
    } finally {
      pollBusy = false;
    }
  }

  async function cancelScan() {
    if (!scanJob || phase !== "scanning") return;
    try { await api.cancelJob(scanJob.id); } catch { /* ended meanwhile */ }
    announce("Cancelling the scan…");
    pollSoon(50);
  }

  function dropScan(note = null) {
    stopPoll();
    scan = null;
    scanJob = null;
    scanNote = note;
    items.reset(null);
    sel.setItems([]);
    viewPositions = [];
    grid.setData([], [], sel);
    if (phase === "review" || phase === "scanning") phase = "setup";
    dest.setExample(null);
    setView("browse");
    saveState();
  }

  // ---- items, filters, selection ---------------------------------------------------------------------------
  function itemsChanged(why) {
    metrics.itemsLoaded = items.items.length;
    if (why === "append") {
      sel.setItems(items.items);
      viewPositions = M.filterPositions(items.items, {status: filter, folder: folderFilter});
      grid.grow(items.items, viewPositions);
      paintScan();
      return;
    }
    if (why === "error") { scanNote = `Could not load the scanned files: ${items.error?.message}`; paintScan(); return; }
    sel.setItems(items.items);
    refilter({keep: true});
    const first = items.items.find((it) => it.import) || items.items[0];
    dest.setExample(first ? {rel: first.rel, destName: first.dest_name} : null);
    paint();
  }

  function refilter({keep = false, top = false} = {}) {
    const t0 = performance.now();
    const keepPos = keep ? grid.activePos : null;
    viewPositions = M.filterPositions(items.items, {status: filter, folder: folderFilter});
    grid.setData(items.items, viewPositions, sel, {keepPos, top});
    grid.setEmpty(el("div.imp-empty-note.muted", items.items.length ? "No file matches this filter." : phase === "scanning" ? "Scanning…" : "No files found."));
    metrics.filterMs.push(performance.now() - t0);
    if (metrics.filterMs.length > 50) metrics.filterMs.shift();
    paintActive();
  }

  function setFilter(f) {
    if (!M.FILTERS.includes(f)) return;
    filter = f;
    filterSeg.set(f);
    refilter({keep: true}); // the active file stays active (and in view) if it still matches
    paintGridBar();
  }

  function setFolderFilter(rel) {
    folderFilter = folderFilter === rel ? null : rel;
    refilter({top: true});
    paintGridBar();
    paintFolders();
  }

  const editable = () => phase === "review" && scan?.state === "done" && !canInPlace();

  function toggleItem(pos) {
    if (!editable()) return;
    const it = items.items[pos];
    if (!it) return;
    if (!it.import) { announce(`${it.name}: ${M.notImportedReason(it)}; it is never imported.`); return; }
    sel.toggle(pos);
    afterSelection(`${it.name} ${sel.included(pos) ? "included" : "excluded"}.`);
  }

  function toggleFolderOf(pos) {
    const it = items.items[pos];
    if (it) toggleFolder(M.dirOf(it.rel));
  }

  function toggleFolder(rel) {
    if (!editable()) return;
    const on = sel.folderState(rel) !== "all";
    const n = sel.setFolder(rel, on);
    afterSelection(`${rel || "Top level"}: ${plural(n, "file")} ${on ? "included" : "excluded"}.`);
  }

  function selectAll(on) {
    if (!editable()) return;
    sel.setAll(on);
    afterSelection(on ? "Every importable file included." : "Every file excluded.");
  }

  function afterSelection(message) {
    grid.repaint();
    paintGridBar();
    paintFolders();
    paintSummary();
    paintSteps();
    saveState();
    if (message) announce(message);
  }

  function showReport() {
    if (importJob?.result?.damaged?.length && phase === "done") return openDamagedReport(ctx.ui, importJob.result.damaged, {source: importCtx?.source});
    const damaged = items.items.filter((it) => it.damaged);
    if (!damaged.length) { announce("No damaged files."); return; }
    openDamagedReport(ctx.ui, damaged, {source: scan?.source});
  }

  // ---- import ------------------------------------------------------------------------------------------------
  async function startImport() {
    if (!scan || scan.state !== "done") return;
    const t = sel.totals();
    if (!t.files) { announce("Nothing is selected to import."); ctx.ui.toast({kind: "warn", title: "Nothing to import", message: "Every file is excluded, a duplicate or empty."}); return; }
    if (M.topLevelProblem(scan.dest_folder, sel)) {
      ctx.ui.toast({kind: "warn", title: "Choose a destination folder", message: "The source has files at its top level; they need a library folder. Type one, then scan again."});
      dest.input.focus();
      return;
    }
    const exclude = sel.excludeList();
    let r;
    try {
      r = await api.post("/api/import", {scan_id: scan.scan_id, exclude}, {quiet: true});
    } catch (err) {
      if (err?.code === "job_running" && err.data?.job_id) {
        ctx.ui.toast({kind: "warn", title: "Another import is running", message: "Only one import runs at a time. Showing it."});
        return attachJob({id: err.data.job_id, kind: "import", state: "running", progress: {done: 0, total: 0, unit: "files", message: ""}}, {own: false});
      }
      if (err?.code === "scan_not_found") { dropScan("The scan expired (scans are kept for an hour): scan again."); paint(); return; }
      if (err?.data?.param === "dest_folder") { ctx.ui.toast({kind: "warn", title: "Choose a destination folder", message: err.message}); dest.input.focus(); return; }
      ctx.ui.toast({kind: "error", title: `Import refused: ${err?.code || "error"}`, message: err?.message || String(err)});
      return;
    }
    importCtx = {source: scan.source, dest: scan.dest_folder, scanId: scan.scan_id, totalFiles: t.files, totalBytes: t.bytes};
    importId = r.import_id;
    importOwn = true;
    beginFollow({id: r.job_id, kind: "import", state: "queued", progress: {done: 0, total: t.files, unit: "files", message: ""}}, "import");
    announce(`Import started: ${plural(t.files, "file")}, ${bytes(t.bytes)}.`);
  }

  async function startInPlace() {
    const ir = sourceInRoot();
    if (!ir || (ir.role !== "working" && ir.role !== "picked") || phase === "importing" || phase === "scanning") return;
    const folder = ir.folder;
    let r;
    try {
      r = await api.post("/api/import/in-place", {folder, tier: ir.role}, {quiet: true});
    } catch (err) {
      if (err?.code === "job_running" && err.data?.job_id) return attachJob({id: err.data.job_id, kind: "import_in_place", state: "running", progress: {}}, {own: false});
      ctx.ui.toast({kind: err?.code === "root_offline" ? "warn" : "error", title: err?.code === "root_offline" ? `The ${err.data?.root || ir.role} root is offline` : `Add in place refused: ${err?.code}`, message: err?.message});
      return;
    }
    importCtx = {source: scan?.source || src.chosen, dest: folder, inPlaceFolder: folder, tier: ir.role};
    importId = null;
    importOwn = true;
    beginFollow({id: r.job_id, kind: "import_in_place", state: "queued", progress: {done: 0, total: 0, unit: "files", message: ""}}, "in_place");
  }

  function beginFollow(job, kind) {
    importJob = job;
    importKind = kind;
    importEvt = null;
    cancelling = false;
    rate.reset();
    phase = "importing";
    grid.setReadOnly(true);
    saveState();
    setView("scan");
    paint();
    if (scan) grid.node.focus({preventScroll: true}); else primaryBtn.focus();
  }

  // Follows a job found running (reload, another tab, a resumed import).
  async function attachJob(job, {own = false} = {}) {
    const kind = job.kind === "import_in_place" ? "in_place" : "import";
    importOwn = own;
    if (!own) {
      importCtx = {source: null, dest: null, scanId: null};
      importId = null;
    } else if (!importCtx?.source) {
      importCtx = {source: session.source, dest: session.dest, scanId: session.scanId, totalFiles: session.totalFiles, totalBytes: session.totalBytes, inPlaceFolder: session.inPlaceFolder};
      importId ||= session.importId || null;
    }
    beginFollow(job, kind);
    try {
      const r = await api.get(`/api/jobs/${encodeURIComponent(job.id)}`, {quiet: true, signal: ctx.signal});
      onJob(r.job);
    } catch { /* events will tell */ }
  }

  async function cancelImport() {
    if (phase !== "importing" || !importJob || cancelling) return;
    const inPlace = importKind === "in_place";
    const ok = await ctx.ui.confirm({
      title: inPlace ? "Cancel add in place?" : "Cancel the import?",
      message: inPlace
        ? "Files catalogued so far stay in the library; the rest are not added. Nothing on the roots changes."
        : "Files already copied are finished and stay in the library; files not copied yet are left out. Nothing on the source changes.",
      confirmLabel: inPlace ? "Cancel add in place" : "Cancel import", cancelLabel: "Keep importing", destructive: true,
    });
    if (!ok || phase !== "importing" || !importJob) return;
    cancelling = true;
    paintProgress();
    try { await api.cancelJob(importJob.id); } catch { /* it ended meanwhile; the job event tells */ }
  }

  function onJob(job) {
    if (!job || disposed) return;
    if (scanJob && job.id === scanJob.id) {
      scanJob = job;
      if (phase === "scanning") { if (!M.isActive(job)) pollSoon(0); else paintScan(); }
      return;
    }
    if (importJob && job.id === importJob.id) {
      importJob = job;
      if (M.isActive(job)) { if (phase === "importing") paintProgress(); }
      else if (phase === "importing") finishFollow(job);
      else if (phase === "done") paint();
      return;
    }
    // An import we do not follow yet: resumed after a restart, or started in another tab.
    if ((job.kind === "import" || job.kind === "import_in_place") && M.isActive(job) && (phase === "setup" || phase === "done")) {
      // Ours if it carries the import_id we follow (a resumed import, API.md 2.3), or if the
      // import we showed was interrupted and this one does not say otherwise.
      const knownId = importId || session.importId || null;
      const resumed = M.sameImport(knownId, job) || (phase === "done" && importJob?.error?.error === "interrupted" && job.kind === "import" && !job.refs?.import_id);
      attachJob(job, {own: resumed});
    }
  }

  function onImportEvent(d) {
    if (disposed) return;
    const knownId = importId || session.importId || null;
    const same = !!knownId && d.import_id === knownId;
    if (!importJob || importKind !== "import" || d.job_id !== importJob.id) {
      if (d.phase === "done") return;
      // The same import resumed as a new job (API.md 7), or one started elsewhere while this
      // page shows nothing running.
      const resumed = same && (phase === "importing" || phase === "done");
      if (!resumed && phase !== "setup" && phase !== "done") return;
      attachJob({id: d.job_id, kind: "import", state: "running", progress: {done: d.files_done, total: d.files_total, unit: "files", message: ""}}, {own: same});
    }
    // Only our own import's id is kept: adopting a foreign one (another tab's) made its next event
    // look "same" and relabelled it as ours ("Importing 32 files" instead of "An import is running").
    if (!importId && importOwn) importId = d.import_id;
    if (same && !importOwn) { importOwn = true; restoreContext(); }
    importEvt = d;
    rate.add(performance.now(), d.files_done, d.bytes_done);
    if (d.inbox_paused && !cache) loadCache();
    if (phase === "importing") paintProgress();
  }

  async function loadCache() {
    try { cache = await api.get("/api/storage/cache", {quiet: true, signal: ctx.signal}); paintProgress(); } catch { /* the reason stays generic */ }
  }

  function finishFollow(job) {
    phase = "done";
    cancelling = false;
    grid.setReadOnly(false);
    saveState();
    loadFolders();
    paint();
    const s = M.resultSummary(job.result);
    if (job.state === "done") announce(importKind === "in_place" ? `Add in place finished: ${count(job.result?.added ?? 0)} added.` : `Import finished: ${count(s?.imported ?? 0)} imported.`);
    else announce(`${importKind === "in_place" ? "Add in place" : "Import"} ${job.state}.`);
    root.querySelector(".imp-show")?.focus({preventScroll: true});
  }

  async function showInLibrary() {
    if (phase !== "done") return;
    const id = importJob?.result?.dest_folder_id;
    if (id != null) return ctx.navigate(`#library/grid?folder=${id}`);
    // Add in place (or a failed import): find the folder by its path.
    const path = importCtx?.inPlaceFolder ?? importCtx?.dest ?? null;
    const find = () => (path ? folders.find((x) => x.path.toLowerCase() === path.toLowerCase()) : null);
    if (path && !find()) await loadFolders();
    const f = find();
    ctx.navigate(f ? `#library/grid?folder=${f.id}` : "#library/grid");
  }

  function resetFlow({keepFields = true} = {}) {
    stopPoll();
    scan = null;
    scanJob = null;
    scanNote = null;
    importJob = null;
    importKind = null;
    importId = null;
    importEvt = null;
    importCtx = null;
    importOwn = true;
    cancelling = false;
    items.reset(null);
    sel.setItems([]);
    viewPositions = [];
    grid.setData([], [], sel);
    grid.setReadOnly(false);
    dest.setExample(null);
    phase = "setup";
    if (!keepFields) { src.clear(); dest.restore("", {touched: false}); }
    setView("browse");
    saveState();
    paint();
    src.list.focus({preventScroll: true});
    announce("New import: choose a source and a destination.");
  }

  // ---- re-attach after a (re)load ----------------------------------------------------------------------------
  async function reattach() {
    const s = session;
    if (s.source) { src.restore(s.source); dest.setSource(s.source); }
    if (s.dest != null) dest.restore(s.dest, {touched: !!s.destTouched});
    let jobs = [];
    try {
      jobs = (await api.get(`/api/jobs${api.query({kind: ["import", "import_in_place", "import_scan"], state: ["queued", "running"], limit: 20})}`, {quiet: true, signal: ctx.signal})).jobs || [];
    } catch (err) {
      if (err?.name === "AbortError") return;
    }
    for (const id of [s.importJob, s.inPlaceJob, s.scanJob]) {
      if (!id || jobs.some((j) => j.id === id)) continue;
      try { jobs.push((await api.get(`/api/jobs/${encodeURIComponent(id)}`, {quiet: true, signal: ctx.signal})).job); } catch { /* pruned */ }
    }
    if (disposed) return;
    const pick = M.pickAttach(s, jobs);
    // The result of an import that ended long ago is not shown again: start afresh.
    if ((pick.kind === "import" || pick.kind === "in_place") && !M.isActive(pick.job) && M.isStale(pick.job, Date.now())) pick.kind = null;
    if (pick.kind === "import" || pick.kind === "in_place") {
      importId = s.importId || null;
      importCtx = pick.own ? {source: s.source, dest: s.dest, scanId: s.scanId, totalFiles: s.totalFiles, totalBytes: s.totalBytes, inPlaceFolder: s.inPlaceFolder} : {source: null, dest: null};
      importOwn = pick.own;
      if (pick.own && s.scanId) await restoreScan(s.scanId, {quietGone: true});
      if (M.isActive(pick.job)) {
        beginFollow(pick.job, pick.kind);
        onJob(pick.job);
        if (pick.kind === "import") loadCache();
      } else {
        importJob = pick.job;
        importKind = pick.kind;
        phase = "done";
        setView("scan");
        paint();
        if (pick.job.error?.error === "interrupted") announce("The last import was interrupted by a daemon restart; it resumes as a new job.");
      }
      return;
    }
    if (s.scanId) await restoreScan(s.scanId, {job: pick.kind === "scan" ? pick.job : null});
    if (s.source && !scan) await src.open(s.source, {choose: false});
  }

  async function restoreScan(scanId, {job = null, quietGone = false} = {}) {
    try {
      const sc = await api.get(`/api/import/scan/${encodeURIComponent(scanId)}`, {quiet: true, signal: ctx.signal});
      if (disposed) return;
      scan = sc;
      scanJob = job || (session.scanJob ? {id: session.scanJob, kind: "import_scan", state: sc.state === "running" ? "running" : "done", progress: {}} : null);
      items.reset(scanId);
      if (sc.state === "running") { phase = "scanning"; setView("scan"); paint(); poll(); return; }
      phase = "review";
      setView("scan");
      paint();
      await items.load();
      if (session.exclude) sel.applyExcludeList(session.exclude);
      paint();
      if (sc.source) await src.open(sc.source, {choose: false});
    } catch (err) {
      if (err?.name === "AbortError") return;
      if (!quietGone) scanNote = "The last scan is gone (scans are kept for an hour): scan again.";
      session = {...session, scanId: null, scanJob: null, exclude: null};
      saveSession(session, owner);
    }
  }

  function restoreContext() {
    const s = session;
    importCtx = {source: s.source, dest: s.dest, scanId: s.scanId, totalFiles: s.totalFiles, totalBytes: s.totalBytes};
    paint();
  }

  function saveState() {
    session = {
      source: src.chosen || (phase === "importing" || phase === "done" ? importCtx?.source : null) || session.source || null,
      dest: dest.value, destTouched: dest.touched,
      scanId: scan?.scan_id || null, scanJob: scanJob?.id || null,
      exclude: scan && phase !== "scanning" ? sel.excludeList() : null,
      importJob: importKind === "import" ? importJob?.id || null : null,
      inPlaceJob: importKind === "in_place" ? importJob?.id || null : null,
      importId: importId || null,
      totalFiles: importCtx?.totalFiles ?? null, totalBytes: importCtx?.totalBytes ?? null,
      inPlaceFolder: importCtx?.inPlaceFolder ?? null,
    };
    saveSession(session, owner);
  }

  // ---- painting ----------------------------------------------------------------------------------------------
  function announce(text) { setText(statusLine, text); }

  function setView(v, {focus = false} = {}) {
    if (v === "scan" && !scan && phase !== "importing" && phase !== "done") v = "browse";
    view = v;
    viewSwitch.set(v);
    browsePane.hidden = v !== "browse";
    scanPane.hidden = v !== "scan";
    if (focus) (v === "browse" ? src.list : grid.node).focus({preventScroll: true});
  }

  function paint() {
    if (disposed) return;
    paintSteps();
    paintSide();
    paintScan();
    paintGridBar();
    paintFolders();
    paintActive();
  }

  function stepState() {
    // [source, dest, scan, review, import]: "done" | "current" | ""
    const haveSource = !!src.chosen;
    const destOk = !dest.problem;
    const st = ["", "", "", "", ""];
    st[0] = haveSource ? "done" : "current";
    st[1] = haveSource ? (destOk ? "done" : "current") : "";
    if (phase === "setup") st[2] = haveSource && destOk ? "current" : "";
    if (phase === "scanning") { st[2] = "current"; }
    if (phase === "review") { st[2] = scan?.state === "done" ? "done" : "current"; st[3] = scan?.state === "done" ? "current" : ""; }
    if (phase === "importing") { st[0] = st[1] = st[2] = st[3] = "done"; st[4] = "current"; }
    if (phase === "done") { st[0] = st[1] = st[2] = st[3] = "done"; st[4] = importJob?.state === "done" ? "done" : "current"; }
    return st;
  }

  function paintSteps() {
    const st = stepState();
    stepNodes.forEach((n, i) => {
      n.dataset.state = st[i];
      if (st[i] === "current") n.setAttribute("aria-current", "step"); else n.removeAttribute("aria-current");
    });
    // The primary action.
    let label = "Scan";
    let glyph = "search";
    let kind = "primary";
    let disabled = false;
    if (phase === "setup") { label = scanNote ? "Scan again" : "Scan"; disabled = false; }
    else if (phase === "scanning") { label = "Cancel scan"; glyph = "stop"; kind = ""; }
    else if (phase === "review") {
      if (scan?.state !== "done") { label = "Scan again"; glyph = "refresh"; }
      else if (canInPlace()) { label = "Add in place"; glyph = "plus"; }
      else {
        const t = sel.totals();
        label = t.files ? `Import ${plural(t.files, "file")}` : "Nothing selected";
        glyph = "import";
        disabled = !t.files || M.topLevelProblem(scan.dest_folder, sel);
      }
    } else if (phase === "importing") { label = cancelling ? "Cancelling…" : importKind === "in_place" ? "Cancel add in place" : "Cancel import"; glyph = "stop"; kind = "destructive"; disabled = cancelling; }
    else if (phase === "done") { label = "Show in Library"; glyph = "library"; }
    primaryBtn.className = ["imp-primary", kind].filter(Boolean).join(" ");
    render(primaryBtn, icon(glyph), el("span", label));
    primaryBtn.disabled = disabled;
    primaryBtn.dataset.action = phase === "review" && scan?.state === "done" ? (canInPlace() ? "in_place" : "import") : phase;
    primaryBtn.dataset.keys = phase === "scanning" || phase === "importing" ? hint.cancel : hint.next;
    scanBtn.disabled = phase === "scanning" || phase === "importing";
    setText(scanBtn.querySelector("span"), scan && phase === "review" ? "Scan again" : "Scan");
  }

  function paintSide() {
    const locked = phase === "importing" || phase === "scanning";
    for (const sec of [sideSections.querySelector(".imp-sec-source"), sideSections.querySelector(".imp-sec-dest")]) {
      if (locked) sec.setAttribute("inert", ""); else sec.removeAttribute("inert");
      sec.classList.toggle("locked", locked);
    }
    lockNote.hidden = !locked;
    lockNote.textContent = phase === "scanning" ? "Locked while the scan runs (cancel it with Esc)." : "Locked while the import runs.";
    // Add in place: the source is inside a tier root.
    const ir = sourceInRoot();
    const offer = !!ir && (ir.role === "working" || ir.role === "picked") && (phase === "setup" || phase === "review");
    inPlaceBox.hidden = !offer;
    if (offer) {
      const b = button("Add in place", () => startInPlace(), {glyph: "plus", title: "Catalogue the files where they are (POST /api/import/in-place)"});
      render(inPlaceBox,
        el("p", icon("storage"), ` This folder is inside the ${ir.role} root${ir.folder ? ` (library folder ${ir.folder})` : ""}. Its files are already stored: add them to the catalog where they are instead of copying them.`),
        el("div.actions", b));
    }
    sideSections.querySelector(".imp-sec-folders").hidden = !scan || !(scan.folders?.length);
  }

  function paintScan() {
    // The top of the scan pane: progress while importing, the result when done, else the scan summary.
    if (phase === "importing") {
      if (!topBox.contains(progress.node)) render(topBox, progress.node);
      paintProgress();
      paintSummaryHidden();
      return;
    }
    if (phase === "done" && importJob) {
      render(topBox, resultView(importJob, {
        dest: importCtx?.dest ?? importCtx?.inPlaceFolder ?? scan?.dest_folder ?? null, source: importCtx?.source ?? null, inPlace: importKind === "in_place",
        onShow: () => showInLibrary(), onNew: () => resetFlow({keepFields: true}), onReport: () => showReport(),
        onRescan: importOwn && importCtx?.source ? () => { resetFlow({keepFields: true}); startScan(); } : null, keys: hint,
      }));
      paintSummaryHidden();
      return;
    }
    if (!topBox.contains(summary)) render(topBox, summary);
    paintSummary();
  }
  function paintSummaryHidden() { gridBar.hidden = !scan; grid.node.hidden = !scan; activeLine.hidden = !scan; }

  function paintSummary() {
    if (!scan) {
      render(summary, el("div.inset", el("p.muted", scanNote || "No scan yet: choose a source and a destination, then scan.")));
      gridBar.hidden = true;
      grid.node.hidden = true;
      activeLine.hidden = true;
      return;
    }
    gridBar.hidden = false;
    grid.node.hidden = false;
    activeLine.hidden = false;
    const c = scan.counts;
    const running = scan.state === "running";
    const stateTone = running ? "attention" : scan.state === "done" ? "good" : "error";
    const title = running ? "Scanning" : scan.state === "done" ? "Scan result" : scan.state === "cancelled" ? "Scan cancelled" : "Scan failed";
    const chip = (key, label, n, tip, tone = "") => {
      const b = el("button.imp-count", {type: "button", dataset: {count: key, tone}, "aria-pressed": String(filter === key)}, el("strong", count(n)), el("span", label));
      setTip(b, tip);
      b.addEventListener("click", () => setFilter(filter === key ? "all" : key));
      return b;
    };
    const kinds = M.kindCounts(items.items);
    const t = sel.totals();
    const space = M.spaceCheck(scan.space, scan.state === "done" ? t.bytes : scan.bytes?.to_import ?? 0);
    const counts = el("div.imp-counts",
      chip("all", "found", c.total, "Every file found (names starting with \".\" are ignored)"),
      chip("new", "new", c.new, "Not in the library: imported", "good"),
      chip("duplicate", "duplicates", c.duplicate, "The same bytes are already in the library: skipped", "dim"),
      chip("damaged", "damaged", c.damaged, "Empty files are reported and skipped; truncated files are imported and flagged", c.damaged ? "error" : ""),
      chip("collision", "renamed", c.collision, "Same folder and name as a different file: imported with a -2 suffix", c.collision ? "attention" : ""),
      el("span.imp-count.static", {dataset: {count: "ignored"}}, el("strong", count(scan.ignored ?? 0)), el("span", "ignored")));
    setTip(counts.lastChild, "Hidden names starting with \".\" (macOS ._* companions, .DS_Store, …): never read or imported");
    const kindLine = el("p.imp-kinds", {dataset: {raw: kinds.raw, jpeg: kinds.jpeg, video: kinds.video, other: kinds.other}},
      el("span.muted", running ? "Kinds so far: " : "Kinds: "),
      `RAW ${count(kinds.raw)} · JPEG ${count(kinds.jpeg)} · Video ${count(kinds.video)} · Other ${count(kinds.other)}`,
      kinds.noPreview ? el("span.muted", ` · ${count(kinds.noPreview)} without a preview`) : null,
      kinds.other ? el("span.muted", " (other kinds are stored without a preview and cannot be developed)") : null);
    const lines = [];
    if (running) {
      const p = scanJob?.progress;
      lines.push(el("p.imp-scan-progress", el("span.spinner"), " ", jobProgressText(scanJob) || `${plural(c.total, "file")} so far`, p?.message ? "" : ""));
    }
    if (scan.state === "failed") lines.push(el("p.error", `The scan failed: ${scanJob?.error?.message || "see Activity for the log"}.`));
    if (scan.state === "cancelled") lines.push(el("p.attention", "The scan was cancelled. Scan again to import."));
    if (scanNote) lines.push(el("p.attention", scanNote));
    if (space && !canInPlace()) {
      const blocked = space.bytes > 0 && space.room === 0;
      lines.push(el("p.imp-space", {dataset: {fits: String(space.fits)}},
        el("span.muted", "Space: "),
        `${bytes(space.bytes)} to copy · the inbox takes ${bytes(space.room)} at once (${bytes(space.free)} free, ${bytes(space.keep)} kept free) `,
        el("span", {class: `badge ${space.fits ? "good" : "attention"}`}, space.fits ? "fits" : blocked ? "no room" : "paced")));
      if (blocked) lines.push(el("p.attention.imp-space-note", "The inbox has no room to copy files. Free disk space or lower “Inbox: keep free on the STATE disk” in Settings, then scan again."));
      else if (!space.fits) lines.push(el("p.attention.imp-space-note", "Importing in batches still works if storing files on the working root frees enough space. Otherwise, free disk space or lower the inbox reserve in Settings."));
    }
    if (c.duplicate && !running) lines.push(el("p.muted.imp-dup-note", `${plural(c.duplicate, "duplicate")} already in the library ${c.duplicate === 1 ? "is" : "are"} skipped: the same bytes are imported once.`));
    if (scan.state === "done" && !canInPlace() && M.topLevelProblem(scan.dest_folder, sel)) {
      lines.push(el("p.error.imp-top-note", "The source has files at its top level: they need a destination folder. Choose one (F) and scan again, or exclude them."));
    }
    if (canInPlace()) lines.push(el("p.attention.imp-inroot-note", `The source is inside the ${scan.in_root.role} root: its new files are added in place (nothing is copied). Press ${hint.next} or use “Add in place”.`));
    const destLine = scan.state === "done" && items.items.length
      ? el("p.imp-dest-line", el("span.muted", "Into "), el("strong", scan.dest_folder || "the top level"), el("span.muted", " · e.g. "), el("code", M.landsIn(scan.dest_folder, (items.items.find((x) => x.import) || items.items[0]).rel, (items.items.find((x) => x.import) || items.items[0]).dest_name)))
      : el("p.imp-dest-line", el("span.muted", "Into "), el("strong", scan.dest_folder || "the top level"));
    const cancelBtn = running ? button("Cancel scan", () => cancelScan(), {glyph: "stop", keys: hint.cancel, cls: "small"}) : null;
    render(summary,
      el("div.card-head.split", el("div", el("h2", title), el("p", el("code", scan.source))), cancelBtn, el("span", {class: `badge ${stateTone}`}, scan.state)),
      el("div.inset", counts, kindLine, destLine, lines));
    summary.dataset.state = scan.state;
  }

  function paintProgress() {
    if (phase !== "importing" || !importJob) return;
    const j = importJob;
    const e = importEvt;
    const inPlace = importKind === "in_place";
    const working = ctx.store.get().status?.library?.roots?.find((r) => r.role === "working")?.state || null;
    const filesDone = e ? e.files_done : j.progress?.done ?? 0;
    const filesTotal = e ? e.files_total : j.progress?.total || importCtx?.totalFiles || 0;
    const bytesDone = e ? e.bytes_done : 0;
    const bytesTotal = e ? e.bytes_total : importCtx?.totalBytes || 0;
    const r = rate.rate(bytesTotal - bytesDone);
    const where = inPlace ? `library folder ${importCtx?.inPlaceFolder || "(whole root)"}` : importCtx?.dest != null ? (importCtx.dest ? `library folder ${importCtx.dest}` : "the top level") : null;
    progress.set({
      title: inPlace ? "Adding in place" : importOwn ? `Importing ${filesTotal ? plural(filesTotal, "file") : ""}` : "An import is running",
      subtitle: [importCtx?.source, where && `→ ${where}`, importId && !inPlace ? importId : null, `job ${j.id}`].filter(Boolean).join(" "),
      filesDone, filesTotal, bytesDone, bytesTotal, rate: e && !e.inbox_paused ? r : null,
      stored: e ? e.stored : null,
      // phase "store" (API.md 2): every file is copied; the import waits for them on the working root.
      message: e?.phase === "store" ? `All files copied; storing them on the working root (${count(e.stored)} of ${count(e.files_done)} stored)` : j.progress?.message || "",
      paused: e?.inbox_paused ? M.pauseReason({cache, working}) : null,
      cancelling, queued: j.state === "queued", inPlace,
    });
    progress.node.dataset.paused = String(!!e?.inbox_paused);
    paintSteps();
  }

  function paintGridBar() {
    if (!scan) return;
    const c = scan.counts;
    const segBtns = filterSeg.querySelectorAll("[role=radio]");
    M.FILTERS.forEach((f, i) => {
      const n = f === "all" ? c.total : c[f];
      const b = segBtns[i];
      if (b) setText(b.querySelector("span"), `${FILTER_LABELS[f]} ${count(n)}`);
    });
    folderChip.hidden = folderFilter == null;
    if (folderFilter != null) {
      const x = el("button.icon-button.quiet.small", {type: "button", "aria-label": "Show every folder"}, icon("x"));
      x.addEventListener("click", () => setFolderFilter(folderFilter));
      render(folderChip, icon("folder"), el("span", folderFilter || "(top level)"), x);
    }
    const t = sel.totals();
    const ed = editable();
    render(selSummary,
      el("strong", count(t.files)), ` of ${count(t.importable)} importable selected · ${bytes(t.bytes)}`,
      t.excluded ? el("span.muted", ` · ${count(t.excluded)} left out`) : null);
    selSummary.dataset.files = String(t.files);
    selSummary.dataset.excluded = String(t.excluded);
    allBtn.disabled = !ed;
    noneBtn.disabled = !ed;
    const dmg = items.items.some((it) => it.damaged) || (phase === "done" && importJob?.result?.damaged?.length);
    reportBtn.hidden = !dmg;
  }

  function paintFolders() {
    if (!scan?.folders?.length) { render(foldersBox); return; }
    const list = scan.folders.slice(0, 500);
    const ed = editable();
    render(foldersBox,
      el("p.muted.imp-sec-note", ed ? "Check boxes include or exclude a folder's files; a name shows only that folder in the grid." : "Files per source folder; a name shows only that folder in the grid."),
      el("ul.imp-folder-list", list.map((f) => {
        const state = sel.folderState(f.rel);
        const box = el("input", {type: "checkbox", "aria-label": `Include ${f.rel || "the top level"}`, disabled: !ed || state === "empty"});
        box.checked = state === "all";
        box.indeterminate = state === "some";
        box.addEventListener("change", () => { const n = sel.setFolder(f.rel, box.checked); afterSelection(`${f.rel || "Top level"}: ${plural(n, "file")} ${box.checked ? "included" : "excluded"}.`); });
        const name = el("button.imp-folder-name", {type: "button", "aria-pressed": String(folderFilter === f.rel)}, f.rel || "(top level)");
        name.addEventListener("click", () => setFolderFilter(f.rel));
        const parts = [f.new && `${count(f.new)} new`, f.collision && `${count(f.collision)} renamed`, f.duplicate && `${count(f.duplicate)} dup`, f.damaged && `${count(f.damaged)} damaged`].filter(Boolean);
        return el("li.imp-folder", {dataset: {rel: f.rel, state}}, box, el("div.imp-folder-main", name, el("span.imp-folder-meta", `${parts.join(" · ") || "nothing"} · ${bytes(f.bytes)}`)));
      })),
      scan.folders.length > list.length ? el("p.muted", `… and ${count(scan.folders.length - list.length)} more folders`) : null);
  }

  function paintActive() {
    const pos = grid.activePos;
    const it = pos != null ? items.items[pos] : null;
    if (!it) { render(activeLine); return; }
    const b = M.itemBadge(it);
    const inc = sel.included(pos);
    const past = phase === "done" || phase === "importing";
    const state = past ? (inc ? "selected for the import" : it.import ? "left out" : "not imported") : inc ? "included" : it.import ? "excluded" : "not imported";
    render(activeLine,
      el("span", {class: `badge ${inc ? "good" : "dim"}`}, state), " ",
      el("code", it.rel), " ",
      el("span.muted", `${bytes(it.size)} · ${M.KIND_LABELS[it.kind] || it.kind}`), " ",
      past ? null : el("span", b.tip),
      it.import && editable() ? el("span.muted", " · Space: include or exclude, Shift+Space: its folder") : null);
  }

  // ---- keys ------------------------------------------------------------------------------------------------
  const reg = (keys, label, group, run, extra = {}) => ctx.keys.register({keys, label, group, run, ...extra});
  const inBrowser = () => document.activeElement === src.list && view === "browse";
  const inGrid = () => document.activeElement === grid.node && view === "scan" && !!scan;
  const nav = (fnBrowser, fnGrid) => () => {
    if (inBrowser()) { fnBrowser?.(); return fnBrowser ? undefined : false; }
    if (inGrid()) { fnGrid?.(); paintActive(); return fnGrid ? undefined : false; }
    return false;
  };
  const sourceEditable = () => phase !== "importing" && phase !== "scanning";
  reg(KEYS.next, "Next step: scan, then import (or add in place), then show in Library", "Import", () => { next(); }, {allowInInput: true});
  reg(KEYS.cancel, "Cancel the scan, or the import (asks first); in a field: back to the list", "Import", () => (phase === "scanning" ? cancelScan() : cancelImport()), {when: () => phase === "scanning" || phase === "importing"});
  reg(KEYS.source, "Type a source path", "Source", () => { if (sourceEditable()) { src.input.focus(); src.input.select(); } });
  reg(KEYS.browse, "Browse folders", "Source", () => { if (sourceEditable()) setView("browse", {focus: true}); });
  reg(["1", "2", "3", "4", "5", "6", "7", "8", "9"], "Use shortcut 1–9 (cards, drives, home, recent)", "Source", (e, combo) => { src.useShortcut(Number(combo) - 1, {focusList: true}); setView("browse"); }, {when: () => sourceEditable() && (phase === "setup" || view === "browse")});
  reg(KEYS.dest, "Choose the destination folder", "Destination", () => { if (sourceEditable()) { dest.input.focus(); dest.input.select(); } });
  reg(KEYS.files, "Go to the scanned files", "Review", () => { setView("scan", {focus: true}); }, {when: () => !!scan || phase === "importing" || phase === "done"});
  reg("Up", "Folder list or file grid: move up", "Navigation", nav(() => src.move(-1), () => grid.move(-grid.cols)));
  reg("Down", "Folder list or file grid: move down", "Navigation", nav(() => src.move(1), () => grid.move(grid.cols)));
  reg("Left", "Folder list: parent folder · grid: previous file", "Navigation", nav(() => src.goUp(), () => grid.move(-1)));
  reg("Right", "Folder list: open the folder · grid: next file", "Navigation", nav(() => src.openActive(), () => grid.move(1)));
  reg("Enter", "Folder list: open the folder (it becomes the source)", "Navigation", nav(() => src.openActive(), null));
  reg("Backspace", "Folder list: parent folder", "Navigation", nav(() => src.goUp(), null));
  reg("Home", "First folder or file", "Navigation", nav(() => src.moveTo(0), () => grid.moveTo(0)));
  reg("End", "Last folder or file", "Navigation", nav(() => src.moveTo(-1), () => grid.moveTo(grid.count - 1)));
  reg("PageUp", "Page up", "Navigation", nav(() => src.move(-src.pageRows), () => grid.move(-grid.cols * grid.rowsPerPage)));
  reg("PageDown", "Page down", "Navigation", nav(() => src.move(src.pageRows), () => grid.move(grid.cols * grid.rowsPerPage)));
  reg("Space", "Grid: include or exclude the file", "Review", nav(null, () => { const p = grid.activePos; if (p != null) toggleItem(p); }));
  reg("Shift+Space", "Grid: include or exclude its folder", "Review", nav(null, () => { const p = grid.activePos; if (p != null) toggleFolderOf(p); }));
  reg("Mod+A", "Include every importable file", "Review", () => selectAll(true), {when: () => editable()});
  reg("Mod+Shift+A", "Exclude every file", "Review", () => selectAll(false), {when: () => editable()});
  reg(["Shift+1", "Shift+2", "Shift+3", "Shift+4", "Shift+5"], "Show all, new, duplicates, damaged, renamed", "Review", (e, combo) => setFilter(M.FILTERS[Number(combo.slice(-1)) - 1]), {when: () => !!scan});
  reg(KEYS.report, "Damaged-file report", "Review", () => showReport(), {when: () => items.items.some((it) => it.damaged) || !!importJob?.result?.damaged?.length});
  reg(KEYS.show, "Show the imported folder in the Library grid", "Result", () => showInLibrary(), {when: () => phase === "done"});
  reg(KEYS.reset, "New import (keeps the source and destination)", "Result", () => resetFlow({keepFields: true}), {when: () => phase === "done"});

  // ---- events ------------------------------------------------------------------------------------------------
  ctx.events.on("job", ({job}) => onJob(job));
  ctx.events.on("import", (d) => onImportEvent(d));
  ctx.events.on("cache", (c) => { cache = c; if (phase === "importing" && importEvt?.inbox_paused) paintProgress(); });
  ctx.events.on("root", () => { if (phase === "importing") paintProgress(); });
  let foldersTimer = 0;
  ctx.events.on("folders", () => { clearTimeout(foldersTimer); foldersTimer = setTimeout(loadFolders, 300); });
  ctx.events.on("reconnect", async () => {
    // No replay (API.md 2): refetch what is shown.
    loadFolders();
    if (phase === "scanning") pollSoon(0);
    if ((phase === "importing" || phase === "done") && importJob) {
      try { onJob((await api.get(`/api/jobs/${encodeURIComponent(importJob.id)}`, {quiet: true, signal: ctx.signal})).job); } catch { /* pruned */ }
      try {
        const r = await api.get(`/api/jobs${api.query({kind: ["import", "import_in_place"], state: ["queued", "running"], limit: 5})}`, {quiet: true, signal: ctx.signal});
        for (const j of r.jobs || []) onJob(j);
      } catch { /* daemon down again */ }
    }
  });

  // ---- lifecycle ---------------------------------------------------------------------------------------------
  async function start() {
    ctx.css(CSS);
    ctx.css(FOLDERS_CSS);
    await Promise.all([cssReady(CSS), cssReady(FOLDERS_CSS)]);
    root.append(node);
    ctx.setTitle("Import");
    // The saved session counts only for the backend and library it was made against.
    let status = ctx.store.get().status;
    if (!status) { try { status = await api.get("/api/status", {quiet: true, signal: ctx.signal}); } catch { status = null; } }
    if (disposed) return;
    owner = sessionOwner(api.backendMode(), status);
    startStatus = status;
    paintNoLibrary();
    session = loadSession(owner) || {};
    setView("browse");
    paint();
    await Promise.all([src.loadShortcuts(), loadFolders(), reattach()]);
    if (disposed) return;
    if (!src.listing) {
      // The browser starts at the last source, else the home directory (path omitted).
      if (!(await src.open(session.source || "", {choose: false})) && session.source) await src.open("", {choose: false});
    }
    applyRoute(ctx.route);
    paint();
    node.dataset.ready = "1";
    // The folder list takes the focus: keys work at once (S types a path, 1-9 pick a shortcut).
    if (phase === "setup") src.list.focus({preventScroll: true});
    // Test and debug hook (tests/ui/import.smoke.mjs).
    globalThis.okphotosImport = {
      get phase() { return phase; }, get view() { return view; }, get scan() { return scan; }, get importJob() { return importJob; },
      get importEvt() { return importEvt; }, get session() { return session; }, get filter() { return filter; }, get folderFilter() { return folderFilter; },
      items, sel, grid, src, dest, metrics, rate,
    };
  }

  // #import?source=/abs/path&dest=Folder prefills the fields (a link from elsewhere).
  function applyRoute(route) {
    const p = route?.params;
    if (!p || phase === "importing" || phase === "scanning") return;
    const s = p.get("source");
    const d = p.get("dest");
    if (d != null) dest.set(d, {user: true});
    if (s) src.open(s, {choose: true, fromField: true});
  }

  function dispose() {
    disposed = true;
    stopPoll();
    clearTimeout(foldersTimer);
    items.dispose();
    grid.dispose();
    if (globalThis.okphotosImport?.items === items) delete globalThis.okphotosImport;
  }

  return {start, dispose, onRoute: (route) => applyRoute(route)};
}
