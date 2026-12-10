// mock/util.js - shared helpers of the in-browser mock API (WP-D1): PRNG, errors, hashing,
// timestamps and request-body validation. No DOM access; runs in browsers and in Node.

// Seeded PRNG (mulberry32). Every synthetic value comes from one of these, so a given seed always
// produces the same library.
export function prng(seed) {
  let a = seed >>> 0;
  const next = () => {
    a = (a + 0x6D2B79F5) >>> 0;
    let t = a;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
  next.int = (lo, hi) => lo + Math.floor(next() * (hi - lo + 1)); // inclusive
  next.pick = (list) => list[Math.floor(next() * list.length)];
  next.chance = (p) => next() < p;
  return next;
}

// 32-bit FNV-1a over a string, and an incremental version over integers (plan digests).
export function fnv(str, h = 0x811c9dc5) {
  for (let i = 0; i < str.length; i++) {
    h ^= str.charCodeAt(i);
    h = Math.imul(h, 0x01000193) >>> 0;
  }
  return h >>> 0;
}
export function fnvInt(h, n) {
  for (let k = 0; k < 4; k++) {
    h ^= (n >>> (k * 8)) & 0xff;
    h = Math.imul(h, 0x01000193) >>> 0;
  }
  return h >>> 0;
}
export const hex8 = (n) => (n >>> 0).toString(16).padStart(8, "0");

// An HTTP error with the body of docs/API.md 1.5: {"error": code, "message": text, ...extra}.
export class HttpError extends Error {
  constructor(status, code, message, extra = {}) {
    super(message);
    this.status = status;
    this.code = code;
    this.extra = extra;
  }
  body() { return {error: this.code, message: this.message, ...this.extra}; }
}
export const fail = (status, code, message, extra) => new HttpError(status, code, message, extra);
export const badRequest = (param, message) => fail(400, "bad_request", message, {param});
export const badFilter = (param, message) => fail(400, "bad_filter", message, {param});

// Timestamps: RFC 3339 UTC with Z, second precision (docs/API.md 1.6).
export const ts = (ms) => new Date(Math.floor(ms / 1000) * 1000).toISOString().replace(".000Z", "Z");
// captured_at: camera wall clock, no zone. Stored as "UTC" milliseconds of the wall-clock time.
export const wallClock = (ms) => new Date(ms).toISOString().slice(0, 19);
export const dayString = (ms) => new Date(ms).toISOString().slice(0, 10);

// ---- body validation helpers ------------------------------------------------------------------

export function onlyKeys(body, allowed) {
  for (const k of Object.keys(body)) {
    if (!allowed.includes(k)) throw badRequest(k, `unknown field "${k}"`);
  }
}
export function onlyQuery(query, allowed) {
  for (const [k] of query) {
    if (!allowed.includes(k)) throw badRequest(k, `unknown query parameter "${k}"`);
  }
}
export function queryOne(query, name) {
  const vals = query.filter(([k]) => k === name).map(([, v]) => v);
  if (vals.length > 1) throw badRequest(name, `${name} may appear once`);
  return vals.length ? vals[0] : undefined;
}
export function queryInt(query, name, lo, hi, dflt) {
  const raw = queryOne(query, name);
  if (raw === undefined) return dflt;
  if (!/^\d+$/.test(raw) || Number(raw) < lo || Number(raw) > hi) {
    throw badRequest(name, `${name} must be an integer between ${lo} and ${hi}`);
  }
  return Number(raw);
}
export function isInt(v) { return typeof v === "number" && Number.isInteger(v); }
export function reqInt(body, key, lo, hi, {optional = false, param = key} = {}) {
  const v = body[key];
  if (v === undefined) {
    if (optional) return undefined;
    throw badRequest(param, `${param} is required`);
  }
  if (!isInt(v) || v < lo || v > hi) throw badRequest(param, `${param} must be an integer between ${lo} and ${hi}`);
  return v;
}
export function reqEnum(body, key, values, {optional = false, param = key, nullable = false} = {}) {
  const v = body[key];
  if (v === undefined) {
    if (optional) return undefined;
    throw badRequest(param, `${param} is required`);
  }
  if (v === null && nullable) return null;
  if (!values.includes(v)) throw badRequest(param, `${param} must be one of ${values.join(", ")}`);
  return v;
}
export function reqBool(body, key, dflt, {param = key} = {}) {
  const v = body[key];
  if (v === undefined) {
    if (dflt === undefined) throw badRequest(param, `${param} is required`);
    return dflt;
  }
  if (typeof v !== "boolean") throw badRequest(param, `${param} must be true or false`);
  return v;
}
export function reqString(body, key, {optional = false, param = key, min = 0, max = Infinity, nullable = false} = {}) {
  const v = body[key];
  if (v === undefined) {
    if (optional) return undefined;
    throw badRequest(param, `${param} is required`);
  }
  if (v === null && nullable) return null;
  if (typeof v !== "string" || [...v].length < min || [...v].length > max) {
    throw badRequest(param, `${param} must be a string of ${min} to ${max} characters`);
  }
  return v;
}
// An array of 1..max distinct integer ids.
export function reqIds(body, key, max, {param = key, min = 1, optional = false} = {}) {
  const v = body[key];
  if (v === undefined && optional) return undefined;
  if (!Array.isArray(v) || v.length < min || v.length > max || !v.every((x) => isInt(x) && x > 0)) {
    throw badRequest(param, `${param} must be an array of ${min} to ${max} ids`);
  }
  if (new Set(v).size !== v.length) throw badRequest(param, `${param} contains a duplicate id`);
  return v;
}

// An absolute, clean filesystem path (no trailing slash except "/", no "." or ".." parts).
export function isCleanAbs(p) {
  if (typeof p !== "string" || !p.startsWith("/") || p.includes("\0")) return false;
  if (p === "/") return true;
  if (p.endsWith("/") || p.includes("//")) return false;
  return !p.split("/").slice(1).some((s) => s === "." || s === "..");
}
// An absolute path cleaned the way Go's filepath.Clean does it ("/a//b/../c/" is "/a/c"), or null
// for one that is not absolute.
export function cleanAbs(p) {
  if (typeof p !== "string" || !p.startsWith("/") || p.includes("\0")) return null;
  const out = [];
  for (const s of p.split("/")) {
    if (s === "" || s === ".") continue;
    if (s === "..") out.pop(); else out.push(s);
  }
  return "/" + out.join("/");
}
export const isInside = (p, root) => p === root || p.startsWith(root === "/" ? "/" : root + "/");

// Opaque cursors: base64url of a small JSON object.
export function encodeCursor(obj) {
  const s = JSON.stringify(obj);
  const b = typeof btoa === "function" ? btoa(unescape(encodeURIComponent(s))) : Buffer.from(s).toString("base64");
  return b.replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}
export function decodeCursor(str) {
  try {
    const b = str.replace(/-/g, "+").replace(/_/g, "/");
    const s = typeof atob === "function" ? decodeURIComponent(escape(atob(b))) : Buffer.from(b, "base64").toString();
    const v = JSON.parse(s);
    return v && typeof v === "object" ? v : null;
  } catch {
    return null;
  }
}

export const clamp = (v, lo, hi) => (v < lo ? lo : v > hi ? hi : v);
