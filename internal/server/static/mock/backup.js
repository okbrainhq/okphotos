// mock/backup.js - settings (API.md 10) and catalog backup/restore (API.md 9) of the mock.
import {fail, badRequest, ts, isCleanAbs, isInt, hex8, fnv} from "./util.js";

const GIB = 1073741824;
const hhmm = (v) => (typeof v === "string" && /^([01]\d|2[0-3]):[0-5]\d$/.test(v) ? null : "must be HH:MM");
const int = (lo, hi) => (v) => (isInt(v) && v >= lo && v <= hi ? null : `must be an integer from ${lo} to ${hi}`);
const oneOf = (...vals) => (v) => (vals.includes(v) ? null : `must be one of ${vals.join(", ")}`);
const bool = (v) => (typeof v === "boolean" ? null : "must be true or false");
const cap = (v) => (isInt(v) && v >= GIB ? null : "must be an integer of at least 1 GiB");

const SCHEMA = {
  apply: {policy: oneOf("manual", "scheduled", "idle"), at: hhmm, idle_minutes: int(1, 1440)},
  auto_demote: bool,
  verify: oneOf("hash", "size"),
  transfers_per_root: int(1, 8),
  watchdog_seconds: int(5, 600),
  cache: {originals_cap_bytes: cap, previews_cap_bytes: cap, embedded_cap_bytes: cap, proxies_cap_bytes: cap, inbox_min_free_bytes: cap},
  backup: {
    schedule: {mode: oneOf("daily", "interval", "off"), at: hhmm,
      interval_minutes: (v) => (v === null ? null : int(15, 10080)(v)), after_apply: bool},
    retention: {daily: int(1, 365), weekly: int(0, 520), monthly: int(0, 1200)},
  },
  deep_verify: {mode: oneOf("off", "nightly"), at: hhmm, slice_minutes: int(5, 600)},
};

export function defaultSettings() {
  return {
    apply: {policy: "manual", at: "02:00", idle_minutes: 15},
    auto_demote: false,
    verify: "hash",
    transfers_per_root: 2,
    watchdog_seconds: 30,
    cache: {originals_cap_bytes: 100000000000, previews_cap_bytes: 20000000000, embedded_cap_bytes: 10000000000,
      proxies_cap_bytes: 20000000000, inbox_min_free_bytes: 20000000000},
    backup: {schedule: {mode: "daily", at: "03:00", interval_minutes: null, after_apply: false}, retention: {daily: 7, weekly: 4, monthly: 12}},
    deep_verify: {mode: "off", at: "01:00", slice_minutes: 60},
  };
}

// Validates a partial settings object against SCHEMA and merges it into `into` (recursively).
export function mergeSettings(into, patch) {
  const next = JSON.parse(JSON.stringify(into));
  const walk = (schema, target, value, prefix) => {
    if (!value || typeof value !== "object" || Array.isArray(value)) throw badRequest(prefix || "settings", `${prefix || "settings"} must be an object`);
    for (const [k, v] of Object.entries(value)) {
      const name = prefix ? `${prefix}.${k}` : k;
      const rule = schema[k];
      if (!rule) throw badRequest(name, `unknown setting ${name}`);
      if (typeof rule === "function") {
        const msg = rule(v);
        if (msg) throw badRequest(name, `${name} ${msg}`);
        target[k] = v;
      } else {
        walk(rule, target[k], v, name);
      }
    }
  };
  walk(SCHEMA, next, patch, "");
  if (next.backup.schedule.mode === "interval" && next.backup.schedule.interval_minutes === null) {
    throw badRequest("backup.schedule.interval_minutes", "backup.schedule.interval_minutes is required with mode interval");
  }
  return next;
}

const snapName = (ms) => `okphotos-${new Date(ms).toISOString().replace(/[-:]/g, "").slice(0, 15)}Z.db.gz`;
const shaFor = (name) => {
  let s = "";
  let h = fnv(name);
  while (s.length < 64) { h = fnv(s + name, h); s += hex8(h); }
  return s.slice(0, 64);
};

