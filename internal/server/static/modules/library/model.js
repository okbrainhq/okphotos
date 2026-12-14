// modules/library/model.js - the pure logic of the Library module (no DOM; unit-tested under Node
// in tests/ui/library.test.mjs):
//
//   - the Library state (view, source, filter, sort, filters on/off, lock, active photo) and its
//     round trip through the route (#library/<view>?<params>), with the filter parameters named
//     exactly as in docs/API.md section 3 so the URL reads like the API query;
//   - the API query of a state (scope + filter, or scope only while filters are switched off);
//   - parsing a saved filter's query string, and comparing two queries;
//   - the optimistic prediction of a marks write (API.md 4.5, rules R1-R4) and the badges it
//     shows; the server's answer always replaces the prediction;
//   - the selection model (click, Mod-click, Shift-click, select all) and the undo history;
//   - the grid geometry used by the virtualised grid.

export const VIEWS = ["grid", "loupe", "compare", "survey"];
export const SORT_KEYS = ["captured_at", "name", "rating", "imported_at"];
export const DEFAULT_SORT = "captured_at:asc";
export const FLAGS = ["pick", "none", "reject"];
export const LABELS = ["red", "yellow", "green", "blue", "purple", "none"];
export const KINDS = ["raw", "jpeg", "video", "other"];
export const TIERS = ["working", "picked", "inbox"];
export const LABEL_KEYS = {6: "red", 7: "yellow", 8: "green", 9: "blue"};
export const RATING_OPS = ["ge", "eq", "le"];

// List parameters of the filter (API.md 3.1) and their allowed values (null: free strings, "id": ids).
const LISTS = {flag: FLAGS, label: LABELS, kind: KINDS, tier: TIERS, camera: null, lens: null, keyword: "id"};
const LIST_NAMES = Object.keys(LISTS);
const BOOLS = ["edited", "pending"];
const ESCAPED = new Set(["camera", "lens"]);

export function emptyFilter() {
  return {q: "", rating: null, flag: [], label: [], kind: [], edited: null, tier: [], pending: null,
    camera: [], lens: [], keyword: [], from: null, to: null, iso: null};
}

export function defaultState() {
  return {view: "grid", folder: null, recursive: true, collection: null, quick: false, filter: emptyFilter(), sort: DEFAULT_SORT, off: false, lock: false, id: null};
}

export function cloneState(s) {
  const f = s.filter;
  return {...s, filter: {...f, flag: [...f.flag], label: [...f.label], kind: [...f.kind], tier: [...f.tier],
    camera: [...f.camera], lens: [...f.lens], keyword: [...f.keyword], rating: f.rating ? {...f.rating} : null}};
}

// ---- small parsers -----------------------------------------------------------------------------

// "a,b\,c" → ["a", "b,c"] when `escaped` (camera, lens: API.md 3.1), else a plain comma split.
export function splitList(raw, escaped = false) {
  if (!escaped) return String(raw).split(",");
  const out = [];
  let cur = "";
  const s = String(raw);
  for (let i = 0; i < s.length; i++) {
    const c = s[i];
    if (c === "\\" && (s[i + 1] === "," || s[i + 1] === "\\")) { cur += s[++i]; continue; }
    if (c === ",") { out.push(cur); cur = ""; continue; }
    cur += c;
  }
  out.push(cur);
  return out;
}
export const escapeItem = (v) => String(v).replace(/\\/g, "\\\\").replace(/,/g, "\\,");
export function joinList(values, escaped = false) {
  return values.map((v) => (escaped ? escapeItem(v) : String(v))).join(",");
}

export function parseRating(raw) {
  const m = /^(eq|ge|le):([0-5])$/.exec(String(raw || ""));
  return m ? {op: m[1], n: Number(m[2])} : null;
}
export const ratingString = (r) => (r ? `${r.op}:${r.n}` : null);

const isDay = (s) => {
  const m = /^(\d{4})-(\d{2})-(\d{2})$/.exec(String(s || ""));
  if (!m) return false;
  const d = new Date(Date.UTC(+m[1], +m[2] - 1, +m[3]));
  return d.getUTCFullYear() === +m[1] && d.getUTCMonth() === +m[2] - 1 && d.getUTCDate() === +m[3];
};
const isRange = (s) => /^(\d+)?\.\.(\d+)?$/.test(s) ? s !== ".." : /^\d+$/.test(s);

