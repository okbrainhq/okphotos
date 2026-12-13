// modules/library/data.js - the Library's view of the catalog: the ordered id list of the current
// query (GET /api/assets/ids, API.md 4.3) and a bounded cache of asset summaries filled on demand
// with POST /api/assets/batch for the cells in view, nearest first. Optimistic marks are kept as
// overrides on top of fetched summaries until the marks request that made them has answered.

const BATCH = 200;        // ids per batch request
const CONCURRENT = 2;     // batch requests in flight
const CACHE_MAX = 30000;  // summaries kept; the oldest are dropped beyond this

export class AssetSource {
  constructor(api, {onItems = null} = {}) {
    this.api = api;
    this.onItems = onItems;   // (Set of ids whose summary changed) => void
    this.ids = [];
    this.pos = null;          // Map id → index, built lazily
    this.matched = 0;
    this.total = 0;
    this.query = null;        // the canonical query the server echoed
    this.cache = new Map();   // id → {a, epoch}
    this.epoch = 0;           // bumping it makes every cached summary stale (still shown)
    this.stale = new Set();
    this.inflight = new Set();
    this.superseded = new Set();
    this.batches = new AbortController();
    this.wanted = [];
    this.running = 0;
    this.overrides = new Map(); // id → {fields, count}
    this.idsCtl = null;
    this.disposed = false;
    this.stats = {batches: 0, fetched: 0};
  }

  get count() { return this.ids.length; }
  indexOf(id) {
    if (!this.pos) {
      this.pos = new Map();
      for (let i = 0; i < this.ids.length; i++) this.pos.set(this.ids[i], i);
    }
    const i = this.pos.get(id);
    return i === undefined ? -1 : i;
  }
  has(id) { return this.indexOf(id) >= 0; }

  // Fetches the id list for `query` ("?folder=…"); a newer call aborts an older one. The list
  // is installed by commit(), so the caller can note where it is in the old list first.
  async fetchIds(query, {quiet = false} = {}) {
    this.idsCtl?.abort();
    const ctl = new AbortController();
    this.idsCtl = ctl;
    const r = await this.api.get(`/api/assets/ids${query}`, {signal: ctl.signal, quiet});
    if (ctl.signal.aborted) throw Object.assign(new Error("aborted"), {name: "AbortError"});
    this.idsCtl = null;
    return r;
  }
  async loadIds(query, opts) { return this.commit(await this.fetchIds(query, opts)); }
  commit(r) {
    this.ids = r.ids;
    this.pos = null;
    this.matched = r.matched;
    this.total = r.total;
    this.query = r.query;
    this.truncated = !!r.truncated;
    return r;
  }

  get(id) { return this.cache.get(id)?.a || null; }
  fresh(id) {
    const e = this.cache.get(id);
    return !!e && e.epoch === this.epoch && !this.stale.has(id);
  }

  // Ask for the summaries of `primary` (in view) and then `secondary` (nearby) ids.
  want(primary, secondary = []) {
    const out = [];
    const seen = new Set();
    for (const list of [primary, secondary]) {
      for (const id of list) {
        if (seen.has(id) || this.inflight.has(id) || this.fresh(id)) continue;
        seen.add(id);
        out.push(id);
        if (out.length >= 1200) break;
      }
    }
    this.wanted = out;
    this.pump();
  }

  pump() {
    while (this.running < CONCURRENT && this.wanted.length && !this.disposed) {
      const chunk = [];
      while (chunk.length < BATCH && this.wanted.length) {
        const id = this.wanted.shift();
        if (!this.inflight.has(id) && !this.fresh(id)) chunk.push(id);
      }
      if (!chunk.length) break;
      this.fetchBatch(chunk);
    }
  }

  async fetchBatch(ids) {
    this.running++;
    for (const id of ids) this.inflight.add(id);
    const epoch = this.epoch;
    const changed = new Set();
    try {
      const r = await this.api.post("/api/assets/batch", {ids}, {quiet: true, signal: this.batches.signal});
      if (this.disposed) return;
      // An SSE invalidation can race this response (even while a cell has no
      // cached summary yet). Discard and requeue just those summaries.
      const stale = (id) => epoch !== this.epoch || this.superseded.has(id);
      this.wanted.push(...ids.filter(stale));
      this.stats.batches++;
      const got = new Set();
      for (const a of r.items) {
        got.add(a.id);
        if (stale(a.id)) continue;
        this.put(a, epoch);
        changed.add(a.id);
      }
      this.stats.fetched += r.items.length;
      // Unknown ids (removed meanwhile): keep a tombstone so they are not asked for again.
      for (const id of ids) if (!got.has(id) && !stale(id)) { this.stale.delete(id); this.cache.set(id, {a: null, epoch}); changed.add(id); }
    } catch (err) {
      if (err?.name !== "AbortError" && !this.disposed) console.warn("library: batch failed", err?.message || err);
    } finally {
      for (const id of ids) { this.inflight.delete(id); this.superseded.delete(id); }
      this.running--;
    }
    if (this.disposed) return;
    if (changed.size) this.onItems?.(changed);
    this.pump();
  }

  put(a, epoch = this.epoch) {
    const o = this.overrides.get(a.id);
    const merged = o ? {...a, ...o.fields} : a;
    this.cache.delete(a.id);
    this.cache.set(a.id, {a: merged, epoch});
    this.stale.delete(a.id);
    if (this.cache.size > CACHE_MAX) {
      let drop = this.cache.size - Math.floor(CACHE_MAX * 0.85);
      for (const id of this.cache.keys()) { if (drop-- <= 0) break; this.cache.delete(id); }
    }
  }

  // Optimistic change (marks): applied at once and kept over refetches until settled.
  override(id, fields) {
    const o = this.overrides.get(id) || {fields: {}, count: 0};
    o.fields = {...o.fields, ...fields};
    o.count++;
    this.overrides.set(id, o);
    const e = this.cache.get(id);
    if (e?.a) this.cache.set(id, {a: {...e.a, ...fields}, epoch: e.epoch});
  }
  // The request behind one override answered. `fields` are the server's values (or the
  // pre-request values on failure); they win once no newer request for the id is pending.
  settle(id, fields) {
    if (this.inflight.has(id)) this.superseded.add(id);
    const o = this.overrides.get(id);
    if (o) {
      o.count--;
      if (o.count <= 0) this.overrides.delete(id);
    }
    if (this.overrides.has(id) || !fields) return;
    const e = this.cache.get(id);
    if (e?.a) this.cache.set(id, {a: {...e.a, ...fields}, epoch: e.epoch});
  }

  invalidate(ids) {
    for (const id of ids) {
      if (this.cache.has(id)) this.stale.add(id);
      if (this.inflight.has(id)) this.superseded.add(id);
    }
  }
  invalidateAll() { this.epoch++; this.stale.clear(); }

  dispose() {
    this.disposed = true;
    this.batches.abort();
    this.idsCtl?.abort();
  }
}
