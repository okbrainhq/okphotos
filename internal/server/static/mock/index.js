// mock/index.js - the in-browser mock of the OKPhotos HTTP API (WP-D1).
//
// It implements the contract shapes of every endpoint in docs/API.md section 12 with deterministic
// synthetic data, so the UI packages (D2-D6) can be built before the server packages land.
// Plain ES module: no DOM access, runs in browsers and under Node (tests/ui/mock.test.mjs).
//
//   const mock = await createMock({assets: 100000, library: true, seed: 1, latency: 0, speed: 1});
//   const res = await mock.fetch("/api/assets?rating=ge:3", {headers: {"X-OKPhotos": "1"}});
//   const es = new mock.EventSource("/api/events");   // EventSource look-alike, starts with hello
//   img.src = mock.imageURL(`/img/thumb/${asset.sha}/${asset.edit_rev}`); // blob: URL or null
//
// opts: assets (library size), library (false = first run: no library until PUT /api/storage/roots
// or a restore), seed (PRNG seed), latency (ms added to every response), speed (job timer
// multiplier; tests use 50), restoreAssets (library size created by a restore on a new install).
//
// mock.control (dev and test hooks):
//   setRootState(role, state, error?)  role working|picked|backup, state online|offline|stalled|
//                                      foreign; emits a `root` event; ops on a non-online root
//                                      block and resume when it is online again
//   failNextOps(n)                     the next n storage operations fail with io_error
//   disconnectEvents(ms = 500)         drops every event stream (error, readyState 0) and
//                                      reconnects after ms with a fresh `hello`, like a daemon
//                                      restart
//   emit(type, data)                   sends an arbitrary SSE event
//   setCoreCaps(caps)                  the core capabilities GET /api/status reports (default
//                                      ["synthetic", "params"]); with "export" in it, TIFF export
//                                      works, without it TIFF items fail with not_implemented
//                                      (WP-D6, as the daemon until WP-A8b)
//   failNextExports(n, code)           the next n export items fail with code (io_error)
//   reset()                            rebuilds the whole mock state from the seed
//   dispose()                          stops timers and closes streams (Node tests)
//   state                              the internal state (lib, storage, jobs, ...) for tests
//
// Known simplifications (see also the comments of each module):
//   - placeholder images are JPEG in browsers (OffscreenCanvas) but SVG under Node;
//   - render with fmt "jpeg" returns the raw RGBA frame where OffscreenCanvas is missing;
//   - the synthetic filesystem, probe timings, verify findings and cache numbers are invented;
//   - op events beyond 10 per second are dropped (as the contract allows), batch events cover them.
import {HttpError, fail, badRequest, ts, hex8, fnv} from "./util.js";
import {Bus, Jobs, JOB_KINDS} from "./jobs.js";
import {Library, shaOf, idOfSha, CAMERAS, KINDS} from "./library.js";
import {Catalog} from "./catalog.js";
import {Storage} from "./storage.js";
import {MockFS, Importer} from "./importfs.js";
import {Develop} from "./develop.js";
import {Backup, defaultSettings, mergeSettings} from "./backup.js";
import {makePlaceholders} from "./images.js";
import {chart} from "./render.js";

// Every capability of okp_capabilities (API.md 2, GET /api/status): core.stub is true until all are there.
const CORE_CAPS = ["synthetic", "params", "container", "decode", "profiles", "base", "render", "simd", "geometry", "jpeg", "export"];
const STATE_DIR = "/home/mock/.local/share/okphotos/state";
const CACHE_DIR = "/home/mock/.cache/okphotos";

const abortError = () => (typeof DOMException === "function" ? new DOMException("The operation was aborted.", "AbortError") : Object.assign(new Error("aborted"), {name: "AbortError"}));

// ---- state -----------------------------------------------------------------------------------

