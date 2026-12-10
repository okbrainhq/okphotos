// api.js - the one place the UI talks to the daemon (docs/API.md).
//
// Every request carries "X-OKPhotos: 1" (required for anything but GET, sent always), never
// sends credentials and never uses the HTTP cache.

export const HEADER = "X-OKPhotos";

export class ApiError extends Error {
  constructor(message, {status = 0, code = "network", data = null} = {}) {
    super(message);
    this.name = "ApiError";
    this.status = status; // HTTP status, 0 when the daemon could not be reached
    this.code = code;     // the "error" member of the response (docs/API.md section 11)
    this.data = data;     // the whole error object: param, field and other extras
  }
}

async function send(method, path, body, signal) {
  const init = {method, headers: {[HEADER]: "1"}, credentials: "omit", cache: "no-store", signal};
  if (body !== undefined) {
    init.headers["Content-Type"] = "application/json";
    init.body = JSON.stringify(body);
  }
  let res;
  try {
    res = await fetch(path, init);
  } catch (err) {
    if (err?.name === "AbortError") throw err;
    throw new ApiError("Could not reach the OKPhotos daemon.");
  }
  if (!res.ok) {
    const data = await res.json().catch(() => null);
    throw new ApiError(data?.message || `Request failed (${res.status}).`,
      {status: res.status, code: data?.error || "http_error", data});
  }
  return res;
}

// JSON request and response. `body` is sent as a JSON object when given.
export async function api(method, path, body, {signal} = {}) {
  return (await send(method, path, body, signal)).json();
}

// A raw frame (docs/API.md 6.3): RGBA8, rows top-down, size in the X-OKPhotos-* headers.
// Returns {width, height, pixels} where pixels can be wrapped in an ImageData as it is.
export async function apiFrame(method, path, body, {signal} = {}) {
  const res = await send(method, path, body, signal);
  const width = Number(res.headers.get("X-OKPhotos-Width"));
  const height = Number(res.headers.get("X-OKPhotos-Height"));
  const format = res.headers.get("X-OKPhotos-Format");
  const pixels = new Uint8ClampedArray(await res.arrayBuffer());
  if (format !== "rgba8" || !(width > 0) || !(height > 0) || pixels.length !== width * height * 4) {
    throw new ApiError("The daemon returned a malformed frame.", {status: res.status, code: "bad_frame"});
  }
  return {width, height, pixels, seq: res.headers.get("X-OKPhotos-Seq")};
}