// A range string "lo..hi" / "lo.." / "..hi" / "n" → {lo, hi} (null ends are open).
export function parseRange(s) {
  if (!s || !isRange(s)) return null;
  if (!s.includes("..")) return {lo: Number(s), hi: Number(s)};
  const [a, b] = s.split("..");
  return {lo: a ? Number(a) : null, hi: b ? Number(b) : null};
}
export function rangeString({lo, hi}) {
  if (lo == null && hi == null) return null;
  if (lo != null && lo === hi) return String(lo);
  return `${lo ?? ""}..${hi ?? ""}`;
}

function uniqueIn(values, allowed) {
  const out = [];
  for (const v of values) {
    if (allowed === "id") { if (/^\d+$/.test(v) && !out.includes(Number(v))) out.push(Number(v)); continue; }
    if (allowed && !allowed.includes(v)) continue;
    if (!out.includes(v)) out.push(v);
  }
  if (allowed === "id") out.sort((a, b) => a - b);
  else if (allowed) out.sort((a, b) => allowed.indexOf(a) - allowed.indexOf(b));
  return out;
}

// ---- state <-> route ---------------------------------------------------------------------------

// Reads the source, filter and sort parameters of a URLSearchParams (a route or a saved filter's
// query string) into `state` (mutated and returned). Invalid values are dropped, never thrown.
export function readFilterParams(params, state = defaultState()) {
  const get = (k) => params.get(k);
  const all = (k) => params.getAll(k).flatMap((v) => splitList(v, ESCAPED.has(k)));
  if (/^\d+$/.test(get("folder") || "")) state.folder = Number(get("folder"));
  state.recursive = state.folder == null ? true : get("recursive") !== "0";
  // A single collection is the source (left panel); several stay a filter-like OR list.
  const cols = uniqueIn(all("collection"), "id");
  state.collection = cols.length ? cols[0] : null;
  const f = state.filter;
  f.q = (get("q") || "").trim().slice(0, 200);
  f.rating = parseRating(get("rating"));
  for (const name of LIST_NAMES) f[name] = uniqueIn(all(name), LISTS[name]);
  for (const name of BOOLS) f[name] = get(name) === "1" || get(name) === "0" ? get(name) : null;
  f.from = isDay(get("from")) ? get("from") : null;
  f.to = isDay(get("to")) ? get("to") : null;
  if (f.from && f.to && f.from > f.to) f.to = null;
  f.iso = parseRange(get("iso")) ? get("iso") : null;
  const sort = /^([a-z_]+)(?::(asc|desc))?$/.exec(get("sort") || "");
  state.sort = sort && SORT_KEYS.includes(sort[1]) ? `${sort[1]}:${sort[2] || "asc"}` : DEFAULT_SORT;
  return state;
}

// route: {path, params: URLSearchParams} as the shell gives it.
export function stateFromRoute(route) {
  const s = defaultState();
  const view = String(route?.path || "").split("/")[0];
  s.view = VIEWS.includes(view) ? view : "grid";
  const p = route?.params instanceof URLSearchParams ? route.params : new URLSearchParams(route?.params || "");
  readFilterParams(p, s);
  s.quick = p.get("quick") === "1";
  if (s.quick) { s.folder = null; s.collection = null; s.recursive = true; }
  s.off = p.get("filters") === "off";
  s.lock = p.get("lock") === "1";
  s.id = /^\d+$/.test(p.get("id") || "") ? Number(p.get("id")) : null;
  return s;
}

