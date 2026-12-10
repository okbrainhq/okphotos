// mock/filter.js - the filter grammar of docs/API.md section 3 (PLAN 8.1): parsing with the exact
// error rules, canonical form (3.4), matching over the columnar library, sorting with the id
// tie-break, keyset cursors and facet counts (4.4).
import {badFilter, badRequest, encodeCursor, decodeCursor} from "./util.js";
import {KINDS, FLAGS, FLAG_ORDER, LABELS, LABEL_ORDER, TIERS} from "./library.js";

export const SCOPE = ["folder", "recursive", "stacks", "trashed"];
export const FILTER = ["rating", "flag", "label", "tier", "pending", "camera", "lens", "kind", "edited", "damaged",
  "from", "to", "iso", "focal", "aperture", "keyword", "collection", "q", "sort"];
const LIST = new Set(["flag", "label", "tier", "camera", "lens", "kind", "keyword", "collection"]);
const ENUMS = {flag: FLAG_ORDER, label: LABEL_ORDER, tier: TIERS, kind: KINDS};
const SORT_KEYS = ["captured_at", "name", "rating", "imported_at"];
const BOOL_PARAMS = ["pending", "edited", "damaged", "recursive", "trashed"];

// Facet names and the filter bit each one ignores.
const BIT = {rating: 1, flag: 2, label: 4, tier: 8, kind: 16, edited: 32, damaged: 64, pending: 128,
  camera: 256, lens: 512, date: 1024, iso: 2048, other: 4096};
export const FACETS = ["rating", "flag", "label", "tier", "kind", "edited", "damaged", "pending", "camera", "lens", "date", "iso"];

const SYNTAX = {
  folder: "folder must be a folder id", recursive: "recursive must be 1 or 0", stacks: "stacks must be collapse or expand",
  trashed: "trashed must be 1 or 0", rating: "rating must be eq:N, ge:N or le:N with N from 0 to 5",
  flag: "flag takes pick, none, reject (comma list)", label: "label takes red, yellow, green, blue, purple, none (comma list)",
  tier: "tier takes working, picked, inbox (comma list)", pending: "pending must be 1 or 0",
  camera: "camera takes model strings (comma list; write a literal comma as \\, and a backslash as \\\\)",
  lens: "lens takes lens strings (comma list; write a literal comma as \\, and a backslash as \\\\)",
  kind: "kind takes raw, jpeg, video, other (comma list)", edited: "edited must be 1 or 0", damaged: "damaged must be 1 or 0",
  from: "from must be a date YYYY-MM-DD", to: "to must be a date YYYY-MM-DD, not before from",
  iso: "iso must be a range of integers: MIN..MAX, MIN.., ..MAX or N",
  focal: "focal must be a range of decimals (at most 3 fraction digits): MIN..MAX, MIN.., ..MAX or N",
  aperture: "aperture must be a range of decimals (at most 3 fraction digits): MIN..MAX, MIN.., ..MAX or N",
  keyword: "keyword takes keyword ids (comma list)", collection: "collection takes collection ids (comma list)",
  q: "q is text of at most 200 characters", sort: "sort must be captured_at, name, rating or imported_at, optionally with :asc or :desc",
};