function buildState(opts, images) {
  const speed = opts.speed ?? 1;
  const bus = new Bus();
  const m = {
    opts, speed, bus, images, timers: new Set(), stateDir: STATE_DIR, cacheDir: CACHE_DIR,
    tempDir: null, tempOverride: null, tempOverrideSource: null,
    startedAt: Date.now(), libraryId: null, coreCaps: ["synthetic", "params"], restoring: false, inboxPaused: false,
    settings: defaultSettings(), streams: 0, sources: new Set(),
    now: () => Date.now(),
    shaOf,
    wait(ms) {
      return new Promise((resolve) => {
        const t = setTimeout(() => { m.timers.delete(t); resolve(); }, Math.max(0, ms / speed));
        m.timers.add(t);
      });
    },
  };
  m.jobs = new Jobs(bus, {speed, now: m.now});
  const libId = () => [1, 2, 3, 4].map((k) => hex8(fnv(`library-${opts.seed}-${k}`))).join("");
  m.lib = new Library({assets: opts.library ? opts.assets : 0, seed: opts.seed, empty: !opts.library, now: Date.now()});
  m.lib.settings = () => m.settings;
  m.catalog = new Catalog(m);
  m.storage = new Storage(m);
  m.fs = new MockFS(m, opts.seed);
  m.importer = new Importer(m);
  m.develop = new Develop(m);
  m.backup = new Backup(m);

  m.createLibrary = (id = libId()) => {
    m.libraryId = id;
    m.lib.settings = () => m.settings;
    if (!m.catalog.filters.size) m.catalog.seedFilters();
  };
  m.cacheTimer = null;
  // `cache` events: at most one per 2 seconds (API.md 2). The first change after a quiet spell is
  // sent at once; later ones are coalesced into one event when the 2 s are up.
  m.cacheLastAt = -Infinity;
  m.cacheChanged = () => {
    if (m.cacheTimer || !m.libraryId) return;
    const wait = Math.max(0, m.cacheLastAt + 2000 - Date.now());
    m.cacheTimer = setTimeout(() => { m.timers.delete(m.cacheTimer); m.cacheTimer = null; m.cacheLastAt = Date.now(); bus.emit("cache", m.storage.cacheBody()); }, wait);
    m.timers.add(m.cacheTimer);
  };

  // Adds an imported or adopted file to the catalog; returns its id.
  m.addImported = ({name, folderId, size, mtime, kind, damaged, source, importNo, tier = null}) => {
    const cam = CAMERAS.find((c) => name.startsWith(c.prefix));
    const lens = cam?.lenses[0];
    const kindCode = Math.max(0, KINDS.indexOf(kind));
    const tierCode = tier === "picked" ? 1 : tier === "working" ? 0 : 2;
    const captured = kindCode === 3 ? NaN : mtime;
    const id = m.lib.addRow({
      folder: folderId, kind: kindCode, model: cam?.model ?? "", make: cam?.make ?? "", lensName: lens?.name ?? "", name,
      iso: cam ? 400 : 0, shutter: cam ? 1 / 250 : 0, aperture: cam ? lens.a[0] : 0, focal: cam ? lens.f[0] : 0,
      width: cam?.w ?? 4000, height: cam?.h ?? 3000, orient: 1, captured,
      day: Number.isNaN(captured) ? -1 : Math.floor(captured / 86400000), imported: m.now(), size,
      rating: 0, flag: 0, label: 0, damaged: damaged ? 1 : 0, tier: tierCode, local: tierCode === 2 ? 2 : 1,
      edited: 0, editRev: 0, metaRev: 1, sidecarRev: tierCode === 2 ? 0 : 1, stack: 0, stackTop: 0, trashed: 0,
      trashDone: 0, gone: 0, unsupported: 0, embedded: kindCode === 0 ? 1 : 0, importNo, verified: tierCode === 2 ? 0 : m.now(), source,
    });
    if (tierCode === 2) m.storage.addStoreOp(id);
    m.cacheChanged();
    return id;
  };
  m.addAdopted = (op) => {
    const folder = m.lib.ensureFolderPath("Unsorted");
    const id = m.addImported({name: op.name, folderId: folder.id, size: op.bytes, mtime: m.now(), kind: "raw",
      damaged: false, source: null, importNo: 0, tier: op.src?.root === "picked" ? "picked" : "working"});
    bus.emit("folders", {reason: "counts"});
    return id;
  };
  m.installRestored = (libraryId, snap, keepSettings = true, fromRoot = "/mnt/nas/backup") => {
    if (!m.libraryId) {
      const preserved = Object.fromEntries(["working", "picked", "backup"].map((role) => [role, m.storage.roots[role].path]));
      m.lib = new Library({assets: opts.restoreAssets ?? 5000, seed: opts.seed, now: Date.now()});
      m.lib.settings = () => m.settings;
      m.createLibrary(libraryId);
      const defaults = {working: "/mnt/mock/photos", picked: "/mnt/mock/photos-picked", backup: fromRoot || "/mnt/mock/okphotos-backup"};
      for (const role of ["working", "picked", "backup"]) {
        const p = (keepSettings && preserved[role]) ? preserved[role] : defaults[role];
        const mk = m.storage.markers.get(p);
        Object.assign(m.storage.roots[role], {
          path: p,
          state: !mk || (mk.library_id === libraryId && mk.role === role) ? "online" : "foreign",
          error: !mk || (mk.library_id === libraryId && mk.role === role) ? null : "marker of another library",
        });
        if (!mk) m.storage.markers.set(p, {library_id: libraryId, role, created_at: "2026-01-02T10:00:00Z"});
      }
      for (const i of m.lib.live()) if (m.lib.tier[i] === 2) m.storage.addStoreOp(i + 1);
      m.backup.snapshots = (m.backup.onRoot.get(fromRoot) || m.backup.onRoot.get("/mnt/nas/backup") || []).map((s) => ({...s, state: "ok"}));
    }
    for (const s of m.backup.snapshots) s.latest = s.name === snap.name || (s.latest && !m.backup.snapshots.some((x) => x.name === snap.name));
  };

  if (opts.library) {
    m.createLibrary();
    m.storage.configureDefault(m.libraryId);
    let live = 0;
    for (const i of m.lib.live()) { void i; live++; }
    m.backup.seed(live);
  }
  // An older backup root from another install (for "Restore from backup" on a new install).
  const oldId = [5, 6, 7, 8].map((k) => hex8(fnv(`old-library-${opts.seed}-${k}`))).join("");
  m.storage.markers.set("/mnt/nas/backup", {library_id: oldId, role: "backup", created_at: "2025-03-01T10:00:00Z"});
  const old = new Backup(m);
  old.seed(opts.restoreAssets ?? 5000);
  m.backup.onRoot.set("/mnt/nas/backup", old.snapshots);
  return m;
}