// Ordered [name, value] pairs of the API query (scope, filter, sort) for `state`. While filters
// are off only the source and the sort apply (Mod+L). Values are unencoded.
export function apiPairs(state, {filters = !state.off, sort = true} = {}) {
  const out = [];
  if (state.folder != null) {
    out.push(["folder", String(state.folder)]);
    if (state.recursive) out.push(["recursive", "1"]);
  }
  const f = state.filter;
  // stacks=collapse hides a pair's JPEG; a kind filter without raw (or Quick Collection) must see it (API.md 13.4).
  if (state.quick || (filters && f.kind.length && !f.kind.includes("raw"))) out.push(["stacks", "expand"]);
  if (filters && f.rating) out.push(["rating", ratingString(f.rating)]);
  if (filters && f.flag.length) out.push(["flag", joinList(f.flag)]);
  if (filters && f.label.length) out.push(["label", joinList(f.label)]);
  if (filters && f.tier.length) out.push(["tier", joinList(f.tier)]);
  if (filters && f.pending) out.push(["pending", f.pending]);
  if (filters && f.camera.length) out.push(["camera", joinList(f.camera, true)]);
  if (filters && f.lens.length) out.push(["lens", joinList(f.lens, true)]);
  if (filters && f.kind.length) out.push(["kind", joinList(f.kind)]);
  if (filters && f.edited) out.push(["edited", f.edited]);
  if (filters && f.from) out.push(["from", f.from]);
  if (filters && f.to) out.push(["to", f.to]);
  if (filters && f.iso) out.push(["iso", f.iso]);
  if (filters && f.keyword.length) out.push(["keyword", joinList(f.keyword)]);
  if (state.collection != null) out.push(["collection", String(state.collection)]);
  if (filters && f.q) out.push(["q", f.q]);
  if (sort && state.sort !== DEFAULT_SORT) out.push(["sort", state.sort]);
  return out;
}

// Encodes pairs as a query string; ",", ":" and "." stay readable.
export function encodePairs(pairs) {
  return pairs.map(([k, v]) => `${k}=${encodeURIComponent(v).replace(/%2C/gi, ",").replace(/%3A/gi, ":").replace(/%20/g, "+")}`).join("&");
}

export const apiQuery = (state, opts) => {
  const s = encodePairs(apiPairs(state, opts));
  return s ? `?${s}` : "";
};

// Use the live focus, not a debounced URL, selection anchor or first visible cell.
// A bounded selection becomes the Sync strip; otherwise keep the effective catalog order.
export function developHash(state, selection, source) {
  const id = selection.active;
  if (id == null) return null;
  if (state.quick) {
    const pairs = [["id", String(id)]];
    const ids = selection.size > 1 && selection.size <= 5000 && selection.has(id)
      ? [...selection.ids].sort((a, b) => source.indexOf(a) - source.indexOf(b))
      : source.count > 0 && source.count <= 5000 ? [...source.ids] : [id];
    pairs.push(["ids", ids.join(",")]);
    return "#develop?" + encodePairs(pairs);
  }
  const pairs = [["id", String(id)], ...apiPairs(state)];
  if (selection.size > 1 && selection.size <= 5000 && selection.has(id)) {
    const ids = [...selection.ids].sort((a, b) => source.indexOf(a) - source.indexOf(b));
    pairs.push(["ids", ids.join(",")]);
  } else if (pairs.length === 1) {
    // Distinguish All Photos from a standalone #develop?id=... (folder fallback).
    pairs.push(["sort", state.sort]);
  }
  return "#develop?" + encodePairs(pairs);
}

// Only re-query membership/order when a summary change could affect it.
export function needsListRefresh(state, reason) {
  const f = state.filter;
  if (reason === "thumbs") return false;
  if (reason === "edit") return !state.off && !!(f.edited || f.pending);
  if (reason === "storage") return !state.off && !!(f.tier.length || f.pending);
  if (reason !== "marks") return true;
  return state.sort.startsWith("rating:") || (!state.off && !!(f.rating || f.flag.length || f.label.length || f.pending || f.tier.length));
}

// The route hash of a state: the filter parameters even while they are switched off (so turning
// them back on restores them), plus the UI-only `filters=off`, `lock=1` and `id`.
export function routeHash(state) {
  const pairs = apiPairs(state, {filters: true}).filter(([k]) => k !== "stacks");
  if (state.quick) pairs.unshift(["quick", "1"]);
  if (state.folder != null && !state.recursive) pairs.splice(1, 0, ["recursive", "0"]);
  if (state.off) pairs.push(["filters", "off"]);
  if (state.lock) pairs.push(["lock", "1"]);
  if (state.id != null) pairs.push(["id", String(state.id)]);
  const qs = encodePairs(pairs);
  return `#library/${state.view}${qs ? `?${qs}` : ""}`;
}