// Parses query pairs [[name, value]...] into a filter. `extra` names the non-filter parameters the
// endpoint accepts (limit, after, fields); they are returned untouched in `rest`.
// lib is used to check folder, keyword and collection ids.
export function parseFilter(pairs, lib, extra = [], {stringForm = false} = {}) {
  const f = {};
  const rest = {};
  const seen = new Set();
  for (const [name, raw] of pairs) {
    if (extra.includes(name)) {
      if (rest[name] !== undefined) throw badRequest(name, `${name} may appear once`);
      rest[name] = raw;
      continue;
    }
    if (!SCOPE.includes(name) && !FILTER.includes(name)) {
      if (stringForm) throw badFilter(name, `unknown filter parameter "${name}"`);
      throw badRequest(name, `unknown query parameter "${name}"`);
    }
    if (!LIST.has(name)) {
      if (seen.has(name)) throw badFilter(name, `${name} may appear only once; ${SYNTAX[name]}`);
    }
    seen.add(name);
    const bad = () => badFilter(name, SYNTAX[name]);
    if (raw === "" && name !== "camera" && name !== "lens" && name !== "q") throw bad();
    if (LIST.has(name)) {
      const values = name === "camera" || name === "lens" ? splitEscaped(raw, bad) : raw.split(",");
      const set = f[name] || (f[name] = new Set());
      for (const v of values) {
        if (name === "keyword" || name === "collection") {
          if (!/^\d+$/.test(v)) throw bad();
          const id = Number(v);
          const table = name === "keyword" ? lib.keywords : lib.collections;
          if (!table.has(id)) throw badFilter(name, `unknown ${name} id ${v}`);
          set.add(id);
        } else if (ENUMS[name]) {
          if (!ENUMS[name].includes(v)) throw bad();
          set.add(v);
        } else {
          set.add(v);
        }
      }
      continue;
    }
    switch (name) {
      case "folder": {
        if (!/^\d+$/.test(raw)) throw bad();
        if (!lib.folders.has(Number(raw))) throw badFilter(name, `unknown folder id ${raw}`);
        f.folder = Number(raw);
        break;
      }
      case "stacks":
        if (raw !== "collapse" && raw !== "expand") throw bad();
        f.stacks = raw;
        break;
      case "rating": {
        const m = /^(eq|ge|le):([0-5])$/.exec(raw);
        if (!m) throw bad();
        f.rating = {op: m[1], n: Number(m[2])};
        break;
      }
      case "from": case "to": {
        const day = parseDay(raw);
        if (day === null) throw bad();
        f[name] = day;
        break;
      }
      case "iso": case "focal": case "aperture": {
        const range = parseRange(raw, name === "iso");
        if (!range) throw bad();
        f[name] = range;
        break;
      }
      case "q": {
        const q = raw.trim();
        if ([...q].length > 200) throw bad();
        if (q) f.q = q;
        break;
      }
      case "sort": {
        const m = /^([a-z_]+)(?::(asc|desc))?$/.exec(raw);
        if (!m || !SORT_KEYS.includes(m[1])) throw bad();
        f.sort = {key: m[1], dir: m[2] || "asc"};
        break;
      }
      default:
        if (BOOL_PARAMS.includes(name)) {
          if (raw !== "1" && raw !== "0") throw bad();
          f[name] = raw === "1";
        }
    }
  }
  if (f.from !== undefined && f.to !== undefined && f.from > f.to) throw badFilter("to", "to must not be before from");
  return {f, rest};
}

// Parses a filter given as a query string (saved filters, export). A leading "?" is bad_filter.
export function parseFilterString(str, lib) {
  if (typeof str !== "string") throw badFilter("query", "a filter is a query string");
  if (str.startsWith("?")) throw badFilter("query", "a filter string must not start with ?");
  const pairs = str === "" ? [] : str.split("&").map((part) => {
    const eq = part.indexOf("=");
    const dec = (s) => { try { return decodeURIComponent(s.replace(/\+/g, " ")); } catch { throw badFilter("query", "malformed percent-encoding"); } };
    return eq < 0 ? [dec(part), ""] : [dec(part.slice(0, eq)), dec(part.slice(eq + 1))];
  });
  return parseFilter(pairs, lib, [], {stringForm: true}).f;
}

function splitEscaped(raw, bad) {
  const out = [];
  let cur = "";
  for (let i = 0; i < raw.length; i++) {
    const c = raw[i];
    if (c === "\\") {
      const n = raw[i + 1];
      if (n !== "," && n !== "\\") throw bad();
      cur += n;
      i++;
    } else if (c === ",") {
      out.push(cur);
      cur = "";
    } else {
      cur += c;
    }
  }
  out.push(cur);
  return out;
}

function parseDay(s) {
  const m = /^(\d{4})-(\d{2})-(\d{2})$/.exec(s);
  if (!m) return null;
  const [y, mo, d] = [Number(m[1]), Number(m[2]), Number(m[3])];
  const t = Date.UTC(y, mo - 1, d);
  const back = new Date(t);
  if (back.getUTCFullYear() !== y || back.getUTCMonth() !== mo - 1 || back.getUTCDate() !== d) return null;
  return Math.floor(t / 86400000);
}