export class Backup {
  constructor(m) {
    this.m = m;
    this.state = "idle";
    this.error = null;
    this.lastAttempt = null;
    this.snapshots = []; // catalog records, newest first
    this.onRoot = new Map(); // backup root path -> [{snapshot}] as found on the root
  }

  seed(assets) {
    const day = 86400000;
    const base = Date.UTC(2026, 11, 10, 3, 0, 0);
    for (let k = 0; k < 10; k++) {
      const at = Math.min(base, this.m.now()) - k * day;
      const name = snapName(at - (at % day) + 3 * 3600000);
      this.snapshots.push({name, at: ts(at - (at % day) + 3 * 3600000), size: 48200100 - k * 41000, sha256: shaFor(name),
        schema: 1, assets: Math.max(0, assets - k * 37), state: "ok", latest: k === 0});
    }
    this.lastAttempt = this.snapshots[0] ? Date.parse(this.snapshots[0].at) : null;
  }

  next() {
    const s = this.m.settings.backup.schedule;
    const now = this.m.now();
    if (s.mode === "off") return null;
    if (s.mode === "interval") return ts((this.lastAttempt ?? now) + s.interval_minutes * 60000);
    const [h, mi] = s.at.split(":").map(Number);
    const d = new Date(now);
    let t = Date.UTC(d.getUTCFullYear(), d.getUTCMonth(), d.getUTCDate(), h, mi);
    if (t <= now) t += 86400000;
    return ts(t);
  }

  body() {
    const root = this.m.storage.roots.backup;
    return {
      state: this.state, error: this.error, root: {role: "backup", path: root.path, state: root.state},
      schedule: {...this.m.settings.backup.schedule}, retention: {...this.m.settings.backup.retention},
      last: this.snapshots[0] ? {...this.snapshots[0]} : null,
      last_attempt_at: this.lastAttempt ? ts(this.lastAttempt) : null,
      next_at: this.next(),
      snapshots: this.snapshots.map((s) => ({...s})),
    };
  }

  event() {
    this.m.bus.emit("backup", {state: this.state, last: this.snapshots[0] ? {...this.snapshots[0]} : null, next_at: this.next(), error: this.error});
  }

  run(body, {auto = false} = {}) {
    for (const k of Object.keys(body)) throw badRequest(k, `unknown field "${k}"`);
    if (auto && this.m.jobs.running("backup")) return null;
    const job = this.m.jobs.start("backup", {total: 3, unit: "steps", run: async (ctx) => {
      this.state = "running";
      this.error = null;
      this.event();
      try {
        ctx.progress(0, 3, "snapshot");
        await ctx.sleep(300);
        ctx.progress(1, 3, "gzip");
        await ctx.sleep(300);
        ctx.progress(2, 3, "upload");
        await ctx.sleep(300);
        const now = this.m.now();
        this.lastAttempt = now;
        const name = snapName(now);
        let live = 0;
        for (const i of this.m.lib.live()) { void i; live++; }
        const online = this.m.storage.online("backup");
        const snap = {name, at: ts(now), size: 48200100 + live * 13, sha256: shaFor(name), schema: 1, assets: live,
          state: online ? "ok" : "local", latest: online};
        if (online) for (const s of this.snapshots) s.latest = false;
        this.snapshots.unshift(snap);
        if (!online) {
          this.state = "failed";
          this.error = {error: "root_offline", message: "the backup root is offline; the snapshot is staged locally"};
          throw ctx.fail("root_offline", this.error.message, {snapshot: {...snap}, pruned: []});
        }
        for (const s of this.snapshots) if (s.state === "local") s.state = "ok";
        const keep = this.m.settings.backup.retention.daily;
        const pruned = this.snapshots.slice(keep).filter((s) => s.state === "ok").map((s) => s.name);
        this.snapshots = this.snapshots.filter((s) => !pruned.includes(s.name));
        this.state = "idle";
        ctx.progress(3, 3, "");
        return {snapshot: {...snap}, pruned};
      } finally {
        if (this.state === "running") this.state = "idle";
        this.event();
      }
    }});
    return {job_id: job.id};
  }