// The query string stored in a saved filter: filter and sort, plus the source when asked.
export function savedQuery(state, {withSource = false} = {}) {
  const s = withSource ? {...state, quick: false} : {...state, folder: null, collection: null, quick: false};
  return encodePairs(apiPairs({...s, off: false}));
}

// A saved filter's query string → the state it selects (source "all" unless it names one).
export function stateFromQuery(query, base = defaultState()) {
  const s = cloneState(base);
  s.folder = null;
  s.collection = null;
  s.quick = false;
  s.recursive = true;
  s.filter = emptyFilter();
  return readFilterParams(new URLSearchParams(String(query || "").replace(/^\?/, "")), s);
}

// A stable string for "do these two select the same thing": parse, then re-encode.
export function normalQuery(stateOrQuery) {
  const s = typeof stateOrQuery === "string" ? stateFromQuery(stateOrQuery) : stateOrQuery;
  const byte = (a, b) => (a < b ? -1 : a > b ? 1 : 0);
  const filter = {...s.filter, camera: [...s.filter.camera].sort(byte), lens: [...s.filter.lens].sort(byte)};
  return encodePairs(apiPairs({...s, filter, off: false}));
}

export function filterActive(f) {
  return !!(f.q || f.rating || f.edited || f.pending || f.from || f.to || f.iso ||
    LIST_NAMES.some((n) => f[n].length));
}

// How many separate conditions are set (the filter button's count).
export function filterCount(f) {
  let n = 0;
  if (f.q) n++;
  if (f.rating) n++;
  if (f.edited) n++;
  if (f.pending) n++;
  if (f.from || f.to) n++;
  if (f.iso) n++;
  for (const name of LIST_NAMES) if (f[name].length) n++;
  return n;
}

// A source change (folder, collection, Quick Collection, all photographs). Without the lock the
// filter is cleared (the sort stays); with it, the filter is kept.
export function changeSource(state, {folder = null, collection = null, quick = false, recursive = state.recursive}) {
  const s = cloneState(state);
  s.quick = !!quick;
  s.folder = s.quick ? null : folder;
  s.collection = s.quick ? null : collection;
  s.recursive = s.folder == null ? true : recursive;
  if (!s.lock) s.filter = emptyFilter();
  s.id = null;
  return s;
}

export function toggleValue(list, value) {
  return list.includes(value) ? list.filter((v) => v !== value) : [...list, value];
}

// ---- marks (API.md 4.5) ------------------------------------------------------------------------

const clamp = (n, lo, hi) => Math.max(lo, Math.min(hi, n));

// The marks a write would give `a` (an asset summary): R1 stars pick (a rating write without a
// flag that sets or raises to ≥ 1), R2 lowering never touches the flag, R3 only an explicit flag
// unpicks, R4 want_tier follows the flag (a damaged asset stays working). Undo writes carry
// rating and flag together, so R1 does not fire. Returns the changed fields of the summary.
export function predictMarks(a, w) {
  let rating = a.rating;
  if (w.rating !== undefined) rating = w.rating;
  else if (w.rating_delta !== undefined) rating = clamp(a.rating + w.rating_delta, 0, 5);
  let flag = a.flag;
  if (w.flag !== undefined) flag = w.flag;
  else if ((w.rating !== undefined || w.rating_delta !== undefined) && rating >= 1 && rating >= a.rating) flag = "pick";
  const label = w.label !== undefined ? w.label : a.label;
  const want_tier = flag === "pick" && !a.damaged ? "picked" : "working";
  return {rating, flag, label, want_tier, pending: predictPending(a, want_tier)};
}

// The plan entry the new desired tier leads to, as far as the client can tell (the server's
// answer replaces it): promote when picked but stored in the working tier, demote (held for
// approval unless the server says otherwise) for the reverse, nothing once they agree.
export function predictPending(a, wantTier) {
  const p = a.pending || null;
  if (p && (p.op_id != null || p.kind === "store" || p.kind === "trash")) return p;
  if (a.tier === "inbox") return p;
  if (wantTier === "picked" && a.tier === "working") return {kind: "promote", state: "planned", op_id: null};
  if (wantTier === "working" && a.tier === "picked") return {kind: "demote", state: p?.kind === "demote" ? p.state : "held", op_id: null};
  if (p && (p.kind === "promote" || p.kind === "demote")) return null;
  return p;
}