function statusBody(m) {
  let library = null;
  if (m.libraryId) {
    const lib = m.lib;
    let assets = 0;
    let picked = 0;
    let trashed = 0;
    let inboxCount = 0;
    let inboxBytes = 0;
    // API.md 2: `inbox` counts every asset not yet stored on a root, trashed ones included.
    for (const i of lib.live()) {
      if (lib.tier[i] === 2) { inboxCount++; inboxBytes += lib.size[i]; }
      if (lib.trashed[i]) { trashed++; continue; }
      assets++;
      if (lib.tier[i] === 1) picked++;
    }
    const plan = m.storage.plan();
    const demote = plan.groups.find((g) => g.kind === "demote");
    const lastOk = m.backup.snapshots.find((s) => s.state === "ok");
    library = {
      library_id: m.libraryId, schema: 1, assets, picked, trashed, inbox: {count: inboxCount, bytes: inboxBytes},
      roots: ["working", "picked", "backup", "previews"].map((role) => ({role, path: m.storage.roots[role].path, state: m.storage.roots[role].state})),
      pending_ops: plan.totals.count + plan.in_flight.store + plan.in_flight.ops,
      held_demotions: demote.held ? demote.count : 0,
      running_jobs: m.jobs.active().length,
      last_backup_at: lastOk?.at ?? null,
    };
  }
  return {
    app: "okphotos", version: "0.1.0-dev", api: 1, pid: 41234, started_at: ts(m.startedAt), port: 8780,
    state_dir: m.stateDir, cache_dir: m.cacheDir,
    core: {version: "0.1.0-dev", abi: 1, stub: CORE_CAPS.some((c) => !m.coreCaps.includes(c)), caps: [...m.coreCaps]},
    library,
  };
}

// ---- routes ----------------------------------------------------------------------------------

