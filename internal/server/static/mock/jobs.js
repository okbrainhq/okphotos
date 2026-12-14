// mock/jobs.js - the mock's event bus (docs/API.md 2, SSE) and job engine (2.3).
import {fail, ts} from "./util.js";

// Event bus: every emitted event gets an id that increases for the lifetime of the mock.
export class Bus {
  constructor() {
    this.lastId = 0;
    this.subs = new Set();
  }
  nextId() { return ++this.lastId; }
  emit(type, data) {
    const id = this.nextId();
    for (const fn of [...this.subs]) {
      try { fn(type, data, id); } catch (err) { console.error("mock event listener failed", err); }
    }
  }
  subscribe(fn) {
    this.subs.add(fn);
    return () => this.subs.delete(fn);
  }
}

export const JOB_KINDS = ["import_scan", "import", "import_in_place", "storage_apply", "storage_verify",
  "storage_probe", "previews_build", "trash_empty", "backup", "restore", "export", "catalog_rebuild"];
const EXCLUSIVE = new Set(["storage_apply", "storage_verify", "previews_build", "backup", "restore", "import", "import_in_place", "trash_empty",
  "catalog_rebuild"]);
const TERMINAL = new Set(["done", "failed", "cancelled"]);

class Cancelled extends Error {
  constructor() { super("cancelled"); this.cancelled = true; }
}

// Jobs. A job runs an async function `run(ctx)`; ctx offers progress, logs and a cancellable,
// speed-scaled sleep. run returns the job result; throwing an HttpError fails the job with its
// code; a cancel request makes ctx.sleep and ctx.check throw, and the job ends "cancelled" with
// ctx.partial as its (partial) result.
export class Jobs {
  constructor(bus, {speed = 1, now = () => Date.now()} = {}) {
    this.bus = bus;
    this.speed = speed;
    this.now = now;
    this.seq = 0;
    this.jobs = new Map(); // id -> record, insertion order = creation order
    this.timers = new Set();
  }

  wait(ms) {
    return new Promise((resolve) => {
      const t = setTimeout(() => { this.timers.delete(t); resolve(); }, Math.max(0, ms / this.speed));
      this.timers.add(t);
    });
  }

  running(kind) {
    for (const j of this.jobs.values()) if (j.job.kind === kind && !TERMINAL.has(j.job.state)) return j;
    return null;
  }

  // Starts a job and returns its public object. Throws 409 job_running for a busy exclusive kind.
  start(kind, {total = 0, unit = "steps", message = "", refs = {}, run}) {
    if (EXCLUSIVE.has(kind)) {
      const busy = this.running(kind);
      if (busy) throw fail(409, "job_running", `a ${kind} job is already running`, {job_id: busy.job.id});
    }
    const id = `j_${String(++this.seq).padStart(5, "0")}`;
    const job = {
      id, kind, state: "queued",
      progress: {done: 0, total, unit, message},
      created_at: ts(this.now()), started_at: null, finished_at: null, error: null, result: null,
      refs: {...refs},
    };
    const rec = {job, log: [], cancel: false, lastSent: 0, pendingSend: null};
    this.jobs.set(id, rec);
    this.prune();
    this.send(rec, true);
    const ctx = this.context(rec);
    Promise.resolve().then(async () => {
      await this.wait(10);
      if (rec.cancel) return this.finish(rec, "cancelled", null, ctx.partial);
      job.state = "running";
      job.started_at = ts(this.now());
      ctx.log("info", `${kind} started`);
      this.send(rec, true);
      try {
        const result = await run(ctx);
        ctx.log("info", `${kind} finished`);
        this.finish(rec, "done", null, result ?? {});
      } catch (err) {
        if (err?.cancelled || rec.cancel) {
          ctx.log("warn", "cancelled");
          this.finish(rec, "cancelled", null, ctx.partial);
        } else if (err?.failJob) {
          ctx.log("error", err.message);
          this.finish(rec, "failed", {error: err.code, message: err.message}, err.partial ?? ctx.partial);
        } else {
          console.error("mock job failed", err);
          ctx.log("error", String(err?.message || err));
          this.finish(rec, "failed", {error: err?.code || "internal_error", message: String(err?.message || err)}, ctx.partial);
        }
      }
    });
    return this.copy(job);
  }