// The label keys toggle: pressing 6 on photos that are all red clears the label.
export function labelToggle(assets, label) {
  return assets.length && assets.every((a) => a.label === label) ? "none" : label;
}

// The tier badge of a cell: the actual tier, or the move it waits for ("promote pending").
export function tierBadge(a) {
  const p = a.pending;
  if (a.tier === "inbox" || p?.kind === "store") return {text: "IN", tone: "attention", state: "inbox", tip: "Inbox: not stored on a root yet"};
  if (p?.kind === "promote") return {text: "W→P", tone: "attention", state: "promote", tip: `Promote pending (${p.state})`};
  if (p?.kind === "demote") return {text: "P→W", tone: p.state === "held" ? "dim" : "attention", state: "demote", tip: p.state === "held" ? "Demote pending, held for approval" : `Demote pending (${p.state})`};
  if (a.tier === "picked") return {text: "P", tone: "good", state: "picked", tip: "Stored in the picked tier"};
  return {text: "W", tone: "", state: "working", tip: "Stored in the working tier"};
}

const SYNC_TEXT = {move: "MV", sidecar_put: "XMP", trash: "TR", store: "ST", promote: "↑", demote: "↓"};
// The sync badge: a storage operation that is queued, running or failed (or a planned move,
// sidecar write or trash). null when the asset is in sync.
export function syncBadge(a) {
  const p = a.pending;
  if (!p) return null;
  const live = ["queued", "running", "retrying", "blocked", "failed"].includes(p.state);
  if (!live && (p.kind === "promote" || p.kind === "demote" || p.kind === "store")) return null; // the tier badge says it
  const tone = p.state === "failed" || p.state === "blocked" ? "error" : p.state === "running" || p.state === "queued" ? "info" : "attention";
  return {text: SYNC_TEXT[p.kind] || "•", tone, tip: `${p.kind.replace("_", " ")} ${p.state}`};
}

// ---- selection ---------------------------------------------------------------------------------

// The selection lives as asset ids, so it survives refetches. `active` is the photo the loupe,
// the metadata panel and arrow keys work from; `anchor` is where Shift-click ranges start.
export class Selection {
  constructor() { this.ids = new Set(); this.active = null; this.anchor = null; }
  get size() { return this.ids.size; }
  has(id) { return this.ids.has(id); }
  single(id) { this.ids = new Set(id == null ? [] : [id]); this.active = id; this.anchor = id; }
  clear() { this.ids = new Set(); this.anchor = this.active; }
  // A click with modifiers; `order` is the current id list, `indexOf` maps id → index.
  click(id, {shift = false, mod = false} = {}, order = [], indexOf = (x) => order.indexOf(x)) {
    if (shift && this.anchor != null && indexOf(this.anchor) >= 0) {
      const a = indexOf(this.anchor);
      const b = indexOf(id);
      const [lo, hi] = a <= b ? [a, b] : [b, a];
      const next = mod ? new Set(this.ids) : new Set();
      for (let i = lo; i <= hi; i++) next.add(order[i]);
      this.ids = next;
      this.active = id;
      return;
    }
    if (mod) {
      if (this.ids.has(id)) {
        this.ids.delete(id);
        if (this.active === id) this.active = this.ids.size ? [...this.ids].at(-1) : id;
      } else {
        this.ids.add(id);
        this.active = id;
      }
      this.anchor = id;
      return;
    }
    this.single(id);
  }
  // Moves the active photo; with `extend`, the range from the anchor follows (Shift+arrows).
  moveTo(id, {extend = false} = {}, order = [], indexOf = (x) => order.indexOf(x)) {
    if (id == null) return;
    if (extend && this.anchor != null) {
      const keep = this.anchor;
      this.click(id, {shift: true}, order, indexOf);
      this.anchor = keep;
    } else this.single(id);
  }
  all(order) { this.ids = new Set(order); if (this.active == null && order.length) this.active = order[0]; }
  // After a refetch: drop ids that left the list. A vanished active photo is replaced by the one
  // now at its old position (so a pick that leaves a "flag=none" filter moves on, as auto-advance would).
  retain(has, fallback = null) {
    for (const id of [...this.ids]) if (!has(id)) this.ids.delete(id);
    if (this.active != null && !has(this.active)) {
      this.active = fallback;
      if (fallback != null) this.ids.add(fallback);
    }
    if (this.anchor != null && !has(this.anchor)) this.anchor = this.active;
  }
  // The photos a mark applies to: the selection in the grid, the active photo elsewhere.
  targets(view) {
    if (view === "grid" && this.ids.size) return [...this.ids];
    return this.active == null ? [] : [this.active];
  }
}