// [method, pattern, handler(ctx, m), flags]. flags.nolib: works without a library (API.md 1.5);
// flags.q: allowed query names ("*" when the handler checks them itself).
const ROUTES = [
  ["GET", "/api/status", (c, m) => statusBody(m), {nolib: true, q: []}],
  ["GET", "/api/events", (c, m) => ({stream: true}), {nolib: true, q: []}],
  ["GET", "/api/dev/chart", (c) => devChart(c.query), {nolib: true, q: ["w", "h", "exposure"]}],
  ["GET", "/api/jobs", (c, m) => listJobs(c.query, m), {nolib: true, q: ["state", "kind", "limit"]}],
  ["GET", "/api/jobs/{id}", (c, m) => jobDetail(c, m), {nolib: true, q: ["log_after"]}],
  ["POST", "/api/jobs/{id}/cancel", (c, m) => { noFields(c.body); return {job: m.jobs.cancel(c.params.id)}; }, {nolib: true}],

  ["GET", "/api/folders", (c, m) => m.catalog.folders(), {q: []}],
  ["POST", "/api/folders", (c, m) => m.catalog.postFolder(c.body)],
  ["GET", "/api/assets", (c, m) => m.catalog.assets(c.query), {q: "*"}],
  ["GET", "/api/assets/ids", (c, m) => m.catalog.ids(c.query), {q: "*"}],
  ["POST", "/api/assets/batch", (c, m) => m.catalog.batch(c.body)],
  ["GET", "/api/assets/facets", (c, m) => m.catalog.facets(c.query), {q: "*"}],
  ["POST", "/api/assets/marks", (c, m) => m.catalog.marks(c.body)],
  ["POST", "/api/assets/trash", (c, m) => m.catalog.trash(c.body)],
  ["POST", "/api/assets/move", (c, m) => m.catalog.move(c.body)],
  ["POST", "/api/assets/virtual-copy", (c, m) => m.catalog.virtualCopy(c.body)],
  ["POST", "/api/assets/duplicate", (c, m) => m.catalog.duplicate(c.body)],
  ["POST", "/api/assets/keywords", (c, m) => m.catalog.assignKeywords(c.body)],
  ["GET", "/api/assets/{id}", (c, m) => m.catalog.asset(c.params.id), {q: []}],
  ["GET", "/api/filters", (c, m) => m.catalog.listFilters(), {q: []}],
  ["POST", "/api/filters", (c, m) => m.catalog.saveFilter(c.body)],
  ["DELETE", "/api/filters/{id}", (c, m) => m.catalog.deleteFilter(c.params.id), {q: []}],
  ["GET", "/api/keywords", (c, m) => m.catalog.keywords(), {q: []}],
  ["GET", "/api/collections", (c, m) => m.catalog.collections(), {q: []}],
  ["POST", "/api/collections", (c, m) => m.catalog.saveCollection(c.body)],
  ["POST", "/api/collections/{id}/assets", (c, m) => m.catalog.collectionAssets(c.params.id, c.body)],
  ["DELETE", "/api/collections/{id}", (c, m) => m.catalog.deleteCollection(c.params.id), {q: []}],

  ["GET", "/img/thumb/{sha}/{rev}", (c, m) => image(m, "thumb", c.params), {q: []}],
  ["GET", "/img/preview/{sha}/{rev}", (c, m) => image(m, "preview", c.params), {q: []}],
  ["GET", "/img/embedded/{sha}", (c, m) => image(m, "embedded", c.params), {q: []}],

  ["GET", "/api/assets/{id}/edit", (c, m) => m.develop.getEdit(assetId(c.params.id)), {q: []}],
  ["PUT", "/api/assets/{id}/edit", (c, m) => m.develop.putEdit(assetId(c.params.id), c.body)],
  ["GET", "/api/assets/{id}/edit/history", (c, m) => m.develop.history(assetId(c.params.id), c.query), {q: "*"}],
  ["POST", "/api/develop/prefetch", (c, m) => m.develop.prefetch(c.body)],
  ["POST", "/api/develop/open", (c, m) => m.develop.open(c.body)],
  ["POST", "/api/develop/close", (c, m) => m.develop.close(c.body)],
  ["POST", "/api/develop/render", async (c, m) => ({raw: await m.develop.render(c.body, c.signal)})],
  ["POST", "/api/develop/histogram", (c, m) => m.develop.histogram(c.body)],
  ["POST", "/api/develop/wb-pick", (c, m) => m.develop.wbPick(c.body)],
  ["POST", "/api/edits/paste", (c, m) => m.develop.paste(c.body)],
  ["GET", "/api/presets", (c, m) => m.develop.listPresets(), {q: []}],
  ["POST", "/api/presets", (c, m) => m.develop.savePreset(c.body)],
  ["DELETE", "/api/presets/{id}", (c, m) => m.develop.deletePreset(Number(c.params.id)), {q: []}],
  ["GET", "/api/export/presets", (c, m) => m.develop.listExportPresets(), {q: []}],
  ["POST", "/api/export/presets", (c, m) => m.develop.saveExportPreset(c.body)],
  ["DELETE", "/api/export/presets/{id}", (c, m) => m.develop.deleteExportPreset(Number(c.params.id)), {q: []}],
  ["GET", "/api/export/gpu", () => ({available: false}), {q: []}],
  ["POST", "/api/export", (c, m) => accepted(m.develop.export(c.body))],

  ["GET", "/api/fs/list", (c, m) => m.fs.list(c.query), {nolib: true, q: "*"}],
  ["GET", "/api/import/sources", (c, m) => m.importer.sources(), {nolib: true, q: []}],
  ["POST", "/api/import/scan", (c, m) => accepted(m.importer.scan(c.body))],
  ["GET", "/api/import/scan/{scan_id}", (c, m) => JSON.parse(JSON.stringify(m.importer.getScan(c.params.scan_id).scan)), {q: []}],
  ["GET", "/api/import/scan/{scan_id}/items", (c, m) => m.importer.scanItems(c.params.scan_id, c.query), {q: "*"}],
  ["GET", "/img/scan/{scan_id}/{index}", (c, m) => scanImage(m, c.params), {q: []}],
  ["POST", "/api/import", (c, m) => accepted(m.importer.run(c.body))],
  ["POST", "/api/import/in-place", (c, m) => accepted(m.importer.inPlace(c.body))],

  ["GET", "/api/storage/roots", (c, m) => m.storage.rootsBody(), {nolib: true, q: []}],
  ["PUT", "/api/storage/roots", (c, m) => m.storage.putRoots(c.body), {nolib: true}],
  ["POST", "/api/storage/roots/probe", (c, m) => accepted(m.storage.probe(c.body))],
  ["POST", "/api/storage/previews/build", (c, m) => accepted(m.storage.buildPreviews(c.body)), {q: []}],
  ["POST", "/api/storage/previews/warm", (c, m) => m.storage.warmPreviews(c.body, c.signal), {q: []}],
  ["GET", "/api/storage/plan", (c, m) => m.storage.getPlan(c.query), {q: ["plan_id"]}],
  ["GET", "/api/storage/plan/items", (c, m) => m.storage.planItems(c.query), {q: ["plan_id", "kind", "after", "limit"]}],
  ["POST", "/api/storage/apply", (c, m) => accepted(m.storage.apply(c.body))],
  ["GET", "/api/storage/ops", (c, m) => m.storage.listOps(c.query), {q: "*"}],
  ["POST", "/api/storage/ops/retry", (c, m) => m.storage.retry(c.body)],
  ["GET", "/api/storage/cache", (c, m) => m.storage.cacheBody(), {nolib: true, q: []}],
  ["POST", "/api/storage/cache/evict", (c, m) => m.storage.evict(c.body)],
  ["GET", "/api/storage/temp", (c, m) => m.storage.tempBody(), {nolib: true, q: []}],
  ["PUT", "/api/storage/temp", (c, m) => m.storage.putTemp(c.body), {nolib: true}],
  ["POST", "/api/storage/verify", (c, m) => accepted(m.storage.verify(c.body))],
  ["POST", "/api/storage/trash/empty", (c, m) => accepted(m.storage.emptyTrash(c.body))],
  ["POST", "/api/storage/rebuild", (c, m) => accepted(m.storage.rebuild(c.body)), {nolib: true}],
  ["POST", "/api/storage/rebuild/install", (c, m) => accepted(m.storage.rebuildInstall(c.body)), {nolib: true}],

  ["GET", "/api/backup", (c, m) => m.backup.body(), {q: []}],
  ["POST", "/api/backup/run", (c, m) => accepted(m.backup.run(c.body))],
  ["POST", "/api/backup/restore", (c, m) => accepted(m.backup.restore(c.body)), {nolib: true}],
  ["GET", "/api/backup/snapshots", (c, m) => { const {marker, ...rest} = m.backup.listRoot(c.query); return rest; }, {nolib: true, q: "*"}],
  ["GET", "/api/settings", (c, m) => m.settings, {nolib: true, q: []}],
  ["PUT", "/api/settings", (c, m) => putSettings(c.body, m), {nolib: true}],
].map(([method, pattern, handler, flags = {}]) => ({method, pattern, handler, flags, parts: pattern.split("/").slice(1)}));