  context(rec) {
    const jobs = this;
    const ctx = {
      job: rec.job,
      partial: null,
      get cancelled() { return rec.cancel; },
      check() { if (rec.cancel) throw new Cancelled(); },
      async sleep(ms) { ctx.check(); await jobs.wait(ms); ctx.check(); },
      progress(done, total, message) {
        const p = rec.job.progress;
        if (done !== undefined) p.done = done;
        if (total !== undefined) p.total = total;
        if (message !== undefined) p.message = message;
        jobs.send(rec, false);
      },
      log(level, msg) { rec.log.push({t: ts(jobs.now()), level, msg}); },
      // Fail the job with an error code (and optionally a partial result).
      fail(code, message, partial) {
        const e = new Error(message);
        e.failJob = true; e.code = code; e.partial = partial;
        return e;
      },
    };
    return ctx;
  }

  finish(rec, state, error, result) {
    const job = rec.job;
    if (TERMINAL.has(job.state)) return;
    job.state = state;
    job.error = error;
    job.result = result ?? null;
    if (state === "done" && job.progress.total && job.progress.done < job.progress.total) job.progress.done = job.progress.total;
    job.finished_at = ts(this.now());
    if (!job.started_at) job.started_at = job.finished_at;
    this.send(rec, true);
    rec.onFinish?.(job);
  }

  // job events: at most 4 per second per job; state changes and the terminal state always go out.
  send(rec, force) {
    const now = Date.now();
    if (force || now - rec.lastSent >= 250) {
      if (rec.pendingSend) { clearTimeout(rec.pendingSend); this.timers.delete(rec.pendingSend); rec.pendingSend = null; }
      rec.lastSent = now;
      this.bus.emit("job", {job: this.copy(rec.job)});
      return;
    }
    if (!rec.pendingSend) {
      rec.pendingSend = setTimeout(() => {
        this.timers.delete(rec.pendingSend);
        rec.pendingSend = null;
        rec.lastSent = Date.now();
        this.bus.emit("job", {job: this.copy(rec.job)});
      }, 250 - (now - rec.lastSent));
      this.timers.add(rec.pendingSend);
    }
  }

  copy(job) { return JSON.parse(JSON.stringify(job)); }

  prune() {
    while (this.jobs.size > 500) {
      for (const [id, rec] of this.jobs) {
        if (TERMINAL.has(rec.job.state)) { this.jobs.delete(id); break; }
      }
      break;
    }
  }

  get(id) {
    const rec = this.jobs.get(id);
    if (!rec) throw fail(404, "job_not_found", `no job ${id}`);
    return rec;
  }

  list({states, kinds, limit}) {
    const out = [];
    const all = [...this.jobs.values()].reverse();
    for (const rec of all) {
      if (states && !states.includes(rec.job.state)) continue;
      if (kinds && !kinds.includes(rec.job.kind)) continue;
      out.push(this.copy(rec.job));
      if (out.length >= limit) break;
    }
    return out;
  }

  active() {
    return [...this.jobs.values()].filter((r) => !TERMINAL.has(r.job.state)).map((r) => this.copy(r.job));
  }

  cancel(id) {
    const rec = this.get(id);
    if (TERMINAL.has(rec.job.state)) throw fail(409, "job_finished", `job ${id} already ended`);
    rec.cancel = true;
    rec.log.push({t: ts(this.now()), level: "info", msg: "cancel requested"});
    return this.copy(rec.job);
  }

  dispose() {
    for (const t of this.timers) clearTimeout(t);
    this.timers.clear();
  }
}
export {TERMINAL};