// Undo of marks: each entry is what to send back (the response's `prev`, per asset).
export class MarkHistory {
  constructor(limit = 100) { this.limit = limit; this.entries = []; }
  push(entry) { if (!entry?.items?.length) return; this.entries.push(entry); if (this.entries.length > this.limit) this.entries.shift(); }
  pop() { return this.entries.pop() || null; }
  get size() { return this.entries.length; }
}

// ---- Quick Collection (temporary, session-scoped, isolated per catalog) -------------------------

export const QUICK_STORAGE_KEY = "okphotos.library.quick";

// Identifies the active catalog so Quick Collection never mixes ids across catalogs or modes.
export function catalogKey(status, mode = "real") {
  const libId = status?.library?.library_id;
  if (!libId) return null;
  return `${mode || "real"}:${libId}:${status.state_dir || ""}`;
}

export class QuickCollection {
  constructor(storage = null) {
    this._storage = storage;
    this._mem = new Map();
    this.catalogKey = null;
    this._ids = new Set();
  }
  get size() { return this._ids.size; }
  get ids() { return [...this._ids]; }
  has(id) { return this._ids.has(id); }

  _readAll() {
    if (!this._storage) return null;
    try {
      const raw = JSON.parse(this._storage.getItem(QUICK_STORAGE_KEY) || "null");
      return raw && typeof raw === "object" && !Array.isArray(raw) ? raw : {};
    } catch { return null; }
  }
  _save() {
    if (!this.catalogKey) return;
    this._mem.set(this.catalogKey, new Set(this._ids));
    const all = this._readAll();
    if (!all) return;
    if (this._ids.size) all[this.catalogKey] = [...this._ids];
    else delete all[this.catalogKey];
    try { this._storage.setItem(QUICK_STORAGE_KEY, JSON.stringify(all)); } catch { /* private mode */ }
  }

  setCatalog(key) {
    const next = key || null;
    if (next === this.catalogKey) return false;
    this.catalogKey = next;
    if (!next) { this._ids = new Set(); return true; }
    const all = this._readAll();
    const saved = all && Array.isArray(all[next]) ? all[next] : null;
    if (saved) {
      this._ids = new Set(saved.filter((x) => Number.isInteger(x) && x > 0));
      this._mem.set(next, new Set(this._ids));
    } else if (this._mem.has(next)) {
      this._ids = new Set(this._mem.get(next));
    } else {
      this._ids = new Set();
    }
    return true;
  }

  // Toggle: if every id in `ids` is already collected, remove them all; else add the missing ones.
  toggle(ids) {
    const uniq = [...new Set((ids || []).filter((x) => Number.isInteger(x) && x > 0))];
    if (!uniq.length) return {action: "none", changed: [], count: this._ids.size};
    return uniq.every((id) => this._ids.has(id)) ? this.remove(uniq) : this.add(uniq);
  }
  add(ids) {
    const changed = [];
    for (const id of ids || []) {
      if (!Number.isInteger(id) || id <= 0 || this._ids.has(id)) continue;
      this._ids.add(id);
      changed.push(id);
    }
    if (changed.length) this._save();
    return {action: "add", changed, count: this._ids.size};
  }
  remove(ids) {
    const changed = [];
    for (const id of ids || []) if (this._ids.delete(id)) changed.push(id);
    if (changed.length) this._save();
    return {action: "remove", changed, count: this._ids.size};
  }
  clear() {
    const n = this._ids.size;
    if (!n) return 0;
    this._ids.clear();
    this._save();
    return n;
  }
  retain(has) {
    let dropped = 0;
    for (const id of [...this._ids]) if (!has(id)) { this._ids.delete(id); dropped++; }
    if (dropped) this._save();
    return dropped;
  }
}