// Literal segments win over variables, so /api/assets/ids is not /api/assets/{id}.
ROUTES.sort((a, b) => specificity(b) - specificity(a));
function specificity(r) { return r.parts.reduce((s, p, k) => s + (p.startsWith("{") ? 0 : 2 ** (10 - k)), 0); }

function match(path) {
  const segs = path.split("/").slice(1);
  const out = [];
  for (const r of ROUTES) {
    if (r.parts.length !== segs.length) continue;
    const params = {};
    let ok = true;
    for (let k = 0; k < segs.length; k++) {
      const p = r.parts[k];
      if (p.startsWith("{")) {
        let v;
        try { v = decodeURIComponent(segs[k]); } catch { ok = false; break; }
        if (!v) { ok = false; break; }
        params[p.slice(1, -1)] = v;
      } else if (p !== segs[k]) { ok = false; break; }
    }
    if (ok) out.push({route: r, params});
  }
  return out;
}

const accepted = (body) => ({status: 202, json: body});
function noFields(body) { for (const k of Object.keys(body || {})) throw badRequest(k, `unknown field "${k}"`); }
function assetId(s) {
  if (!/^\d+$/.test(s)) throw fail(404, "asset_not_found", `no asset ${s}`);
  return Number(s);
}

function devChart(query) {
  const get = (k) => query.find(([n]) => n === k)?.[1];
  const int = (k, d) => {
    const v = get(k);
    if (v === undefined) return d;
    if (!/^\d+$/.test(v) || Number(v) < 16 || Number(v) > 4096) throw badRequest(k, `${k} must be an integer from 16 to 4096`);
    return Number(v);
  };
  const w = int("w", 960);
  const h = int("h", 640);
  let exposure = 0;
  if (get("exposure") !== undefined) {
    const v = get("exposure");
    if (!/^[-+]?(\d+(\.\d*)?|\.\d+)$/.test(v) || Math.abs(Number(v)) > 5) throw badRequest("exposure", "exposure must be a number from -5 to 5");
    exposure = Number(v);
  }
  return {raw: {body: chart(w, h, exposure), type: "application/octet-stream",
    headers: {"X-OKPhotos-Width": String(w), "X-OKPhotos-Height": String(h), "X-OKPhotos-Format": "rgba8"}}};
}

