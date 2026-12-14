// mock/storage.js - storage roots, plan/apply, operations, cache, verify and trash of the mock
// (API.md section 8). The plan is computed from the catalog every time, so it reacts to marks,
// edits, trash and moves; apply runs a storage_apply job that walks the operations through their
// states and updates the tiers.
import {fail, badRequest, ts, fnvInt, hex8, isInt, isCleanAbs, isInside, encodeCursor, decodeCursor} from "./util.js";
import {TIERS} from "./library.js";
import {shaOf} from "./library.js";

export const SYNC_KINDS = ["promote", "demote", "move", "sidecar_put", "trash"];
export const REPAIR_KINDS = ["restore", "adopt", "forget", "remove_part", "release_duplicate"];
export const OP_STATES = ["queued", "running", "retrying", "blocked", "done", "failed", "skipped", "cancelled"];
const LIVE = new Set(["queued", "running", "retrying", "blocked"]);
const STEPS = {
  store: ["mkdir", "put", "verify", "commit", "unpin"],
  promote: ["local", "mkdir", "put", "verify", "commit", "sidecar", "recheck", "release", "done"],
  demote: ["local", "mkdir", "put", "verify", "commit", "sidecar", "recheck", "release", "done"],
  sidecar_put: ["build", "remove", "put", "commit"],
  move: ["mkdir", "rename", "rename_sidecar", "commit"],
  trash: ["mkdir", "rename", "rename_sidecar", "commit"],
};
const CORE_ROLES = ["working", "picked", "backup"];
const ROLES = ["working", "picked", "backup", "previews"];
const GIB = 1073741824;