// Undo body of a marks response: rating and flag together (R1 stays out), label only where it changed.
export function undoItems(response) {
  const items = [];
  for (const a of response?.assets || []) {
    const p = a.prev;
    if (!p || (p.rating === a.rating && p.flag === a.flag && p.label === a.label)) continue;
    const it = {id: a.id, rating: p.rating, flag: p.flag};
    if (p.label !== a.label) it.label = p.label;
    items.push(it);
  }
  return items;
}

// ---- geometry ----------------------------------------------------------------------------------

// A grid of `count` cells in a viewport `width` wide, with a wanted cell `size` (px). Cells grow
// to fill the row; the footer and header bars sit inside the cell.
export function gridGeometry(width, size, count, {gap = 4, pad = 8} = {}) {
  const inner = Math.max(1, width - pad * 2);
  const cols = Math.max(1, Math.floor((inner + gap) / (size + gap)));
  const cellW = Math.floor((inner - gap * (cols - 1)) / cols);
  const cellH = Math.round(cellW * 0.82) + 44;
  const rows = Math.ceil(count / cols);
  const height = rows ? pad * 2 + rows * cellH + (rows - 1) * gap : 0;
  return {cols, cellW, cellH, rows, gap, pad, height, count};
}

// Index range [first, last] of cells in view, with `overscan` extra rows on each side.
export function visibleRange(scrollTop, viewH, g, overscan = 2) {
  if (!g.count) return {first: 0, last: -1, firstRow: 0, lastRow: -1};
  const pitch = g.cellH + g.gap;
  const firstRow = Math.max(0, Math.floor((scrollTop - g.pad) / pitch) - overscan);
  const lastRow = Math.min(g.rows - 1, Math.floor((scrollTop + viewH - g.pad) / pitch) + overscan);
  return {first: firstRow * g.cols, last: Math.min(g.count - 1, (lastRow + 1) * g.cols - 1), firstRow, lastRow};
}

export function cellPosition(index, g) {
  const row = Math.floor(index / g.cols);
  const col = index % g.cols;
  return {x: g.pad + col * (g.cellW + g.gap), y: g.pad + row * (g.cellH + g.gap), row, col};
}

// Sums of the exact-rating facet for the chosen operator (the facet counts exact values).
export function ratingCounts(facet, op) {
  const exact = [0, 1, 2, 3, 4, 5].map((n) => Number(facet?.[n] ?? facet?.[String(n)] ?? 0));
  return exact.map((_, n) => exact.reduce((s, c, k) => s + ((op === "ge" ? k >= n : op === "le" ? k <= n : k === n) ? c : 0), 0));
}

// Groups the day facet into years and months: [{year, count, months: [{month, count, from, to}]}].
export function dateTree(days) {
  const years = new Map();
  let undated = 0;
  for (const d of days || []) {
    if (d.value == null) { undated += d.count; continue; }
    const y = d.value.slice(0, 4);
    const m = d.value.slice(0, 7);
    if (!years.has(y)) years.set(y, {year: y, count: 0, months: new Map()});
    const Y = years.get(y);
    Y.count += d.count;
    if (!Y.months.has(m)) Y.months.set(m, {month: m, count: 0, days: []});
    const M = Y.months.get(m);
    M.count += d.count;
    M.days.push(d);
  }
  const lastDay = (ym) => { const [y, m] = ym.split("-").map(Number); return new Date(Date.UTC(y, m, 0)).getUTCDate(); };
  return {
    undated,
    years: [...years.values()].map((Y) => ({year: Y.year, count: Y.count, from: `${Y.year}-01-01`, to: `${Y.year}-12-31`,
      months: [...Y.months.values()].map((M) => ({month: M.month, count: M.count, from: `${M.month}-01`, to: `${M.month}-${String(lastDay(M.month)).padStart(2, "0")}`, days: M.days}))})),
  };
}