function listJobs(query, m) {
  const get = (k) => query.find(([n]) => n === k)?.[1];
  const list = (k, values) => {
    const v = get(k);
    if (v === undefined) return null;
    const parts = v.split(",");
    for (const p of parts) if (!values.includes(p)) throw badRequest(k, `${k} takes ${values.join(", ")}`);
    return parts;
  };
  const states = list("state", ["queued", "running", "done", "failed", "cancelled"]);
  const kinds = list("kind", JOB_KINDS);
  const raw = get("limit") ?? "100";
  if (!/^\d+$/.test(raw) || Number(raw) < 1 || Number(raw) > 500) throw badRequest("limit", "limit must be between 1 and 500");
  return {jobs: m.jobs.list({states, kinds, limit: Number(raw)})};
}

function jobDetail(c, m) {
  const rec = m.jobs.get(c.params.id);
  const raw = c.query.find(([n]) => n === "log_after")?.[1];
  let from = Math.max(0, rec.log.length - 200);
  if (raw !== undefined) {
    if (!/^\d+$/.test(raw)) throw badRequest("log_after", "log_after must be a non-negative integer");
    from = Number(raw);
  }
  return {job: m.jobs.copy(rec.job), log: rec.log.slice(from).map((l) => ({...l})), log_next: rec.log.length};
}

function putSettings(body, m) {
  const before = m.settings;
  m.settings = mergeSettings(m.settings, body);
  m.bus.emit("settings", {});
  if (before.auto_demote !== m.settings.auto_demote) m.storage.planChanged();
  if (JSON.stringify(before.backup) !== JSON.stringify(m.settings.backup)) m.backup.event();
  return m.settings;
}

function checkSha(sha, rev) {
  if (!/^[0-9a-f]{64}$/.test(sha)) throw badRequest("sha", "sha must be 64 lowercase hex characters");
  if (rev !== undefined && !/^\d+$/.test(rev)) throw badRequest("rev", "rev must be a non-negative integer");
}

// Which placeholder an /img path maps to, or an HttpError.
function imageFor(m, kind, params) {
  checkSha(params.sha, params.rev);
  const id = idOfSha(params.sha);
  if (!id || !m.lib.has(id)) throw fail(404, "asset_not_found", "no asset with this sha");
  const i = id - 1;
  const lib = m.lib;
  if (lib.kind[i] === 2 || lib.names[i].endsWith(".HEIC")) throw fail(404, "no_preview", "this kind of file has no preview");
  if (kind === "embedded" && !lib.embedded[i]) throw fail(404, "no_preview", "this file has no embedded preview");
  let portrait = lib.orient[i] >= 5;
  if (kind !== "embedded") {
    const e = lib.edits.get(id);
    const rot = e?.params?.rotate ?? 0;
    if (rot === 90 || rot === 270) portrait = !portrait;
  } else {
    portrait = false;
  }
  const v = m.images.get(kind === "preview" ? "preview" : "thumb", id * 7 + (lib.editRev[i] || 0), portrait);
  return {v, current: lib.editRev[i]};
}

function image(m, kind, params) {
  const {v, current} = imageFor(m, kind, params);
  const headers = {};
  if (kind === "embedded" || Number(params.rev) === current) headers["Cache-Control"] = "private, max-age=31536000, immutable";
  else { headers["Cache-Control"] = "no-store"; headers["X-OKPhotos-Rev"] = String(current); }
  return {raw: {body: v.blob, type: v.type, headers}};
}

function scanFor(m, params) {
  const rec = m.importer.getScan(params.scan_id);
  if (!/^\d+$/.test(params.index)) throw badRequest("index", "index must be a non-negative integer");
  const it = rec.items[Number(params.index)];
  if (!it || !it.preview) throw fail(404, "no_preview", "no thumbnail for this scan item");
  return m.images.get("thumb", Number(params.index) * 3 + rec.scan.scan_id.length, false);
}
function scanImage(m, params) {
  const v = scanFor(m, params);
  return {raw: {body: v.blob, type: v.type, headers: {"Cache-Control": "no-store"}}};
}

// ---- responses -------------------------------------------------------------------------------

function jsonResponse(status, obj, head) {
  return new Response(head ? null : JSON.stringify(obj), {status, headers: {"Content-Type": "application/json", "Cache-Control": "no-store"}});
}
const errorResponse = (e, head) => jsonResponse(e.status, e.body(), head);

function header(headers, name) {
  if (!headers) return null;
  if (typeof headers.get === "function") return headers.get(name);
  const key = Object.keys(headers).find((k) => k.toLowerCase() === name.toLowerCase());
  return key ? headers[key] : null;
}

// ---- the mock --------------------------------------------------------------------------------