  // The snapshots as found on a backup root (GET /api/backup/snapshots), with the root's marker.
  listRoot(query) {
    for (const [k] of query) if (k !== "root") throw badRequest(k, `unknown query parameter "${k}"`);
    const given = query.find(([k]) => k === "root")?.[1];
    return this.inspect(given, "root");
  }

  inspect(given, param) {
    const m = this.m;
    let root = given;
    if (root === undefined || root === null) {
      if (!m.libraryId) throw badRequest(param, `${param} is required when there is no library`);
      root = m.storage.roots.backup.path;
      if (!m.storage.online("backup")) throw fail(503, "root_offline", "the backup root is not online", {root: "backup"});
    } else if (typeof root !== "string" || !isCleanAbs(root)) {
      throw badRequest(param, `${param} must be an absolute, clean path`);
    }
    if (!m.fs.stat(root)) throw fail(404, "fs_not_found", `${root} does not exist`);
    const marker = m.storage.markers.get(root);
    if (!marker) throw fail(409, "marker_missing", `${root} has no OKPhotos marker`, {roles: ["backup"]});
    if (marker.role !== "backup" || (m.libraryId && marker.library_id !== m.libraryId)) {
      throw fail(409, "root_foreign", `${root} is not a backup root of this library`, {roles: ["backup"]});
    }
    const ours = m.libraryId && root === m.storage.roots.backup.path;
    const list = ours ? this.snapshots.filter((s) => s.state !== "local") : (this.onRoot.get(root) || []);
    const snapshots = list.map((s) => ({...s, state: m.libraryId ? (s.state === "missing" ? "missing" : "ok") : "unverified"}));
    return {root, library_id: marker.library_id, snapshots, marker};
  }

  restore(body) {
    for (const k of Object.keys(body)) if (!["root", "snapshot", "replace"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (body.replace !== undefined && typeof body.replace !== "boolean") throw badRequest("replace", "replace must be true or false");
    if (body.snapshot !== undefined && body.snapshot !== null && typeof body.snapshot !== "string") throw badRequest("snapshot", "snapshot must be a name or null");
    const m = this.m;
    if (m.libraryId && body.replace !== true) throw fail(409, "library_exists", "a library exists; send replace: true to replace its catalog");
    const info = this.inspect(body.root, "root");
    const usable = info.snapshots.filter((s) => s.state !== "missing");
    const snap = body.snapshot ? info.snapshots.find((s) => s.name === body.snapshot) : usable[0];
    if (!snap) throw fail(404, "snapshot_not_found", body.snapshot ? `no snapshot ${body.snapshot}` : "the backup root holds no usable snapshot");
    if (snap.state === "missing") throw fail(404, "snapshot_not_found", `${snap.name} is recorded but not on the root`);
    const job = m.jobs.start("restore", {total: 3, unit: "steps", run: async (ctx) => {
      m.restoring = true;
      try {
        ctx.progress(0, 3, "fetch");
        await ctx.sleep(300);
        ctx.progress(1, 3, "verify");
        await ctx.sleep(300);
        ctx.progress(2, 3, "install");
        await ctx.sleep(200);
        m.installRestored(info.library_id, snap);
        ctx.progress(3, 3, "");
      } finally {
        m.restoring = false;
      }
      m.bus.emit("assets", {reason: "restore", ids: null, folder_ids: []});
      m.bus.emit("folders", {reason: "restore"});
      m.bus.emit("settings", {});
      for (const role of ["working", "picked", "backup"]) {
        const r = m.storage.roots[role];
        m.bus.emit("root", {role, path: r.path, state: r.state, since: r.since, error: r.error});
      }
      let verifyJob = null;
      if (m.storage.online("working") && m.storage.online("picked")) verifyJob = m.storage.verify({depth: "quick"}).job_id;
      let assets = 0;
      for (const i of m.lib.live()) { void i; assets++; }
      return {snapshot: {...snap, state: "ok"}, library_id: m.libraryId, assets, verify_job_id: verifyJob};
    }});
    return {job_id: job.id};
  }
}
export {SCHEMA};