function diskKey(s) {
  const match = /^okdisk:\/\/(\[[a-f\d:.]+\]|[a-z\d.-]+)(?::(\d+))?\/(.+)$/i.exec(s);
  if (!match || /[?#]|%2f/i.test(s)) return null;
  const port = Number(match[2] || 8773);
  if (port < 1 || port > 65535) return null;
  const host = match[1].toLowerCase();
  if (!host.startsWith("[") && host.split(".").some((part) => !part || part.length > 63 || /^-|-$/.test(part))) return null;
  try {
    if (host.startsWith("[")) new URL(`http://${host}`);
    const path = decodeURIComponent(match[3]);
    if (/[\\\x00-\x1f\x7f-\x9f]/.test(path) || path.split("/").some((part) => !part || part === "." || part === "..")) return null;
    return `okdisk://${host}:${port}/${path}`;
  } catch { return null; }
}
const isRootLocation = (p) => typeof p === "string" && (p.startsWith("okdisk://") ? !!diskKey(p) : isCleanAbs(p));
const rootKey = (p) => (p && p.startsWith("okdisk://") ? diskKey(p) : p);
const rootsOverlap = (a, b) => {
  const ka = rootKey(a);
  const kb = rootKey(b);
  if (!ka || !kb) return false;
  if (ka.startsWith("okdisk://") !== kb.startsWith("okdisk://")) return false;
  return ka === kb || ka.startsWith(`${kb}/`) || kb.startsWith(`${ka}/`);
};

export class Storage {
  constructor(m) {
    this.m = m; // the mock: lib, jobs, bus, settings, opts, now(), wait(ms)
    this.ops = [];
    this.opSeq = 9000;
    this.batchSeq = 30;
    this.runningBatch = null;
    this.repairs = new Map();
    this.markers = new Map();
    this.opTimes = [];
    this.failNext = 0;
    // Test hooks (WP-D5), set through mock.control.state.storage:
    //   retryNext = n           the next n operations fail with a retryable error: state
    //                           `retrying` with next_try_at, then they run again and succeed
    //   probeFail.set(role, {step, error})   the next probe of that root fails at `step`
    this.retryNext = 0;
    this.probeFail = new Map();
    this.deepPos = new Map(); // roles -> rows checked by a deep verify that was cancelled
    this.lastPlanId = null;
    this.lastPlanSent = 0;
    this.planTimer = null;
    this.assetBuf = new Set();
    this.assetTimer = null;
    this.storeTimer = null;
    this.background = null;
    this.cacheStats = {
      thumbs: {bytes: 0, count: 0}, previews: {bytes: 9.1e9, count: 21000}, embedded: {bytes: 4.2e9, count: 900},
      originals: {bytes: 61e9, count: 760}, proxies: {bytes: 0, count: 0},
    };
    const t = ts(m.now() - 86400000 * 9);
    this.roots = {};
    for (const role of ROLES) {
      this.roots[role] = {role, path: null, state: "unset", since: t, error: null, transfers: 0, probe: null};
    }
  }

  get lib() { return this.m.lib; }

  configureDefault(libraryId) {
    const paths = {working: "/mnt/mock/photos", picked: "/mnt/mock/photos-picked", backup: "/mnt/mock/okphotos-backup"};
    for (const role of CORE_ROLES) {
      Object.assign(this.roots[role], {path: paths[role], state: "online", error: null});
      this.markers.set(paths[role], {library_id: libraryId, role, created_at: "2026-01-02T10:00:00Z"});
    }
    // Inbox assets have a store operation each.
    for (const i of this.lib.live()) if (this.lib.tier[i] === 2) this.addStoreOp(i + 1);
  }

  // ---- roots (8.1) ---------------------------------------------------------------------------

  rootObject(role) {
    const r = this.roots[role];
    let assets = 0;
    let bytes = 0;
    if ((role === "working" || role === "picked") && this.lib) {
      const code = TIERS.indexOf(role);
      for (const i of this.lib.live()) if (this.lib.tier[i] === code) { assets++; bytes += this.lib.size[i]; }
    }
    return {
      role, path: r.path, state: r.state, since: r.since, error: r.error,
      marker: r.path ? this.markers.get(r.path) ?? null : null, assets, bytes,
      free_bytes_hint: r.path ? (role === "backup" ? 1.6e12 : 8e11) : null, transfers: r.transfers, probe: r.probe,
    };
  }
  rootsBody() { return {library_id: this.m.libraryId, roots: ROLES.map((r) => this.rootObject(r))}; }
  online(role) { return this.roots[role].state === "online"; }

  setRootState(role, state, error = null) {
    if (!ROLES.includes(role)) throw new Error(`unknown role ${role}`);
    const r = this.roots[role];
    r.state = state;
    r.error = state === "online" ? null : error ?? (state === "offline" ? "marker missing" : state === "stalled" ? "stalled in Put for 30 s" : null);
    r.since = ts(this.m.now());
    this.m.bus.emit("root", {role, path: r.path, state: r.state, since: r.since, error: r.error});
    if (role === "working" || role === "picked") {
      if (state === "online") this.resumeBlocked();
      this.planChanged();
    }
  }

  putRoots(body) {
    const allowed = ["working", "picked", "backup", "previews", "create_markers", "config_only"];
    for (const k of Object.keys(body)) if (!allowed.includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (body.create_markers !== undefined && typeof body.create_markers !== "boolean") throw badRequest("create_markers", "create_markers must be true or false");
    if (body.config_only !== undefined && typeof body.config_only !== "boolean") throw badRequest("config_only", "config_only must be true or false");
    const configOnly = body.config_only === true;
    if (configOnly && body.create_markers === true) throw badRequest("create_markers", "config_only cannot be combined with create_markers");
    if (configOnly && this.m.libraryId) throw fail(409, "library_exists", "a library already exists; save folders without config_only to update its roots");
    const fsx = this.m.fs;
    const invalid = (role, reason, message) => fail(400, "root_invalid", message, {param: role, reason});
    const paths = {};
    const localDirs = [this.m.stateDir, this.m.cacheDir, this.effectiveTempPath()];
    if (this.m.tempDir) localDirs.push(this.m.tempDir);
    for (const role of CORE_ROLES) {
      const p = body[role];
      if (p === undefined) throw badRequest(role, `${role} is required`);
      if (!isRootLocation(p)) throw invalid(role, "not_absolute", `${role} must be an absolute, clean path or an okdisk://host/Share URI`);
      paths[role] = p;
    }
    if ("previews" in body) {
      if (body.previews !== null) {
        if (typeof body.previews !== "string") throw badRequest("previews", "previews must be a string or null");
        if (!isRootLocation(body.previews)) throw invalid("previews", "not_absolute", "previews must be an absolute, clean path or an okdisk://host/Share URI");
        paths.previews = body.previews;
      } else {
        paths.previews = null;
      }
    } else {
      paths.previews = this.roots.previews.path;
    }
    const configured = ROLES.filter((r) => !!paths[r]);
    for (const role of configured) {
      const p = paths[role];
      if (p.startsWith("okdisk://")) continue;
      if (!this.m.libraryId || p !== this.roots[role].path) {
        const st = fsx.stat(p);
        if (!st) throw invalid(role, "not_found", `${p} does not exist`);
        if (!st.dir) throw invalid(role, "not_dir", `${p} is not a directory`);
        if (!st.writable && !(configOnly && role === "backup" && st.readable)) throw invalid(role, "not_writable", `${p} is not writable`);
      }
      for (const inner of localDirs) {
        if (inner && (isInside(p, inner) || isInside(inner, p))) throw invalid(role, "inside_state", `${p} overlaps the state, cache or temp directory`);
      }
    }
    for (let i = 0; i < configured.length; i++) {
      for (let j = i + 1; j < configured.length; j++) {
        const a = configured[i];
        const b = configured[j];
        if (rootsOverlap(paths[a], paths[b])) throw invalid(b, "overlap", "storage paths must be different and none may contain another");
      }
    }
    const missing = [];
    const foreign = [];
    const inUse = [];
    let saveOnly = configOnly;
    if (!this.m.libraryId) {
      const markedRoles = [];
      const markedSet = new Set();
      const markedIds = new Set();
      for (const role of configured) {
        const mk = this.markers.get(paths[role]);
        if (mk) {
          if (mk.role !== role) foreign.push(role);
          else { markedRoles.push(role); markedSet.add(role); markedIds.add(mk.library_id); }
        } else {
          missing.push(role);
        }
      }
      if (!foreign.length && markedIds.size > 1) foreign.push(...markedRoles);
      if (!foreign.length && !configOnly) {
        const coreAllMarked = CORE_ROLES.every((r) => markedSet.has(r));
        if (coreAllMarked) saveOnly = true;
        else if (markedRoles.length > 0) foreign.push(...markedRoles);
      }
    } else {
      for (const role of configured) {
        const mk = this.markers.get(paths[role]);
        if (mk) {
          if (mk.role !== role || mk.library_id !== this.m.libraryId) foreign.push(role);
        } else {
          missing.push(role);
          if (paths[role] !== this.roots[role].path) {
            const code = TIERS.indexOf(role);
            let stored = 0;
            if (role === "working" || role === "picked") for (const i of this.lib.live()) if (this.lib.tier[i] === code) { stored++; break; }
            if (stored) inUse.push(role);
          }
        }
      }
    }
    if (foreign.length) throw fail(409, "root_foreign", "a path carries another library's or role's marker", {roles: foreign});
    if (inUse.length) throw fail(409, "root_in_use", "assets are stored on this tier; its path can only move to a folder with the matching marker", {roles: inUse});
    if (!saveOnly && missing.length && body.create_markers !== true) {
      throw fail(409, "marker_missing", "these folders have no OKPhotos marker; confirm they are really mounted, then send create_markers", {roles: missing});
    }
    if (saveOnly) {
      for (const role of ROLES) {
        const r = this.roots[role];
        const p = paths[role] || null;
        if (!p) {
          r.path = null; r.state = "unset"; r.error = null; r.probe = null; r.since = ts(this.m.now());
        } else {
          const mk = this.markers.get(p);
          r.path = p;
          r.state = mk && mk.role === role ? "online" : "offline";
          r.error = mk && mk.role === role ? null : "marker missing";
          r.since = ts(this.m.now());
        }
        this.m.bus.emit("root", {role, path: r.path, state: r.state, since: r.since, error: r.error});
      }
      this.m.bus.emit("settings", {});
      return {...this.rootsBody(), probe_jobs: []};
    }
    if (!this.m.libraryId) this.m.createLibrary();
    const changed = [];
    for (const role of ROLES) {
      const p = paths[role] || null;
      const r = this.roots[role];
      if (!p) {
        if (r.path !== null || r.state !== "unset") {
          r.path = null; r.state = "unset"; r.error = null; r.probe = null; r.since = ts(this.m.now());
          this.m.bus.emit("root", {role, path: null, state: "unset", since: r.since, error: null});
        }
        continue;
      }
      if (!this.markers.has(p)) {
        this.markers.set(p, {library_id: this.m.libraryId, role, created_at: ts(this.m.now())});
      }
      if (r.path !== p || r.state !== "online") {
        r.path = p;
        r.state = "online";
        r.error = null;
        r.since = ts(this.m.now());
        changed.push(role);
        this.m.bus.emit("root", {role, path: r.path, state: r.state, since: r.since, error: null});
      }
    }
    const probeJobs = changed.map((role) => ({role, job_id: this.probe({role}).job_id}));
    return {...this.rootsBody(), probe_jobs: probeJobs};
  }

  defaultTempPath() { return `${this.m.cacheDir}/tmp`; }

  effectiveTempPath() {
    if (this.m.tempOverride) return this.m.tempOverride;
    if (this.m.tempDir) {
      const st = this.m.fs.stat(this.m.tempDir);
      if (st && st.dir && st.writable) return this.m.tempDir;
    }
    return this.defaultTempPath();
  }

  tempBody() {
    const def = this.defaultTempPath();
    const configured = this.m.tempDir ?? null;
    let effective = def;
    let source = "default";
    let overridden = false;
    let restartRequired = false;
    let fallbackReason = null;
    if (this.m.tempOverride) {
      effective = this.m.tempOverride;
      source = this.m.tempOverrideSource || "cli";
      overridden = true;
      restartRequired = (configured || def) !== effective;
    } else if (configured) {
      const st = this.m.fs.stat(configured);
      if (st && st.dir && st.writable) {
        effective = configured;
        source = "config";
      } else {
        fallbackReason = `${configured} is unavailable or not writable`;
      }
    }
    return {
      effective_path: effective,
      configured_path: configured,
      default_path: def,
      source,
      override_env: "OKPHOTOS_TEMP",
      override_flag: "--temp",
      overridden,
      restart_required: restartRequired,
      writable: true,
      fallback_reason: fallbackReason,
      free_bytes: 103e9,
      total_bytes: 500e9,
      scope: "Effective runtime directory for temporary var files (backup/restore staging and validation, cache staging, RAW preview renders, scan thumbnails, and metadata staging). Durable state (catalog, config, jobs, inbox) stays in STATE and cached renditions stay in CACHE; changing this does not delete or move existing files.",
    };
  }

  putTemp(body) {
    for (const k of Object.keys(body)) if (k !== "path") throw badRequest(k, `unknown field "${k}"`);
    if (!("path" in body)) throw badRequest("path", "path is required (string or null)");
    const p = body.path;
    if (p !== null) {
      if (typeof p !== "string" || !isCleanAbs(p)) throw badRequest("path", "path must be a clean absolute local path or null");
      if (isInside(this.m.stateDir, p) || isInside(this.m.cacheDir, p)) throw badRequest("path", "temp_dir must not equal or contain STATE or CACHE");
      for (const role of ROLES) {
        const rp = this.roots[role].path;
        if (rp && (isInside(p, rp) || isInside(rp, p))) throw badRequest("path", `temp_dir must not overlap the ${role} storage root`);
      }
      const st = this.m.fs.stat(p);
      if (!st) throw badRequest("path", `${p} does not exist`);
      if (!st.dir) throw badRequest("path", `${p} is not a directory`);
      if (!st.writable) throw badRequest("path", `${p} is not writable`);
    }
    this.m.tempDir = p;
    this.m.bus.emit("settings", {});
    return this.tempBody();
  }

  probe(body) {
    for (const k of Object.keys(body)) if (k !== "role") throw badRequest(k, `unknown field "${k}"`);
    if (!ROLES.includes(body.role)) throw badRequest("role", "role must be working, picked, backup or previews");
    const role = body.role;
    if (!this.online(role)) throw fail(503, "root_offline", `the ${role} root is not online`, {root: role});
    const names = ["mkdir", "put_small", "put_large", "fetch_small", "fetch_large", "mtime", "rename", "remove", "free_space"];
    const job = this.m.jobs.start("storage_probe", {total: names.length, unit: "steps", refs: {role}, run: async (ctx) => {
      const steps = [];
      const fault = this.probeFail.get(role) || null;
      this.probeFail.delete(role);
      const required = new Set(["mkdir", "put_small", "put_large", "fetch_small", "fetch_large", "rename", "remove"]);
      let ok = true;
      for (const name of names) {
        ctx.progress(steps.length, undefined, name);
        const ms = name.endsWith("_large") ? (name.startsWith("put") ? 9100 : 4200) : 20 + steps.length * 7;
        await ctx.sleep(Math.min(ms, 300));
        const failed = fault?.step === name;
        const step = {name, ok: !failed && name !== "mtime", ms, error: failed ? fault.error || `${name} failed` : name === "mtime" ? "mtime not preserved" : null};
        if (name.endsWith("_large")) step.bytes = 67108864;
        steps.push(step);
        ctx.progress(steps.length);
        // API.md 8.1: a step after a failed required step is omitted.
        if (failed && required.has(name)) { ok = false; break; }
      }
      const result = {path: this.roots[role].path, role, at: ts(this.m.now()), ok, steps,
        write_mbps: ok ? 7.0 : null, read_mbps: ok ? 15.2 : null, free_bytes_hint: role === "backup" ? 1.6e12 : 8e11};
      this.roots[role].probe = result;
      return result;
    }});
    return {job_id: job.id};
  }

  buildPreviews(body) {
    for (const k of Object.keys(body || {})) throw badRequest(k, `unknown field "${k}"`);
    const busy = this.m.jobs.running("previews_build");
    if (busy) throw fail(409, "job_running", "a previews_build job is already running", {job_id: busy.job.id});
    if (!this.online("previews")) throw fail(503, "root_offline", "the previews root is not online", {root: "previews"});
    const total = 12;
    const job = this.m.jobs.start("previews_build", {total, unit: "assets", run: async (ctx) => {
      ctx.partial = {total, processed: 0, ensured: 0, skipped: 0, failed: 0};
      for (let i = 1; i <= total; i++) {
        ctx.progress(i, total, `building preview ${i} of ${total}`);
        await ctx.sleep(25);
        ctx.partial = {total, processed: i, ensured: i, skipped: 0, failed: 0};
      }
      return {total, processed: total, ensured: total, skipped: 0, failed: 0};
    }});
    return {job_id: job.id};
  }

  warmPreviews(body, signal) {
    for (const k of Object.keys(body || {})) if (k !== "ids") throw badRequest(k, `unknown field "${k}"`);
    if (body?.ids === undefined || body?.ids === null) throw badRequest("ids", "ids is required");
    if (!Array.isArray(body.ids)) throw badRequest("ids", "ids must be an array");
    if (body.ids.length > 64) throw badRequest("ids", "ids must list at most 64 asset ids");
    const dedup = [];
    const seen = new Set();
    for (const id of body.ids) {
      if (typeof id !== "number" || !Number.isSafeInteger(id) || id <= 0) {
        throw badRequest("ids", "ids must contain positive integer ids");
      }
      if (!seen.has(id)) {
        seen.add(id);
        dedup.push(id);
      }
    }
    if (signal?.aborted) {
      throw (typeof DOMException === "function"
        ? new DOMException("The operation was aborted.", "AbortError")
        : Object.assign(new Error("aborted"), {name: "AbortError"}));
    }
    if (dedup.length === 0 || !this.online("previews")) return {ok: true};
    for (const id of dedup) {
      if (signal?.aborted) {
        throw (typeof DOMException === "function"
          ? new DOMException("The operation was aborted.", "AbortError")
          : Object.assign(new Error("aborted"), {name: "AbortError"}));
      }
      if (!this.lib.has(id)) continue;
      // Best-effort shared thumbnail warm: never reads or renders originals.
      this.m.images.get("thumb", id * 7 + (this.lib.editRev[id - 1] || 0), this.lib.orient[id - 1] >= 5);
    }
    return {ok: true};
  }

  // ---- plan (8.2) ----------------------------------------------------------------------------

  rootOf(i) { return this.lib.tier[i] === 1 ? "picked" : "working"; }

  // The items of the current sync plan grouped by kind (asset rows).
  diff() {
    const lib = this.lib;
    const g = {promote: [], demote: [], move: [], sidecar_put: [], trash: []};
    for (const i of lib.live()) {
      if (lib.liveOps.has(i + 1) || lib.tier[i] === 2) continue;
      const p = lib.plannedKind(i);
      if (p && g[p.kind]) g[p.kind].push(i);
    }
    return g;
  }

  blockedFor(kind, i) {
    if (kind === "promote" || kind === "demote") return !(this.online("working") && this.online("picked"));
    return !this.online(this.rootOf(i));
  }

  item(kind, i) {
    const lib = this.lib;
    const want = lib.wantPath(i);
    const stored = lib.storedPath(i);
    const here = this.rootOf(i);
    let src = null;
    let dst = null;
    if (kind === "promote") { src = {root: "working", path: stored}; dst = {root: "picked", path: want}; }
    else if (kind === "demote") { src = {root: "picked", path: stored}; dst = {root: "working", path: want}; }
    else if (kind === "move") { src = {root: here, path: stored}; dst = {root: here, path: want}; }
    else if (kind === "sidecar_put") { dst = {root: here, path: `${want}.okp`}; }
    else if (kind === "trash") { src = {root: here, path: stored}; dst = {root: here, path: `.okphotos/trash/${want}`}; }
    const held = kind === "demote" && !this.m.settings.auto_demote;
    return {asset_id: i + 1, sha: shaOf(i + 1), name: lib.names[i], kind, size: kind === "sidecar_put" ? 3000 : lib.size[i],
      src, dst, held, blocked: this.blockedFor(kind, i) ? "root_offline" : null};
  }

  plan() {
    const d = this.diff();
    let h = 0x811c9dc5;
    const groups = SYNC_KINDS.map((kind, k) => {
      let bytes = 0;
      let blocked = 0;
      for (const i of d[kind]) {
        h = fnvInt(fnvInt(h, k), i + 1);
        bytes += kind === "sidecar_put" ? 3000 : this.lib.size[i];
        if (this.blockedFor(kind, i)) blocked++;
      }
      return {kind, count: d[kind].length, bytes, held: kind === "demote" && !this.m.settings.auto_demote, blocked};
    });
    let store = 0;
    let ops = 0;
    for (const op of this.lib.liveOps.values()) { if (op.kind === "store") store++; else ops++; }
    return {
      plan_id: `p_${hex8(h)}${hex8(fnvInt(h, 7))}`,
      kind: "sync",
      computed_at: ts(this.m.now()),
      policy: {apply: this.m.settings.apply.policy, auto_demote: this.m.settings.auto_demote},
      groups,
      totals: {count: groups.reduce((s, x) => s + x.count, 0), bytes: groups.reduce((s, x) => s + x.bytes, 0)},
      roots: [{role: "working", state: this.roots.working.state}, {role: "picked", state: this.roots.picked.state}],
      in_flight: {store, ops, batch_id: this.runningBatch},
      _diff: d,
    };
  }
  publicPlan(p) { const {_diff, _items, ...rest} = p; return rest; }

  // API.md 8.2: no plan while a tier root is not configured (a library without roots).
  needTierRoots() {
    for (const r of ["working", "picked"]) {
      if (this.roots[r].state === "unset") throw fail(503, "root_offline", "the working and picked roots are not both configured; set them in Settings", {root: r});
    }
  }

  getPlan(query) {
    this.needTierRoots();
    const planId = query.find(([k]) => k === "plan_id")?.[1];
    if (planId !== undefined) {
      return this.publicPlan(this.repairView(this.repair(planId)));
    }
    return this.publicPlan(this.plan());
  }
  // A repair plan as GET shows it: groups already applied are reported with count 0 (each group
  // applies once, API.md 8.6; the daemon's reconcile.RepairPlan does the same).
  repairView(rep) {
    const applied = rep.applied || new Set();
    const groups = rep.plan.groups.map((g) => (applied.has(g.kind) ? {...g, count: 0, bytes: 0, blocked: 0} : {...g}));
    return {...rep.plan, groups, totals: {count: groups.reduce((a, g) => a + g.count, 0), bytes: groups.reduce((a, g) => a + g.bytes, 0)}};
  }
  repair(planId) {
    const rep = this.repairs.get(planId);
    if (!rep || this.m.now() - rep.created > 86400000) throw fail(409, "plan_stale", "this repair plan is unknown or expired", {current_plan_id: null});
    return rep;
  }

  planItems(query) {
    this.needTierRoots();
    const planId = query.find(([k]) => k === "plan_id")?.[1];
    const kind = query.find(([k]) => k === "kind")?.[1];
    if (!planId) throw badRequest("plan_id", "plan_id is required");
    if (!kind) throw badRequest("kind", "kind is required");
    const limitRaw = query.find(([k]) => k === "limit")?.[1];
    const limit = limitRaw === undefined ? 200 : Number(limitRaw);
    if (!Number.isInteger(limit) || limit < 1 || limit > 1000 || (limitRaw !== undefined && !/^\d+$/.test(limitRaw))) throw badRequest("limit", "limit must be between 1 and 1000");
    let items;
    if (planId.startsWith("r_")) {
      const rep = this.repair(planId);
      if (!REPAIR_KINDS.includes(kind)) throw badRequest("kind", `kind must be one of ${REPAIR_KINDS.join(", ")}`);
      items = rep.applied?.has(kind) ? [] : rep.items.filter((it) => it.kind === kind);
    } else {
      if (!SYNC_KINDS.includes(kind)) throw badRequest("kind", `kind must be one of ${SYNC_KINDS.join(", ")}`);
      const p = this.plan();
      if (p.plan_id !== planId) throw fail(409, "plan_stale", "the plan changed since it was fetched", {current_plan_id: p.plan_id});
      items = p._diff[kind].map((i) => this.item(kind, i));
    }
    let start = 0;
    const after = query.find(([k]) => k === "after")?.[1];
    if (after !== undefined) {
      const c = decodeCursor(after);
      if (!c || c.p !== planId || c.k !== kind || !Number.isInteger(c.o)) throw badRequest("after", "after is not a cursor of this plan and kind");
      start = c.o;
    }
    const page = items.slice(start, start + limit);
    const next = start + limit < items.length ? encodeCursor({p: planId, k: kind, o: start + limit}) : null;
    return {items: page, next};
  }

  // plan events: when the diff changed, at most once per second.
  planChanged() {
    if (!this.m.libraryId) return;
    if (this.planTimer) return;
    const wait = Math.max(0, 1000 - (Date.now() - this.lastPlanSent));
    this.planTimer = setTimeout(() => {
      this.planTimer = null;
      this.m.timers.delete(t);
      if (!this.m.libraryId) return;
      const p = this.plan();
      const held = p.groups.find((g) => g.kind === "demote");
      const key = `${p.plan_id}/${held.held}`;
      if (key === this.lastPlanId) return;
      this.lastPlanId = key;
      this.lastPlanSent = Date.now();
      this.m.bus.emit("plan", {plan_id: p.plan_id, counts: Object.fromEntries(p.groups.map((g) => [g.kind, g.count])),
        held_demotions: held.held ? held.count : 0, bytes: p.totals.bytes});
    }, Math.min(wait, 50));
    const t = this.planTimer;
    this.m.timers.add(t);
  }

  // assets events with reason "storage", batched.
  assetsChanged(id) {
    this.assetBuf.add(id);
    if (this.assetTimer) return;
    this.assetTimer = setTimeout(() => {
      this.m.timers.delete(this.assetTimer);
      this.assetTimer = null;
      const ids = [...this.assetBuf];
      this.assetBuf.clear();
      const folders = new Set(ids.map((x) => this.lib.folder[x - 1]));
      this.m.bus.emit("assets", {reason: "storage", ids: ids.length <= 500 ? ids : null, folder_ids: [...folders]});
    }, 250);
    this.m.timers.add(this.assetTimer);
  }

  // ---- operations (8.4) ----------------------------------------------------------------------

  newOp(kind, assetId, fields) {
    const op = {
      id: ++this.opSeq, batch_id: null, kind, asset_id: assetId, name: assetId ? this.lib.names[assetId - 1] : fields.name,
      src: null, dst: null, step: STEPS[kind]?.[0] ?? "repair", state: "queued", attempts: 0,
      next_try_at: null, last_error: null, bytes: assetId ? this.lib.size[assetId - 1] : 0, updated_at: ts(this.m.now()),
      ...fields,
    };
    this.ops.push(op);
    if (assetId) this.lib.liveOps.set(assetId, op);
    return op;
  }
  addStoreOp(id) {
    const i = id - 1;
    this.newOp("store", id, {dst: {root: "working", path: this.lib.wantPath(i)}});
    this.kickStore();
  }

  emitOp(op) {
    op.updated_at = ts(this.m.now());
    const now = Date.now();
    while (this.opTimes.length && now - this.opTimes[0] > 1000) this.opTimes.shift();
    const terminal = !LIVE.has(op.state);
    if (this.opTimes.length >= 10 && !terminal) return; // dropped; batch events cover it
    this.opTimes.push(now);
    this.m.bus.emit("op", {op: {...op}});
  }

  stillWanted(op) {
    const lib = this.lib;
    const i = op.asset_id - 1;
    if (!op.asset_id) return true;
    if (lib.gone[i]) return false;
    switch (op.kind) {
      case "promote": return lib.wantTier(i) === 1 && lib.tier[i] === 0 && !lib.trashed[i];
      case "demote": return lib.wantTier(i) === 0 && lib.tier[i] === 1 && !lib.trashed[i];
      case "move": return lib.movedFrom.has(op.asset_id) || (lib.trashDone[i] && !lib.trashed[i]);
      case "sidecar_put": return lib.sidecarStale(i);
      case "trash": return lib.trashed[i] && !lib.trashDone[i];
      default: return true;
    }
  }

  opRoots(op) {
    if (op.kind === "promote" || op.kind === "demote") return ["working", "picked"];
    if (op.kind === "store") return ["working"];
    const r = op.dst?.root || op.src?.root || "working";
    return [r];
  }

  // Runs one operation to a resting state. Returns its final state.
  async runOp(op, sleep) {
    if (!this.stillWanted(op)) {
      op.state = "skipped";
      this.finishOp(op);
      return op.state;
    }
    const roots = this.opRoots(op);
    if (!roots.every((r) => this.online(r))) {
      op.state = "blocked";
      this.emitOp(op);
      return op.state;
    }
    op.state = "running";
    op.attempts++;
    const steps = STEPS[op.kind] || ["repair"];
    const per = op.kind === "promote" || op.kind === "demote" ? 12 : 4;
    for (const r of roots) this.roots[r].transfers++;
    try {
      for (const step of steps) {
        op.step = step;
        this.emitOp(op);
        await sleep(per);
        if (!roots.every((r) => this.online(r))) {
          op.state = "blocked";
          this.emitOp(op);
          return op.state;
        }
      }
    } finally {
      for (const r of roots) this.roots[r].transfers = Math.max(0, this.roots[r].transfers - 1);
    }
    if (this.retryNext > 0) {
      this.retryNext--;
      op.state = "retrying";
      op.last_error = {error: "timeout", message: "no progress for 30 s (injected by the mock)"};
      const delay = 15000 / this.m.speed;
      op.next_try_at = ts(this.m.now() + delay);
      this.emitOp(op);
      const t = setTimeout(() => {
        this.m.timers.delete(t);
        if (op.state !== "retrying") return;
        op.state = "queued";
        op.next_try_at = null;
        this.emitOp(op);
        this.resumeBlocked();
      }, delay);
      this.m.timers.add(t);
      return op.state;
    }
    if (this.failNext > 0) {
      this.failNext--;
      op.state = "failed";
      op.last_error = {error: "io_error", message: "input/output error (injected by the mock)"};
      this.finishOp(op);
      return op.state;
    }
    this.applyEffect(op);
    op.state = "done";
    op.last_error = null;
    this.finishOp(op);
    return op.state;
  }

  finishOp(op) {
    if (op.asset_id && this.lib.liveOps.get(op.asset_id) === op && !LIVE.has(op.state)) this.lib.liveOps.delete(op.asset_id);
    this.emitOp(op);
    if (op.asset_id) this.assetsChanged(op.asset_id);
    this.planChanged();
  }

  applyEffect(op) {
    const lib = this.lib;
    const id = op.asset_id;
    const i = id - 1;
    const now = this.m.now();
    switch (op.kind) {
      case "store": lib.tier[i] = 0; lib.local[i] = 1; lib.verified[i] = now; lib.sidecarRev[i] = lib.metaRev[i]; break;
      case "promote": lib.tier[i] = 1; lib.verified[i] = now; lib.sidecarRev[i] = lib.metaRev[i]; break;
      case "demote": lib.tier[i] = 0; lib.verified[i] = now; lib.sidecarRev[i] = lib.metaRev[i]; break;
      case "move": lib.movedFrom.delete(id); lib.trashDone[i] = 0; break;
      case "sidecar_put": lib.sidecarRev[i] = lib.metaRev[i]; break;
      case "trash": lib.trashDone[i] = 1; break;
      case "adopt": {
        const nid = this.m.addAdopted(op);
        op.asset_id = nid;
        break;
      }
      case "forget": if (id) { lib.gone[i] = 1; lib.touched(); } break;
      default: break;
    }
    lib.version++;
  }

  // Operations that are queued, blocked or put back by retry run here when no batch job runs.
  resumeBlocked() {
    if (this.background) return;
    const run = async () => {
      for (;;) {
        const next = this.ops.find((o) => (o.state === "blocked" || o.state === "queued") && o.kind !== "store" &&
          this.opRoots(o).every((r) => this.online(r)) && !this.inJob?.has(o));
        if (!next) break;
        await this.runOp(next, (ms) => this.m.wait(ms));
      }
      this.background = null;
    };
    this.background = true; // set before run(): it may finish synchronously
    run();
    this.kickStore();
  }

  kickStore() {
    if (this.storeTimer) return;
    const tick = () => {
      this.storeTimer = null;
      const pending = this.ops.filter((o) => o.kind === "store" && LIVE.has(o.state));
      if (!pending.length) return;
      const online = this.online("working");
      let n = 0;
      for (const op of pending) {
        if (n >= 2) break; // about five files a second at speed 1, so the inbox state is visible
        n++;
        if (!online) {
          if (op.state !== "blocked") { op.state = "blocked"; this.emitOp(op); }
          continue;
        }
        op.step = "unpin";
        op.attempts++;
        this.applyEffect(op);
        op.state = "done";
        this.finishOp(op);
      }
      if (online) { this.m.cacheChanged(); this.schedule(); }
    };
    this.schedule = () => {
      if (this.storeTimer) return;
      this.storeTimer = setTimeout(tick, 400 / this.m.speed);
      this.m.timers.add(this.storeTimer);
    };
    this.schedule();
  }

  listOps(query) {
    const allowed = ["state", "kind", "batch", "asset", "after", "limit"];
    for (const [k] of query) if (!allowed.includes(k)) throw badRequest(k, `unknown query parameter "${k}"`);
    const get = (k) => query.find(([n]) => n === k)?.[1];
    const list = (k, values) => {
      const v = get(k);
      if (v === undefined) return null;
      const parts = v.split(",");
      for (const p of parts) if (!values.includes(p)) throw badRequest(k, `${k} takes ${values.join(", ")}`);
      return parts;
    };
    const states = list("state", OP_STATES);
    const kinds = list("kind", ["store", ...SYNC_KINDS, ...REPAIR_KINDS]);
    const int = (k) => {
      const v = get(k);
      if (v === undefined) return null;
      if (!/^\d+$/.test(v)) throw badRequest(k, `${k} must be an id`);
      return Number(v);
    };
    const batch = int("batch");
    const asset = int("asset");
    const limitRaw = get("limit");
    const limit = limitRaw === undefined ? 200 : Number(limitRaw);
    if (!/^\d+$/.test(limitRaw ?? "200") || limit < 1 || limit > 1000) throw badRequest("limit", "limit must be between 1 and 1000");
    let below = Infinity;
    const after = get("after");
    if (after !== undefined) {
      const c = decodeCursor(after);
      if (!c || c.e !== "ops" || !Number.isInteger(c.id)) throw badRequest("after", "after is not a cursor of this endpoint");
      below = c.id;
    }
    const items = [];
    let more = false;
    for (let k = this.ops.length - 1; k >= 0; k--) {
      const op = this.ops[k];
      if (op.id >= below) continue;
      if (states && !states.includes(op.state)) continue;
      if (kinds && !kinds.includes(op.kind)) continue;
      if (batch !== null && op.batch_id !== batch) continue;
      if (asset !== null && op.asset_id !== asset) continue;
      if (items.length === limit) { more = true; break; }
      items.push({...op});
    }
    const counts = {queued: 0, running: 0, retrying: 0, blocked: 0, failed: 0};
    for (const op of this.ops) if (op.state in counts) counts[op.state]++;
    return {items, next: more ? encodeCursor({e: "ops", id: items.at(-1).id}) : null, counts};
  }

  retry(body) {
    for (const k of Object.keys(body)) if (!["ids", "all_failed"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    let ops;
    if (body.all_failed !== undefined) {
      if (body.all_failed !== true) throw badRequest("all_failed", "all_failed must be true");
      if (body.ids !== undefined) throw badRequest("ids", "give ids or all_failed, not both");
      ops = this.ops.filter((o) => o.state === "failed");
    } else {
      const ids = body.ids;
      if (!Array.isArray(ids) || !ids.length || !ids.every((x) => isInt(x))) throw badRequest("ids", "ids must be a non-empty array of op ids");
      ops = ids.map((id) => this.ops.find((o) => o.id === id));
      const missing = ids.filter((_, k) => !ops[k]);
      if (missing.length) throw fail(404, "op_not_found", "unknown operation ids", {ids: missing});
      const notFailed = ops.filter((o) => o.state !== "failed").map((o) => o.id);
      if (notFailed.length) throw fail(409, "conflict", "only failed operations can be retried", {ids: notFailed});
    }
    for (const op of ops) {
      op.state = "queued";
      op.last_error = null;
      if (op.asset_id) this.lib.liveOps.set(op.asset_id, op);
      this.emitOp(op);
    }
    if (ops.length) { this.resumeBlocked(); this.planChanged(); }
    return {retried: ops.length};
  }

  // ---- apply (8.3) ---------------------------------------------------------------------------

  apply(body) {
    this.needTierRoots();
    for (const k of Object.keys(body)) if (!["plan_id", "kinds"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.plan_id !== "string" || !body.plan_id) throw badRequest("plan_id", "plan_id is required");
    const repair = body.plan_id.startsWith("r_");
    const valid = repair ? REPAIR_KINDS : SYNC_KINDS;
    if (body.kinds !== undefined) {
      if (!Array.isArray(body.kinds) || !body.kinds.every((k) => valid.includes(k))) {
        throw badRequest("kinds", `kinds must be a list of ${valid.join(", ")}`);
      }
    }
    let groups;
    let items;
    if (repair) {
      const rep = this.repair(body.plan_id);
      groups = this.repairView(rep).groups;
      items = (kind) => (rep.applied?.has(kind) ? [] : rep.items.filter((it) => it.kind === kind));
    } else {
      const p = this.plan();
      if (p.plan_id !== body.plan_id) throw fail(409, "plan_stale", "the plan changed since it was reviewed", {current_plan_id: p.plan_id});
      groups = p.groups;
      items = (kind) => p._diff[kind].map((i) => this.item(kind, i));
    }
    const busy = this.m.jobs.running("storage_apply");
    if (busy) throw fail(409, "job_running", "a storage_apply job is already running", {job_id: busy.job.id});
    const kinds = body.kinds ?? groups.filter((g) => !g.held).map((g) => g.kind);
    const selected = [];
    for (const kind of kinds) selected.push(...items(kind));
    if (!selected.length) throw fail(409, "plan_empty", "nothing was selected to apply");
    const batchId = ++this.batchSeq;
    const ops = selected.map((it) => this.newOp(it.kind, it.asset_id, {batch_id: batchId, src: it.src, dst: it.dst,
      bytes: it.size, name: it.name}));
    if (repair) {
      const rep = this.repair(body.plan_id);
      rep.applied ||= new Set();
      for (const k of kinds) rep.applied.add(k); // a group applies once; again is plan_empty
    }
    this.inJob = new Set(ops);
    this.runningBatch = batchId;
    this.planChanged();
    const bytesTotal = ops.reduce((s, o) => s + o.bytes, 0);
    const job = this.m.jobs.start("storage_apply", {total: ops.length, unit: "files", run: async (ctx) => {
      const tally = () => {
        const r = {batch_id: batchId, ops: ops.length, done: 0, failed: 0, blocked: 0, skipped: 0, retrying: 0, bytes: 0, by_kind: {}};
        for (const o of ops) {
          if (o.state in r && o.state !== "ops") r[o.state]++;
          if (o.state === "done") r.bytes += o.bytes;
          if (o.state === "done" || o.state === "failed") {
            const b = r.by_kind[o.kind] || (r.by_kind[o.kind] = {done: 0, failed: 0});
            b[o.state]++;
          }
        }
        return r;
      };
      let lastBatch = 0;
      const batchEvent = (phase) => {
        const r = tally();
        const running = ops.filter((o) => o.state === "running").length;
        const retrying = ops.filter((o) => o.state === "retrying").length;
        const blocked = ops.filter((o) => o.state === "blocked").length;
        this.m.bus.emit("batch", {batch_id: batchId, job_id: job.id, total: ops.length, done: r.done, failed: r.failed,
          running, retrying, blocked, bytes_done: r.bytes, bytes_total: bytesTotal, phase});
        lastBatch = Date.now();
      };
      try {
        batchEvent("copy");
        let k = 0;
        for (const op of ops) {
          if (ctx.cancelled) break;
          ctx.progress(k, undefined, op.name);
          await this.runOp(op, (ms) => ctx.sleep(ms).catch(() => {}));
          k++;
          ctx.progress(k);
          ctx.partial = tally();
          if (Date.now() - lastBatch >= 1000) batchEvent("copy");
        }
        // Operations put back in the queue while the batch ran (a retry came due) run now: the job
        // ends only when no operation of the batch can make progress (API.md 8.3).
        for (let again = ops.filter((o) => o.state === "queued" && o.attempts > 0); again.length && !ctx.cancelled; again = ops.filter((o) => o.state === "queued" && o.attempts > 0)) {
          for (const op of again) await this.runOp(op, (ms) => ctx.sleep(ms).catch(() => {}));
        }
        for (const op of ops) {
          if (op.state === "queued" && op.attempts === 0) {
            op.state = "cancelled";
            this.finishOp(op);
          }
        }
        batchEvent("release");
        // Phase 2 (PLAN 6.7): re-check each copy, then release the source; short in the mock.
        if (!ctx.cancelled && ops.some((o) => (o.kind === "promote" || o.kind === "demote") && o.state === "done")) await ctx.sleep(600).catch(() => {});
        batchEvent("done");
        ctx.partial = tally();
        ctx.check();
        return tally();
      } finally {
        this.inJob = null;
        this.runningBatch = null;
        this.planChanged();
        if (ops.some((o) => o.state === "blocked" || o.state === "queued")) this.resumeBlocked();
        if (this.m.settings.backup.schedule.after_apply) this.m.backup.run({}, {auto: true});
      }
    }});
    return {job_id: job.id, batch_id: batchId};
  }

  // ---- cache (8.5) ---------------------------------------------------------------------------

  cacheBody() {
    const lib = this.lib;
    const caps = this.m.settings.cache;
    let inboxBytes = 0;
    let inboxCount = 0;
    let live = 0;
    if (lib && this.m.libraryId) {
      for (const i of lib.live()) {
        live++;
        if (lib.tier[i] === 2) { inboxBytes += lib.size[i]; inboxCount++; }
      }
    }
    const has = !!this.m.libraryId;
    const kind = (name, cap, evictable, pinned = 0) => {
      const s = this.cacheStats[name];
      return {kind: name, bytes: has ? s.bytes : 0, count: has ? s.count : 0, cap_bytes: cap, pinned_bytes: has ? pinned : 0, evictable};
    };
    this.cacheStats.thumbs = {bytes: live * 19800, count: live};
    return {
      kinds: [
        kind("thumbs", null, false),
        kind("previews", caps.previews_cap_bytes, true),
        kind("embedded", caps.embedded_cap_bytes, true),
        kind("originals", caps.originals_cap_bytes, true, Math.min(this.cacheStats.originals.bytes, 850124800)),
        kind("proxies", caps.proxies_cap_bytes, true),
      ],
      inbox: {bytes: inboxBytes, count: inboxCount, min_free_bytes: caps.inbox_min_free_bytes, paused: this.m.inboxPaused || false},
      disks: {
        state: {path: this.m.stateDir, free_bytes: 103e9 - inboxBytes, total_bytes: 500e9},
        cache: {path: this.m.cacheDir, free_bytes: 103e9 - inboxBytes, total_bytes: 500e9},
      },
    };
  }

  evict(body) {
    for (const k of Object.keys(body)) if (!["kinds", "target_bytes"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const evictable = ["previews", "embedded", "originals", "proxies"];
    if (!Array.isArray(body.kinds) || !body.kinds.length) throw badRequest("kinds", "kinds must be a non-empty list");
    for (const k of body.kinds) {
      if (k === "thumbs") throw badRequest("kinds", "thumbnails are never evicted");
      if (!evictable.includes(k)) throw badRequest("kinds", `kinds takes ${evictable.join(", ")}`);
    }
    const target = body.target_bytes ?? 0;
    if (!isInt(target) || target < 0) throw badRequest("target_bytes", "target_bytes must be a non-negative integer");
    const byKind = {};
    let freed = 0;
    for (const k of body.kinds) {
      const s = this.cacheStats[k];
      const pinned = k === "originals" ? Math.min(s.bytes, 850124800) : 0;
      const keep = Math.max(target, pinned);
      const f = Math.max(0, s.bytes - keep);
      if (f > 0) { s.count = Math.round(s.count * (keep / s.bytes)); s.bytes = keep; }
      byKind[k] = f;
      freed += f;
    }
    this.m.cacheChanged();
    return {freed_bytes: freed, by_kind: byKind};
  }

  // ---- verify (8.6) --------------------------------------------------------------------------

  verify(body) {
    for (const k of Object.keys(body)) if (!["depth", "roles"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (!["quick", "deep"].includes(body.depth)) throw badRequest("depth", "depth must be quick or deep");
    const roles = body.roles ?? ["working", "picked"];
    if (!Array.isArray(roles) || !roles.length || !roles.every((r) => r === "working" || r === "picked")) {
      throw badRequest("roles", "roles must list working and/or picked");
    }
    for (const r of roles) if (!this.online(r)) throw fail(503, "root_offline", `the ${r} root is not online`, {root: r});
    const deep = body.depth === "deep";
    const lib = this.lib;
    const rows = [];
    for (const i of lib.live()) if (!lib.trashed[i] && roles.includes(TIERS[lib.tier[i]])) rows.push(i);
    // Deep verify is resumable (API.md 8.6): a cancelled one continues from where it stopped the
    // next time a deep verify of the same roots starts. Its progress is in bytes.
    const key = roles.join();
    const from = deep ? Math.min(this.deepPos.get(key) || 0, rows.length) : 0;
    let totalBytes = 0;
    if (deep) for (const i of rows) totalBytes += lib.size[i];
    let doneBytes = 0;
    if (deep) for (let k = 0; k < from; k++) doneBytes += lib.size[rows[k]];
    const job = this.m.jobs.start("storage_verify", {total: deep ? totalBytes : rows.length, unit: deep ? "bytes" : "assets", run: async (ctx) => {
      const steps = 20;
      let hashed = 0;
      let checked = from;
      const findings = {missing: 0, unknown: 0, size_mismatch: 0, hash_mismatch: 0, leftover_part: 0, both_tiers: 0, sidecar_stale: 0};
      const result = (complete, n) => ({depth: body.depth, checked: n, bytes_hashed: hashed, findings: {...findings}, plan_id: null, complete});
      if (deep && from) ctx.log("info", `resuming a deep verify at ${from} of ${rows.length}`);
      ctx.progress(deep ? doneBytes : from);
      for (let s = 1; s <= steps; s++) {
        const upto = Math.floor((rows.length * s) / steps);
        if (upto <= checked) continue;
        ctx.partial = result(false, checked);
        await ctx.sleep(deep ? 150 : 50);
        if (deep) for (let k = checked; k < upto; k++) { hashed += lib.size[rows[k]]; doneBytes += lib.size[rows[k]]; }
        checked = upto;
        if (deep) this.deepPos.set(key, checked);
        ctx.progress(deep ? doneBytes : upto, undefined, rows[upto - 1] !== undefined ? lib.names[rows[upto - 1]] : "");
      }
      if (deep) this.deepPos.delete(key);
      for (const i of rows) if (lib.sidecarStale(i)) findings.sidecar_stale++;
      const items = [];
      const pick = rows.filter((i) => !lib.liveOps.has(i + 1)).slice(0, 2);
      if (pick[0] !== undefined) {
        findings.missing = 1;
        items.push({...this.item("move", pick[0]), kind: "restore", src: null, held: false, blocked: null});
      }
      if (deep && pick[1] !== undefined) {
        findings.hash_mismatch = 1;
        items.push({...this.item("move", pick[1]), kind: "forget", src: null, dst: null, held: true, blocked: null});
      }
      for (let k = 1; k <= 2; k++) {
        items.push({asset_id: null, sha: null, name: `XTRA_${String(k).padStart(4, "0")}.DNG`, kind: "adopt", size: 41943040 + k,
          src: {root: roles[0], path: `Unsorted/XTRA_${String(k).padStart(4, "0")}.DNG`}, dst: null, held: false, blocked: null});
        findings.unknown++;
      }
      findings.leftover_part = 1;
      items.push({asset_id: null, sha: null, name: ".part-mock01", kind: "remove_part", size: 1048576,
        src: {root: roles[0], path: "2026/.part-mock01"}, dst: null, held: false, blocked: null});
      for (const [id, rep] of this.repairs) if (rep.roles.join() === roles.join()) this.repairs.delete(id);
      const planId = `r_${new Date(this.m.now()).toISOString().replace(/[-:]/g, "").slice(0, 15)}Z${hex8(this.opSeq + this.batchSeq).slice(4)}`;
      const groups = REPAIR_KINDS.map((kind) => {
        const its = items.filter((it) => it.kind === kind);
        return {kind, count: its.length, bytes: its.reduce((s2, it) => s2 + it.size, 0), held: kind === "forget", blocked: 0};
      });
      const plan = {plan_id: planId, kind: "repair", computed_at: ts(this.m.now()),
        policy: {apply: this.m.settings.apply.policy, auto_demote: this.m.settings.auto_demote}, groups,
        totals: {count: items.length, bytes: groups.reduce((s2, g) => s2 + g.bytes, 0)},
        roots: [{role: "working", state: this.roots.working.state}, {role: "picked", state: this.roots.picked.state}],
        in_flight: {store: 0, ops: 0, batch_id: this.runningBatch}};
      this.repairs.set(planId, {plan, items, roles, created: this.m.now()});
      return {...result(true, rows.length), plan_id: planId};
    }});
    return {job_id: job.id};
  }

  // ---- trash (8.7) ---------------------------------------------------------------------------

  emptyTrash(body) {
    for (const k of Object.keys(body)) if (k !== "confirm") throw badRequest(k, `unknown field "${k}"`);
    if (body.confirm !== true) throw badRequest("confirm", "confirm must be true");
    const job = this.m.jobs.start("trash_empty", {total: 0, unit: "files", run: async (ctx) => {
      const lib = this.lib;
      const rows = [];
      for (const i of lib.live()) if (lib.trashed[i] && lib.trashDone[i] && this.online(this.rootOf(i))) rows.push(i);
      ctx.progress(0, rows.length);
      let bytes = 0;
      const ids = [];
      for (let k = 0; k < rows.length; k++) {
        await ctx.sleep(5);
        const i = rows[k];
        lib.gone[i] = 1;
        bytes += lib.size[i];
        ids.push(i + 1);
        ctx.progress(k + 1, undefined, lib.names[i]);
        ctx.partial = {files: k + 1, assets: k + 1, bytes};
      }
      lib.touched();
      if (ids.length) {
        this.m.bus.emit("assets", {reason: "trash", ids: ids.length <= 500 ? ids : null, folder_ids: [...new Set(rows.map((i) => lib.folder[i]))]});
        this.m.bus.emit("folders", {reason: "counts"});
      }
      return {files: ids.length, assets: ids.length, bytes};
    }});
    return {job_id: job.id};
  }

  // ---- catalog rebuild (8.8) ------------------------------------------------------------------
  // A shape-level stand-in: the candidate is the current catalog's counts; install changes
  // nothing in the mock's library.

  rebuild(body) {
    for (const k of Object.keys(body)) if (k !== "working" && k !== "picked") throw badRequest(k, `unknown field "${k}"`);
    const paths = {};
    for (const role of ["working", "picked"]) {
      const p = body[role] ?? this.roots[role].path;
      if (p == null) throw badRequest(role, `no ${role} root is configured: give its path`);
      if (!isCleanAbs(p)) throw fail(400, "root_invalid", `the ${role} path must be an absolute, clean path`, {param: role, reason: "not_absolute"});
      if (!this.markers.has(p)) throw fail(409, "marker_missing", `the ${role} path has no OKPhotos marker`, {roles: [role]});
      paths[role] = p;
    }
    const job = this.m.jobs.start("catalog_rebuild", {total: 2, unit: "files", run: async (ctx) => {
      await ctx.sleep(20);
      ctx.progress(2, 2);
      const byTier = {working: 0, picked: 0};
      let assets = 0;
      for (const i of this.lib ? this.lib.live() : []) {
        const t = TIERS[this.lib.tier[i]];
        if (t in byTier && !this.lib.trashed[i]) { byTier[t]++; assets++; }
      }
      this.rebuildId = `rb_${ts(this.m.now()).replace(/[-:]/g, "")}`;
      return {rebuild_id: this.rebuildId, library_id: this.m.libraryId || hex8(1).repeat(4), working: paths.working, picked: paths.picked,
        assets, by_tier: byTier, folders: 0, stacks: 0, edited: 0, sidecars_used: assets, no_sidecar: [], damaged: [],
        duplicates: [], renamed: [], failed: [], not_recovered: ["collections and collection membership (sidecars do not carry them)"]};
    }});
    return {job_id: job.id};
  }

  rebuildInstall(body) {
    for (const k of Object.keys(body)) if (k !== "rebuild_id" && k !== "replace") throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.rebuild_id !== "string" || !body.rebuild_id) throw badRequest("rebuild_id", "rebuild_id is required");
    if (!this.rebuildId || body.rebuild_id !== this.rebuildId) throw fail(404, "rebuild_not_found", `no complete rebuilt catalog ${body.rebuild_id}`);
    if (this.m.libraryId && body.replace !== true) throw fail(409, "library_exists", "a library exists; send replace: true to replace its catalog");
    const id = this.rebuildId;
    const job = this.m.jobs.start("catalog_rebuild", {total: 1, unit: "steps", run: async (ctx) => {
      await ctx.sleep(20);
      this.rebuildId = null;
      let assets = 0;
      for (const i of this.lib ? this.lib.live() : []) if (!this.lib.trashed[i]) assets++;
      return {rebuild_id: id, library_id: this.m.libraryId, assets,
        replaced: this.m.libraryId ? "okphotos.db.replaced-20261210T081500Z" : null};
    }});
    return {job_id: job.id};
  }

  dispose() {
    clearTimeout(this.storeTimer);
    clearTimeout(this.planTimer);
    clearTimeout(this.assetTimer);
  }
}
export {GIB, ROLES};