function parseRange(s, integer) {
  const num = integer ? /^\d+$/ : /^\d+(\.\d{1,3})?$/;
  let lo = null;
  let hi = null;
  if (s.includes("..")) {
    const idx = s.indexOf("..");
    const a = s.slice(0, idx);
    const b = s.slice(idx + 2);
    if (!a && !b) return null;
    if (a) { if (!num.test(a)) return null; lo = Number(a); }
    if (b) { if (!num.test(b)) return null; hi = Number(b); }
  } else {
    if (!num.test(s)) return null;
    lo = hi = Number(s);
  }
  if (lo !== null && hi !== null && lo > hi) return null;
  return {lo, hi};
}

// ---- canonical form (3.4) -------------------------------------------------------------------

const enc = (v) => encodeURIComponent(v).replace(/%20/g, "+").replace(/%3A/gi, ":").replace(/%2C/gi, ",")
  .replace(/[!'()*]/g, (c) => "%" + c.charCodeAt(0).toString(16).toUpperCase());
const escList = (v) => v.replace(/\\/g, "\\\\").replace(/,/g, "\\,");
const dayStr = (d) => new Date(d * 86400000).toISOString().slice(0, 10);
const rangeStr = ({lo, hi}) => (lo !== null && lo === hi ? String(lo) : `${lo ?? ""}..${hi ?? ""}`);
const byteOrder = (a, b) => {
  const x = new TextEncoder().encode(a);
  const y = new TextEncoder().encode(b);
  for (let i = 0; i < Math.min(x.length, y.length); i++) if (x[i] !== y[i]) return x[i] - y[i];
  return x.length - y.length;
};

export function canonical(f) {
  const parts = [];
  const add = (k, v) => parts.push(`${k}=${v}`);
  if (f.folder !== undefined) {
    add("folder", f.folder);
    if (f.recursive) add("recursive", 1);
  }
  if (f.stacks === "expand") add("stacks", "expand");
  if (f.trashed) add("trashed", 1);
  for (const name of FILTER) {
    const v = f[name];
    if (v === undefined) continue;
    if (LIST.has(name)) {
      let values = [...v];
      if (ENUMS[name]) values = ENUMS[name].filter((e) => v.has(e));
      else if (name === "keyword" || name === "collection") values.sort((a, b) => a - b);
      else values = values.sort(byteOrder).map(escList);
      add(name, values.map((x) => enc(String(x))).join(","));
      continue;
    }
    switch (name) {
      case "rating": add(name, `${v.op}:${v.n}`); break;
      case "from": case "to": add(name, dayStr(v)); break;
      case "iso": case "focal": case "aperture": add(name, rangeStr(v)); break;
      case "q": add(name, enc(v)); break;
      case "sort": if (!(v.key === "captured_at" && v.dir === "asc")) add(name, `${v.key}:${v.dir}`); break;
      default: add(name, v ? 1 : 0);
    }
  }
  return parts.join("&");
}

// ---- matching ---------------------------------------------------------------------------------

// Compiles a filter into a function mask(i) that returns 0 when asset row i matches, or the OR of
// the facet bits of the fields it fails; and scope(i) that tells whether the row is in scope.
export function compile(f, lib) {
  let folderSet = null;
  if (f.folder !== undefined) folderSet = f.recursive ? lib.descendants(f.folder) : new Set([f.folder]);
  const stacksCollapse = f.stacks !== "expand";
  const trashedWanted = !!f.trashed;
  const scope = (i) => {
    if (lib.gone[i]) return false;
    if ((lib.trashed[i] !== 0) !== trashedWanted) return false;
    if (folderSet && !folderSet.has(lib.folder[i])) return false;
    if (stacksCollapse && lib.stack[i] && !lib.stackTop[i]) return false;
    return true;
  };
  const tests = [];
  if (f.rating) {
    const {op, n} = f.rating;
    tests.push([BIT.rating, op === "eq" ? (i) => lib.rating[i] === n : op === "ge" ? (i) => lib.rating[i] >= n : (i) => lib.rating[i] <= n]);
  }
  const enumTest = (name, codes, col, bit) => {
    if (!f[name]) return;
    const ok = new Uint8Array(codes.length);
    for (const v of f[name]) ok[codes.indexOf(v)] = 1;
    tests.push([bit, (i) => ok[lib[col][i]] === 1]);
  };
  enumTest("flag", FLAGS, "flag", BIT.flag);
  enumTest("label", LABELS, "label", BIT.label);
  enumTest("tier", TIERS, "tier", BIT.tier);
  enumTest("kind", KINDS, "kind", BIT.kind);
  if (f.pending !== undefined) tests.push([BIT.pending, (i) => lib.hasPending(i) === f.pending]);
  if (f.edited !== undefined) tests.push([BIT.edited, (i) => (lib.edited[i] === 1) === f.edited]);
  if (f.damaged !== undefined) tests.push([BIT.damaged, (i) => (lib.damaged[i] === 1) === f.damaged]);
  const stringTest = (name, table, col, bit) => {
    if (!f[name]) return;
    const ok = new Uint8Array(table.length + 1);
    table.forEach((s, idx) => { if (f[name].has(s)) ok[idx] = 1; });
    tests.push([bit, (i) => ok[lib[col][i]] === 1]);
  };
  stringTest("camera", lib.models, "cam", BIT.camera);
  stringTest("lens", lib.lenses, "lens", BIT.lens);
  if (f.from !== undefined || f.to !== undefined) {
    const lo = f.from ?? -Infinity;
    const hi = f.to ?? Infinity;
    tests.push([BIT.date, (i) => lib.day[i] >= 0 && lib.day[i] >= lo && lib.day[i] <= hi]);
  }
  const rangeTest = (name, col, bit) => {
    if (!f[name]) return;
    const {lo, hi} = f[name];
    tests.push([bit, (i) => { const v = lib[col][i]; return v > 0 && (lo === null || v >= lo) && (hi === null || v <= hi); }]);
  };
  rangeTest("iso", "iso", BIT.iso);
  rangeTest("focal", "focal", BIT.other);
  rangeTest("aperture", "aperture", BIT.other);
  if (f.keyword) {
    const ks = f.keyword;
    tests.push([BIT.other, (i) => { const s = lib.assetKeywords.get(i + 1); if (!s) return false; for (const k of s) if (ks.has(k)) return true; return false; }]);
  }
  if (f.collection) {
    const members = [...f.collection].map((c) => lib.collections.get(c).members);
    tests.push([BIT.other, (i) => members.some((m) => m.has(i + 1))]);
  }
  if (f.q) {
    const q = f.q.toLowerCase();
    const folderHit = new Set([...lib.folders.values()].filter((fo) => fo.path.toLowerCase().includes(q)).map((fo) => fo.id));
    tests.push([BIT.other, (i) => folderHit.has(lib.folder[i]) || lib.nameLower[i].includes(q)]);
  }
  const mask = (i) => {
    let m = 0;
    for (let t = 0; t < tests.length; t++) if (!tests[t][1](i)) m |= tests[t][0];
    return m;
  };
  return {scope, mask};
}

// ---- ordering ---------------------------------------------------------------------------------

function sortValue(lib, key, i) {
  switch (key) {
    case "captured_at": return Number.isNaN(lib.captured[i]) ? null : lib.captured[i];
    case "name": return lib.nameLower[i];
    case "rating": return lib.rating[i];
    default: return lib.imported[i];
  }
}
function cmpVal(a, b) {
  if (a === b) return 0;
  if (a === null) return -1; // nulls before every value in asc
  if (b === null) return 1;
  return a < b ? -1 : 1;
}

// Ascending order of every row for a sort key (cached until rows are added or, for rating, marks
// change).
function ascOrder(lib, key) {
  const hit = lib.sortCache.get(key);
  if (hit && hit.n === lib.n) return hit.order;
  const order = new Int32Array(lib.n);
  for (let i = 0; i < lib.n; i++) order[i] = i;
  const vals = new Array(lib.n);
  for (let i = 0; i < lib.n; i++) vals[i] = sortValue(lib, key, i);
  order.sort((a, b) => cmpVal(vals[a], vals[b]) || a - b);
  lib.sortCache.set(key, {n: lib.n, order});
  return order;
}

// Walks the matching rows in order. Returns {ids, matched, total} with ids after the cursor,
// at most `limit` of them (Infinity for /ids).
export function select(lib, f, {limit = Infinity, after = null} = {}) {
  const {scope, mask} = compile(f, lib);
  const sort = f.sort || {key: "captured_at", dir: "asc"};
  const order = ascOrder(lib, sort.key);
  const desc = sort.dir === "desc";
  const ids = [];
  let matched = 0;
  let total = 0;
  let passed = after === null;
  const len = order.length;
  for (let k = 0; k < len; k++) {
    const i = order[desc ? len - 1 - k : k];
    if (!scope(i)) continue;
    total++;
    if (mask(i) !== 0) continue;
    matched++;
    if (!passed) {
      const c = cmpVal(sortValue(lib, sort.key, i), after.v) || (i + 1) - after.id;
      if ((desc ? -c : c) <= 0) continue;
      passed = true;
    }
    if (ids.length < limit) ids.push(i + 1);
  }
  return {ids, matched, total};
}

export function makeCursor(lib, endpoint, query, f, lastId) {
  const key = (f.sort || {key: "captured_at"}).key;
  return encodeCursor({e: endpoint, q: query, v: sortValue(lib, key, lastId - 1), id: lastId});
}
export function readCursor(str, endpoint, query) {
  const c = decodeCursor(str);
  if (!c || c.e !== endpoint || c.q !== query || !Number.isInteger(c.id)) {
    throw badRequest("after", "after is not a cursor of this endpoint, filter and sort");
  }
  return c;
}

// ---- facets (4.4) ----------------------------------------------------------------------------

export function facets(lib, f, fields = FACETS) {
  const {scope, mask} = compile(f, lib);
  const want = new Set(fields);
  const rating = new Array(6).fill(0);
  const flag = new Array(3).fill(0);
  const label = new Array(6).fill(0);
  const tier = new Array(3).fill(0);
  const kind = new Array(4).fill(0);
  const edited = [0, 0];
  const damaged = [0, 0];
  const pending = [0, 0];
  const camera = new Map();
  const lens = new Map();
  const date = new Map();
  const iso = new Map();
  let matched = 0;
  let total = 0;
  const free = (m, bit) => (m & ~bit) === 0;
  for (let i = 0; i < lib.n; i++) {
    if (!scope(i)) continue;
    total++;
    const m = mask(i);
    if (m === 0) matched++;
    if (free(m, BIT.rating)) rating[lib.rating[i]]++;
    if (free(m, BIT.flag)) flag[lib.flag[i]]++;
    if (free(m, BIT.label)) label[lib.label[i]]++;
    if (free(m, BIT.tier)) tier[lib.tier[i]]++;
    if (free(m, BIT.kind)) kind[lib.kind[i]]++;
    if (free(m, BIT.edited)) edited[lib.edited[i]]++;
    if (free(m, BIT.damaged)) damaged[lib.damaged[i]]++;
    if (want.has("pending") && free(m, BIT.pending)) pending[lib.hasPending(i) ? 1 : 0]++;
    if (free(m, BIT.camera)) camera.set(lib.cam[i], (camera.get(lib.cam[i]) || 0) + 1);
    if (free(m, BIT.lens)) lens.set(lib.lens[i], (lens.get(lib.lens[i]) || 0) + 1);
    if (free(m, BIT.date)) date.set(lib.day[i], (date.get(lib.day[i]) || 0) + 1);
    if (free(m, BIT.iso)) iso.set(lib.iso[i], (iso.get(lib.iso[i]) || 0) + 1);
  }
  const obj = (names, counts) => Object.fromEntries(names.map((n, idx) => [n, counts[idx]]));
  const strList = (map, table) => [...map].map(([k, c]) => ({value: table[k], count: c}))
    .sort((a, b) => byteOrder(a.value, b.value));
  const out = {};
  for (const name of FACETS) {
    if (!want.has(name)) continue;
    switch (name) {
      case "rating": out.rating = obj(["0", "1", "2", "3", "4", "5"], rating); break;
      case "flag": out.flag = {pick: flag[1], none: flag[0], reject: flag[2]}; break;
      case "label": out.label = obj(LABELS, label); break;
      case "tier": out.tier = obj(TIERS, tier); break;
      case "kind": out.kind = obj(KINDS, kind); break;
      case "edited": out.edited = {0: edited[0], 1: edited[1]}; break;
      case "damaged": out.damaged = {0: damaged[0], 1: damaged[1]}; break;
      case "pending": out.pending = {0: pending[0], 1: pending[1]}; break;
      case "camera": out.camera = strList(camera, lib.models); break;
      case "lens": out.lens = strList(lens, lib.lenses); break;
      case "date": out.date = [...date].sort((a, b) => a[0] - b[0])
        .map(([d, c]) => ({value: d < 0 ? null : dayStr(d), count: c})); break;
      case "iso": out.iso = [...iso].sort((a, b) => a[0] - b[0]).map(([v, c]) => ({value: v, count: c})); break;
    }
  }
  return {matched, total, facets: out};
}