export async function createMock(options = {}) {
  const opts = {assets: 100000, library: true, seed: 1, latency: 0, speed: 1, restoreAssets: 5000, ...options};
  const images = await makePlaceholders();
  let m = buildState(opts, images);
  const sources = new Set();

  const sleep = (ms, signal) => new Promise((resolve, reject) => {
    if (!ms) return resolve();
    const t = setTimeout(() => { signal?.removeEventListener?.("abort", onAbort); resolve(); }, ms);
    const onAbort = () => { clearTimeout(t); reject(abortError()); };
    signal?.addEventListener?.("abort", onAbort, {once: true});
  });

  async function handle(method, url, init) {
    const head = method === "HEAD";
    const signal = init.signal;
    if (method === "OPTIONS") throw fail(405, "method_not_allowed", "OPTIONS is not allowed");
    if (method !== "GET" && method !== "HEAD" && String(header(init.headers, "X-OKPhotos") ?? "").trim() !== "1") {
      throw fail(403, "header_required", "requests other than GET must send the header 'X-OKPhotos: 1'");
    }
    const matches = match(url.pathname);
    if (!matches.length) throw fail(404, "not_found", "no such path");
    const want = head ? "GET" : method;
    const hit = matches.find((x) => x.route.method === want);
    if (!hit) throw fail(405, "method_not_allowed", `${method} is not allowed on this path`);
    const {route, params} = hit;
    let body = {};
    if (method !== "GET" && method !== "HEAD") {
      const raw = init.body;
      if (raw !== undefined && raw !== null && raw !== "") {
        const ct = String(header(init.headers, "Content-Type") ?? "");
        if (!/^application\/json\b/i.test(ct)) throw fail(415, "unsupported_media_type", "the body must be sent as application/json");
        const text = typeof raw === "string" ? raw : await new Response(raw).text();
        if (text.length > 1048576) throw fail(413, "too_large", "the body is larger than 1 MiB");
        try { body = JSON.parse(text); } catch { throw fail(400, "invalid_json", "the body is not valid JSON"); }
        if (!body || typeof body !== "object" || Array.isArray(body)) throw fail(400, "invalid_json", "the body must be one JSON object");
      }
    }
    const query = [...url.searchParams];
    if (Array.isArray(route.flags.q)) for (const [k] of query) if (!route.flags.q.includes(k)) throw badRequest(k, `unknown query parameter "${k}"`);
    if (!route.flags.nolib) {
      if (!m.libraryId) throw fail(409, "no_library", "there is no library yet: set the storage folders or restore a backup");
      if (m.restoring) throw fail(503, "unavailable", "a restore is in progress");
    }
    if (route.pattern === "/api/events") return eventStream(signal, head);
    const out = await route.handler({params, query, body, signal, method}, m);
    if (signal?.aborted) throw abortError();
    if (out && out.raw) {
      const r = out.raw;
      return new Response(head ? null : r.body, {status: r.status ?? 200, headers: {"Content-Type": r.type, "Cache-Control": "no-store", ...r.headers}});
    }
    if (out && out.status === 202) return jsonResponse(202, out.json, head);
    if (out && out.status === 204) return new Response(null, {status: 204, headers: {"Cache-Control": "no-store"}});
    return jsonResponse(200, out, head);
  }

  async function mockFetch(input, init = {}) {
    const raw = typeof input === "string" ? input : input?.url ?? String(input);
    const url = new URL(raw, "http://127.0.0.1:8780");
    const method = String(init.method || "GET").toUpperCase();
    const signal = init.signal;
    if (signal?.aborted) throw abortError();
    await sleep(opts.latency, signal);
    try {
      return await handle(method, url, init);
    } catch (err) {
      if (err?.name === "AbortError") throw err;
      if (err instanceof HttpError) return errorResponse(err, method === "HEAD");
      console.error("mock API handler failed", method, url.pathname, err);
      return errorResponse(fail(500, "internal_error", String(err?.message || err)), method === "HEAD");
    }
  }

  // GET /api/events through fetch: a text/event-stream body.
  function eventStream(signal, head) {
    if (m.streams >= 16) throw fail(503, "unavailable", "too many event streams");
    if (head) return new Response(null, {status: 200, headers: {"Content-Type": "text/event-stream", "Cache-Control": "no-store"}});
    const enc = new TextEncoder();
    let unsub = null;
    const state = m;
    const stream = new ReadableStream({
      start(ctrl) {
        state.streams++;
        const send = (type, data, id) => {
          try { ctrl.enqueue(enc.encode(`id: ${id}\nevent: ${type}\ndata: ${JSON.stringify(data)}\n\n`)); } catch { /* closed */ }
        };
        send("hello", helloData(state), state.bus.nextId());
        unsub = state.bus.subscribe(send);
        signal?.addEventListener?.("abort", () => { unsub?.(); unsub = null; state.streams--; try { ctrl.close(); } catch { /* closed */ } }, {once: true});
      },
      cancel() { if (unsub) { unsub(); unsub = null; state.streams--; } },
    });
    return new Response(stream, {status: 200, headers: {"Content-Type": "text/event-stream", "Cache-Control": "no-store"}});
  }

  function helloData(state) {
    return {api: 1, server_time: ts(Date.now()), status: statusBody(state), jobs: state.jobs.active()};
  }

  // EventSource look-alike for /api/events.
  class MockEventSource {
    constructor(url) {
      this.url = String(url);
      this.readyState = 0;
      this.withCredentials = false;
      this.onopen = null;
      this.onmessage = null;
      this.onerror = null;
      this._listeners = new Map();
      this._unsub = null;
      this._queue = [];
      this._timer = null;
      sources.add(this);
      this._connect(opts.latency || 0);
    }
    static get CONNECTING() { return 0; }
    static get OPEN() { return 1; }
    static get CLOSED() { return 2; }
    addEventListener(type, fn) {
      if (!this._listeners.has(type)) this._listeners.set(type, new Set());
      this._listeners.get(type).add(fn);
    }
    removeEventListener(type, fn) { this._listeners.get(type)?.delete(fn); }
    _connect(delay) {
      const t = setTimeout(() => {
        m.timers.delete(t);
        if (this.readyState === 2) return;
        if (new URL(this.url, "http://127.0.0.1:8780").pathname !== "/api/events" || m.streams >= 16) {
          this.readyState = 2;
          this._fire("error", {type: "error"});
          return;
        }
        m.streams++;
        this._state = m;
        this.readyState = 1;
        this._fire("open", {type: "open"});
        this._deliver("hello", helloData(m), m.bus.nextId());
        this._unsub = m.bus.subscribe((type, data, id) => this._deliver(type, data, id));
      }, delay);
      m.timers.add(t);
    }
    _deliver(type, data, id) {
      this._queue.push({type, data: JSON.stringify(data), lastEventId: String(id), origin: "http://127.0.0.1:8780", target: this});
      if (this._timer) return;
      this._timer = setTimeout(() => {
        this._timer = null;
        const q = this._queue.splice(0);
        for (const ev of q) if (this.readyState === 1) this._fire(ev.type, ev);
      }, 0);
    }
    _fire(type, ev) {
      const handler = type === "open" ? this.onopen : type === "error" ? this.onerror : type === "message" ? this.onmessage : null;
      try { handler?.call(this, ev); } catch (err) { console.error(err); }
      for (const fn of [...(this._listeners.get(type) || [])]) {
        try { fn.call(this, ev); } catch (err) { console.error(err); }
      }
    }
    _drop() {
      if (this._unsub) { this._unsub(); this._unsub = null; this._state.streams--; }
      this._queue = [];
    }
    _disconnect(ms) {
      if (this.readyState === 2) return;
      this._drop();
      this.readyState = 0;
      this._fire("error", {type: "error"});
      this._connect(ms);
    }
    close() {
      this._drop();
      this.readyState = 2;
      sources.delete(this);
    }
  }

  function imageURL(path) {
    const segs = String(path).split("?")[0].split("/").slice(1);
    try {
      if (segs[0] !== "img") return null;
      let v;
      if ((segs[1] === "thumb" || segs[1] === "preview") && segs.length === 4) v = imageFor(m, segs[1], {sha: segs[2], rev: segs[3]}).v;
      else if (segs[1] === "embedded" && segs.length === 3) v = imageFor(m, "embedded", {sha: segs[2]}).v;
      else if (segs[1] === "scan" && segs.length === 4) v = scanFor(m, {scan_id: segs[2], index: segs[3]});
      else return null;
      return v?.url ?? null;
    } catch {
      return null;
    }
  }

  function dispose() {
    for (const s of [...sources]) s.close();
    for (const t of m.timers) clearTimeout(t);
    m.timers.clear();
    m.jobs.dispose();
    m.storage.dispose();
  }

  const control = {
    setRootState: (role, state, error) => m.storage.setRootState(role, state, error),
    failNextOps: (n) => { m.storage.failNext = n; },
    disconnectEvents: (ms = 500) => { for (const s of [...sources]) s._disconnect(ms); },
    emit: (type, data) => m.bus.emit(type, data),
    setCoreCaps: (caps) => { m.coreCaps = CORE_CAPS.filter((c) => caps.includes(c)); },
    failNextExports: (n, code = "io_error") => { m.develop.exportFaults = {n, code}; },
    reset() {
      const live = [...sources];
      dispose();
      m = buildState(opts, images);
      for (const s of live) { sources.add(s); s.readyState = 0; s._connect(0); }
    },
    dispose,
    get state() { return m; },
  };

  return {fetch: mockFetch, EventSource: MockEventSource, imageURL, control};
}
