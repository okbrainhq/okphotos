// modules/import/data.js - the Import module's data access: the paged items of a scan
// (GET /api/import/scan/{id}/items, keyset pages of up to 1000, API.md 1.7 and 7) and the
// session kept in localStorage so a reload re-attaches to the scan or import it left.

export const PAGE = 1000;
const SESSION_KEY = "okphotos.import.session";

// Items of one scan, in `rel` order. While the scan runs, follow() fetches what was added since
// the last call (the scan only appends, in rel order); when it is done, load() fetches the whole
// list again and swaps it in at once, so the result shown is exactly the final one.
export class ScanItems {
  constructor(api, {onChange = null} = {}) {
    this.api = api;
    this.onChange = onChange;
    this.reset(null);
  }

  reset(scanId) {
    this.ctl?.abort();
    this.ctl = null;
    this.scanId = scanId;
    this.items = [];
    this.cursor = null;
    this.complete = false;
    this.loading = null;
    this.error = null;
    this.seen = null;
    this.gen = (this.gen || 0) + 1;
  }

  async page(scanId, after, signal) {
    const q = this.api.query({limit: PAGE, after});
    return this.api.get(`/api/import/scan/${encodeURIComponent(scanId)}/items${q}`, {signal, quiet: true});
  }

  // Fetches what was added since the last call (scan still running). A cursor exists only
  // between full pages, so the last, partial page is fetched again next time from the cursor
  // before it; items already held are recognised by their `index` and skipped.
  follow() {
    if (this.loading || !this.scanId) return this.loading;
    const gen = this.gen;
    this.ctl = new AbortController();
    const signal = this.ctl.signal;
    this.seen ||= new Set();
    this.loading = (async () => {
      try {
        for (;;) {
          const r = await this.page(this.scanId, this.cursor, signal);
          if (gen !== this.gen) return;
          const fresh = r.items.filter((it) => !this.seen.has(it.index));
          for (const it of fresh) this.seen.add(it.index);
          if (fresh.length) { this.items.push(...fresh); this.onChange?.("append"); }
          if (!r.next) break;
          this.cursor = r.next;
        }
      } catch (err) {
        if (err?.name !== "AbortError" && gen === this.gen) this.error = err;
      } finally {
        if (gen === this.gen) this.loading = null;
      }
    })();
    return this.loading;
  }

  // Fetches the whole list (scan done) and replaces the items once complete.
  load() {
    this.ctl?.abort();
    const gen = ++this.gen;
    const scanId = this.scanId;
    this.ctl = new AbortController();
    const signal = this.ctl.signal;
    this.complete = false;
    this.loading = (async () => {
      const all = [];
      let after = null;
      try {
        for (;;) {
          const r = await this.page(scanId, after, signal);
          if (gen !== this.gen) return;
          all.push(...r.items);
          // Show the first pages at once when nothing is shown yet.
          if (!this.items.length || all.length > this.items.length) { this.items = all.slice(); this.onChange?.("load"); }
          if (!r.next) break;
          after = r.next;
        }
        this.items = all;
        this.complete = true;
        this.onChange?.("complete");
      } catch (err) {
        if (err?.name !== "AbortError" && gen === this.gen) { this.error = err; this.onChange?.("error"); }
      } finally {
        if (gen === this.gen) this.loading = null;
      }
    })();
    return this.loading;
  }

  dispose() { this.ctl?.abort(); this.gen++; }
}

// ---- session -------------------------------------------------------------------------------------

// {source, dest, scanId, scanJob, importJob, importId, inPlaceJob, inPlaceFolder, exclude, at, owner}
//
// `owner` names the backend and library the session was made against ("real:<library_id>",
// "mock:<library_id>"). A session of another owner (the mock's, a library since restored or
// replaced, another daemon's STATE on the same origin) names scans, jobs and paths this server
// does not know: it is dropped rather than replayed against the wrong server.
export function loadSession(owner = null) {
  try {
    const s = JSON.parse(localStorage.getItem(SESSION_KEY) || "null");
    if (!s || typeof s !== "object") return null;
    if (owner != null && s.owner !== owner) {
      localStorage.removeItem(SESSION_KEY);
      return null;
    }
    return s;
  } catch { return null; }
}

export function saveSession(s, owner = null) {
  try {
    if (s) localStorage.setItem(SESSION_KEY, JSON.stringify({...s, owner: owner ?? s.owner ?? null, at: new Date().toISOString()}));
    else localStorage.removeItem(SESSION_KEY);
  } catch { /* private mode or full: the session is a convenience */ }
}

// The owner string of the session for a backend mode and a GET /api/status body.
export const sessionOwner = (mode, status) => `${mode}:${status?.library?.library_id || "-"}`;
