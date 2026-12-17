// api.js - the one place the UI talks to the daemon (docs/API.md).
//
// Every request carries "X-OKPhotos: 1" (required for anything but GET, sent always), never
// sends credentials and never uses the HTTP cache. Errors come back as ApiError with the
// contract's code, message and extras (`param`, `field`, `job_id`, …). Unless the caller passes
// `quiet: true` or lists the code in `expect`, an error is also reported to the hook set with
// onApiError (the shell turns it into a toast).
//
// The backend is either the daemon ("real") or the in-browser mock of mock/index.js ("mock"),
// chosen once at start (app.js). Both are reached through the same fetch-shaped function, so
// nothing else in the UI knows which one it is talking to.

export const HEADER = "X-OKPhotos";
export const ROOTS_CAP_HEADER = "X-OKPhotos-Roots-Cap";

// Private per-launch capability passed from OKPhotos.app via the Open OKPhotos URL fragment.
// Held only in module memory (never web storage, cookies, DOM, or globalThis) and attached ONLY
// to same-origin PUT /api/storage/roots requests explicitly marked {rootsCap: true}.
let rootsCapToken = null;

export function consumeRootsCap(loc = globalThis.location, hist = globalThis.history) {
  const m = /^#okphotos-cap=([0-9a-f]{64})$/.exec(String(loc?.hash || ""));
  if (!m) return false;
  rootsCapToken = m[1];
  try {
    hist?.replaceState?.(null, "", `${loc.pathname || "/"}${loc.search || ""}`);
  } catch { /* ignore history restrictions in non-browser environments */ }
  return true;
}

export function clearRootsCap() {
  rootsCapToken = null;
}

export class ApiError extends Error {
  constructor(message, {status = 0, code = "network", data = null} = {}) {
    super(message);
    this.name = "ApiError";
    this.status = status; // HTTP status, 0 when the daemon could not be reached
    this.code = code;     // the "error" member of the response (docs/API.md section 11)
    this.data = data;     // the whole error object: param, field and other extras
  }
}

const realFetch = (...args) => globalThis.fetch(...args);
const backend = {
  mode: "real",
  fetch: realFetch,
  EventSource: globalThis.EventSource,
  imageURL: (path) => path,
};

export function setBackend({mode, fetch, EventSource, imageURL}) {
  Object.assign(backend, {mode, fetch, EventSource, imageURL});
}
export const backendMode = () => backend.mode;
export const eventSourceClass = () => backend.EventSource;

let errorHook = null;
export function onApiError(fn) { errorHook = fn; }

// Codes that are part of normal control flow and never reported by default.
const SILENT = new Set(["superseded"]);

async function send(method, path, body, {signal, quiet = false, expect = [], real = false, rootsCap = false, priority = null} = {}) {
  const init = {method, headers: {[HEADER]: "1"}, credentials: "omit", cache: "no-store", signal};
  if (priority) init.priority = priority;
  if (rootsCap && rootsCapToken && method === "PUT" && path === "/api/storage/roots" && (real || backend.mode === "real")) {
    init.headers[ROOTS_CAP_HEADER] = rootsCapToken;
    init.mode = "same-origin";
    init.redirect = "error";
  }
  if (body !== undefined) {
    init.headers["Content-Type"] = "application/json";
    init.body = JSON.stringify(body);
  }
  const doFetch = real ? realFetch : backend.fetch;
  let res;
  try {
    res = await doFetch(path, init);
  } catch (err) {
    if (err?.name === "AbortError") throw err;
    const e = new ApiError("Could not reach the OKPhotos daemon.");
    if (!quiet) errorHook?.(e, {method, path});
    throw e;
  }
  if (!res.ok) {
    const data = await res.json().catch(() => null);
    let message = data?.message || `Request failed (${res.status}).`;
    if (data?.error === "not_implemented" && data.owner) message = `Not implemented yet: work package ${data.owner} adds ${method} ${path.split("?")[0]}.`;
    const e = new ApiError(message, {status: res.status, code: data?.error || "http_error", data});
    if (!quiet && !SILENT.has(e.code) && !expect.includes(e.code)) errorHook?.(e, {method, path});
    throw e;
  }
  return res;
}

// JSON request and response. `body` is sent as a JSON object when given.
// opts: {signal, quiet, expect: [codes not to report], real: true to bypass the mock}
export async function api(method, path, body, opts = {}) {
  return (await send(method, path, body, opts)).json();
}

export const get = (path, opts) => api("GET", path, undefined, opts);
export const post = (path, body = {}, opts) => api("POST", path, body, opts);
export const put = (path, body = {}, opts) => api("PUT", path, body, opts);
export const del = (path, opts) => api("DELETE", path, undefined, opts);

// The raw response, for binary bodies (images, frames) or custom handling.
export const raw = (method, path, body, opts) => send(method, path, body, opts);

// A raw frame (docs/API.md 6.3): RGBA8, rows top-down, size in the X-OKPhotos-* headers.
// Returns {width, height, pixels, seq, scale} where pixels can be wrapped in an ImageData as it is.
export async function apiFrame(method, path, body, opts = {}) {
  const res = await send(method, path, body, opts);
  const width = Number(res.headers.get("X-OKPhotos-Width"));
  const height = Number(res.headers.get("X-OKPhotos-Height"));
  const format = res.headers.get("X-OKPhotos-Format");
  const pixels = new Uint8ClampedArray(await res.arrayBuffer());
  if (format !== "rgba8" || !(width > 0) || !(height > 0) || pixels.length !== width * height * 4) {
    throw new ApiError("The daemon returned a malformed frame.", {status: res.status, code: "bad_frame"});
  }
  const seq = res.headers.get("X-OKPhotos-Seq");
  const scale = res.headers.get("X-OKPhotos-Scale");
  return {width, height, pixels, seq: seq === null ? null : Number(seq), scale: scale === null ? null : Number(scale)};
}

// Query strings: query({folder: 3, flag: ["pick", "none"], q: ""}) → "?folder=3&flag=pick%2Cnone".
// null, undefined and "" are skipped; arrays become comma lists (API.md 3.1). camera and lens
// values escape "," and "\" as the filter grammar requires.
export function query(params) {
  const sp = new URLSearchParams();
  for (const [k, v] of Object.entries(params || {})) {
    if (v == null || v === "" || (Array.isArray(v) && !v.length)) continue;
    if (Array.isArray(v)) {
      const esc = k === "camera" || k === "lens" ? (s) => String(s).replace(/\\/g, "\\\\").replace(/,/g, "\\,") : String;
      sp.set(k, v.map(esc).join(","));
    } else if (typeof v === "boolean") sp.set(k, v ? "1" : "0");
    else sp.set(k, String(v));
  }
  const s = sp.toString();
  return s ? `?${s}` : "";
}

// Image URLs (API.md 5 and 7). Under the mock they are blob: URLs of synthetic placeholders.
export const img = (path) => backend.imageURL(path);
export const thumbURL = (asset) => img(`/img/thumb/${asset.sha}/${asset.edit_rev}`);
export const previewURL = (asset) => img(`/img/preview/${asset.sha}/${asset.edit_rev}`);
export const embeddedURL = (asset) => img(`/img/embedded/${asset.sha}`);
export const scanThumbURL = (scanId, index) => img(`/img/scan/${encodeURIComponent(scanId)}/${index}`);

// Jobs (API.md 2.3).
export const cancelJob = (id) => post(`/api/jobs/${encodeURIComponent(id)}/cancel`, {}, {expect: ["job_finished"]});
