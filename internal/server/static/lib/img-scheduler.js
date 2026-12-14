// lib/img-scheduler.js - bounded viewport-first image request scheduler and optional
// daemon-side preview-warm viewport hint controller (shared by Library grid/views and
// both Library and Develop filmstrips).
//
// Plain ES module with no top-level DOM dependencies so it is unit-tested directly under Node.

export const DEFAULT_IMAGE_CONCURRENCY = 4;
export const STRIP_IMAGE_CONCURRENCY = 3;
export const WARM_ENDPOINT = "/api/storage/previews/warm";
export const MAX_WARM_IDS = 64;
export const DEFAULT_WARM_DEBOUNCE_MS = 75;
export const DEFAULT_WARM_TTL_MS = 15000;
export const DEFAULT_LOUPE_DWELL_MS = 90;

const WARM_CACHE_MAX = 2000;

const defaultNow = () => (typeof globalThis.performance?.now === "function" ? globalThis.performance.now() : Date.now());
const defaultSetTimer = (fn, ms) => globalThis.setTimeout(fn, ms);
const defaultClearTimer = (id) => globalThis.clearTimeout(id);

function defaultAttach(img, url, {fetchPriority = "auto", onLoad, onError}) {
  if (!img) return;
  img.onload = onLoad;
  img.onerror = onError;
  if ("fetchPriority" in img) {
    try { img.fetchPriority = fetchPriority; } catch { /* ignore unsupported */ }
  }
  img.src = url;
}

function defaultClearHandlers(img) {
  if (!img) return;
  img.onload = null;
  img.onerror = null;
}

function defaultDetach(img) {
  if (!img) return;
  defaultClearHandlers(img);
  if (typeof img.removeAttribute === "function") img.removeAttribute("src");
  else if ("src" in img) img.src = "";
}

// Normalises candidate asset ids to at most `limit` unique positive safe integers, preserving
// caller priority order.
export function normalizeWarmIds(ids, limit = MAX_WARM_IDS) {
  const out = [];
  if (!ids) return out;
  const seen = new Set();
  for (const raw of ids) {
    const id = typeof raw === "number" ? raw : Number(raw);
    if (!Number.isSafeInteger(id) || id <= 0 || seen.has(id)) continue;
    seen.add(id);
    out.push(id);
    if (out.length >= limit) break;
  }
  return out;
}

// Priority ordering for a 1D strip window [first..last]: when `focusIndex` is inside the range,
// emit outward from focus (focus, focus+1, focus-1, focus+2, ...); otherwise left-to-right.
export function stripPriorityIndices(first, last, focusIndex = -1) {
  if (last < first) return [];
  if (focusIndex < first || focusIndex > last) {
    const out = [];
    for (let i = first; i <= last; i++) out.push(i);
    return out;
  }
  const out = [focusIndex];
  for (let d = 1; focusIndex - d >= first || focusIndex + d <= last; d++) {
    if (focusIndex + d <= last) out.push(focusIndex + d);
    if (focusIndex - d >= first) out.push(focusIndex - d);
  }
  return out;
}

// Returns true only when GET /api/status (or SSE hello) reports a configured, online previews root.
// Returns false when status is unknown, no library exists, no previews root is reported, or its
// path/state is unset, offline, stalled or foreign.
export function isPreviewRootConfigured(status) {
  const lib = status?.library;
  if (!lib) return false;
  if (Array.isArray(lib.roots)) {
    const root = lib.roots.find((r) => r?.role === "previews");
    if (root) return Boolean(root.path) && (root.state == null || root.state === "online");
  }
  const alt = lib.previews_root ?? lib.previews;
  if (alt && typeof alt === "object") {
    return Boolean(alt.path) && (alt.state == null || alt.state === "online");
  }
  return false;
}

// Bounded priority scheduler for <img> elements.
// - Lower `priority` runs first (e.g. 0 = visible in viewport, 1 = near/overscan).
// - Lower `order` breaks ties within the same priority tier.
// - Strictly bounds in-flight requests to `maxConcurrent` so HTTP/1.1 catalog/API requests are not starved.
// - Higher priority tiers preempt lower priority in-flight requests (returning preempted tiles to the queue).
// - Cancels recycled/obsolete targets immediately and guards load/error callbacks with a per-attempt token
//   so stale completions never paint into a recycled tile.
export function createImageScheduler({
  maxConcurrent = DEFAULT_IMAGE_CONCURRENCY,
  attach = defaultAttach,
  detach = defaultDetach,
  clearHandlers = defaultClearHandlers,
} = {}) {
  const cap = Math.max(1, Math.floor(Number(maxConcurrent) || DEFAULT_IMAGE_CONCURRENCY));
  const entries = new Map();  // target -> entry
  const queued = new Map();   // target -> entry (state === "queued")
  const inFlight = new Map(); // target -> entry (state === "loading")
  let paused = false;
  let batchDepth = 0;
  let seq = 0;
  let attemptSeq = 0;
  const stats = {
    loads: 0,
    completed: 0,
    errors: 0,
    cancelled: 0,
    preempted: 0,
    staleIgnored: 0,
    maxInFlight: 0,
  };

  function startEntry(entry) {
    const target = entry.target;
    queued.delete(target);
    const attempt = ++attemptSeq;
    entry.attempt = attempt;
    entry.state = "loading";
    entry.settled = false;
    inFlight.set(target, entry);
    stats.loads++;
    if (inFlight.size > stats.maxInFlight) stats.maxInFlight = inFlight.size;

    const finish = (ok) => {
      if (entry.settled || entry.attempt !== attempt || entries.get(target) !== entry) {
        stats.staleIgnored++;
        return;
      }
      entry.settled = true;
      clearHandlers(target);
      if (inFlight.get(target) === entry) inFlight.delete(target);
      const cb = ok ? entry.onLoad : entry.onError;
      entry.onLoad = null;
      entry.onError = null;
      if (ok) {
        entry.state = "loaded";
        stats.completed++;
        cb?.(target, entry.url);
      } else {
        entry.state = "error";
        stats.errors++;
        cb?.(target, entry.url);
      }
      pump();
    };

    const fetchPriority = entry.fetchPriority || (entry.priority === 0 ? "auto" : "low");
    attach(target, entry.url, {
      priority: entry.priority,
      fetchPriority,
      onLoad: () => finish(true),
      onError: () => finish(false),
    });
  }

  function bestQueued() {
    let best = null;
    for (const e of queued.values()) {
      if (!best || e.priority < best.priority || (e.priority === best.priority && (e.order < best.order || (e.order === best.order && e.seq < best.seq)))) {
        best = e;
      }
    }
    return best;
  }

  function worstInFlight() {
    let worst = null;
    for (const e of inFlight.values()) {
      if (!worst || e.priority > worst.priority || (e.priority === worst.priority && (e.order > worst.order || (e.order === worst.order && e.seq > worst.seq)))) {
        worst = e;
      }
    }
    return worst;
  }

  function pump() {
    if (paused || batchDepth > 0 || !queued.size) return;
    while (inFlight.size < cap && queued.size > 0) {
      const next = bestQueued();
      if (!next) break;
      startEntry(next);
    }
    // Preempt lower-priority in-flight requests when higher-priority tiles are waiting.
    while (inFlight.size >= cap && queued.size > 0) {
      const next = bestQueued();
      const victim = worstInFlight();
      if (!next || !victim || next.priority >= victim.priority) break;
      victim.settled = true;
      victim.attempt = 0;
      inFlight.delete(victim.target);
      detach(victim.target);
      stats.cancelled++;
      stats.preempted++;
      victim.state = "queued";
      queued.set(victim.target, victim);
      startEntry(next);
    }
  }

  function cancel(target) {
    const entry = entries.get(target);
    if (!entry) return false;
    const wasLoading = entry.state === "loading";
    entries.delete(target);
    queued.delete(target);
    inFlight.delete(target);
    entry.settled = true;
    entry.attempt = 0;
    if (wasLoading) stats.cancelled++;
    detach(target);
    if (wasLoading && !paused && batchDepth === 0) pump();
    return wasLoading;
  }

  function schedule(target, {url, priority = 0, order = 0, fetchPriority = null, onLoad = null, onError = null} = {}) {
    if (!target) return;
    if (!url) {
      cancel(target);
      return;
    }
    const existing = entries.get(target);
    if (existing && existing.url === url) {
      existing.priority = priority;
      existing.order = order;
      existing.fetchPriority = fetchPriority;
      existing.onLoad = onLoad;
      existing.onError = onError;
      if (existing.state === "queued" && !paused && batchDepth === 0) pump();
      return;
    }
    if (existing) {
      const wasLoading = existing.state === "loading";
      entries.delete(target);
      queued.delete(target);
      inFlight.delete(target);
      existing.settled = true;
      existing.attempt = 0;
      if (wasLoading) stats.cancelled++;
      detach(target);
    }
    const entry = {
      target,
      url,
      priority,
      order,
      fetchPriority,
      onLoad,
      onError,
      state: "queued",
      seq: ++seq,
      attempt: 0,
      settled: false,
    };
    entries.set(target, entry);
    queued.set(target, entry);
    if (!paused && batchDepth === 0) pump();
  }

  function setPaused(next) {
    const flag = Boolean(next);
    if (paused === flag) return;
    paused = flag;
    if (!paused && batchDepth === 0) pump();
  }

  function batch(fn) {
    batchDepth++;
    try {
      return fn();
    } finally {
      batchDepth--;
      if (batchDepth === 0 && !paused) pump();
    }
  }

  // Cancels all queued and in-flight requests while keeping already-loaded images intact.
  function cancelPending() {
    for (const entry of [...queued.values()]) {
      entries.delete(entry.target);
      queued.delete(entry.target);
      entry.settled = true;
      entry.attempt = 0;
    }
    for (const entry of [...inFlight.values()]) {
      entries.delete(entry.target);
      inFlight.delete(entry.target);
      entry.settled = true;
      entry.attempt = 0;
      stats.cancelled++;
      detach(entry.target);
    }
  }

  // Cancels every tracked target (queued, in-flight and loaded).
  function clear() {
    for (const entry of [...entries.values()]) {
      if (entry.state === "loading") stats.cancelled++;
      entry.settled = true;
      entry.attempt = 0;
      detach(entry.target);
    }
    entries.clear();
    queued.clear();
    inFlight.clear();
  }

  return {
    schedule,
    cancel,
    batch,
    pump,
    setPaused,
    cancelPending,
    clear,
    get paused() { return paused; },
    get inFlightCount() { return inFlight.size; },
    get queuedCount() { return queued.size; },
    get maxConcurrent() { return cap; },
    has(target) { return entries.has(target); },
    urlOf(target) { return entries.get(target)?.url ?? null; },
    stateOf(target) { return entries.get(target)?.state ?? null; },
    stats: () => ({
      ...stats,
      inFlight: inFlight.size,
      queued: queued.size,
      tracked: entries.size,
      maxConcurrent: cap,
    }),
  };
}

// Optional daemon-side viewport warmup hint controller:
// POST /api/storage/previews/warm {"ids": [...up to 64 numeric visible asset IDs in priority order]}
// - Uses the existing authenticated api.js request pattern (X-OKPhotos: 1, quiet: true).
// - Never blocks image loading; errors are swallowed silently.
// - Skips requests while preview root is known unconfigured (enabled() === false).
// - Permanently backs off if server responds 404/405/501 (unsupported endpoint).
// - Debounces incremental scroll updates, dedupes recently warmed/in-flight ids,
//   and aborts outdated in-flight hint fetches when the viewport moves or tears down.
export function createPreviewWarmup({
  api = null,
  enabled = () => false,
  debounceMs = DEFAULT_WARM_DEBOUNCE_MS,
  ttlMs = DEFAULT_WARM_TTL_MS,
  maxIds = MAX_WARM_IDS,
  now = defaultNow,
  setTimer = defaultSetTimer,
  clearTimer = defaultClearTimer,
} = {}) {
  const sendRequest = typeof api?.raw === "function"
    ? (ids, signal) => api.raw("POST", WARM_ENDPOINT, {ids}, {quiet: true, signal})
    : typeof api?.post === "function"
      ? (ids, signal) => api.post(WARM_ENDPOINT, {ids}, {quiet: true, signal})
      : null;

  const warmed = new Map(); // id -> timestamp of successful completion
  let timer = 0;
  let pendingIds = null;
  let lastViewportIds = [];
  let inFlightCtl = null;
  let inFlightKey = "";
  let unsupported = false;
  let disposed = false;
  const stats = {
    sent: 0,
    completed: 0,
    aborted: 0,
    deduped: 0,
    skippedDisabled: 0,
    skippedUnsupported: 0,
    failed: 0,
  };

  function isFresh(id, t) {
    const at = warmed.get(id);
    if (at === undefined) return false;
    if (t - at <= ttlMs) return true;
    warmed.delete(id);
    return false;
  }

  function recordWarmed(ids, t) {
    for (const id of ids) {
      warmed.delete(id);
      warmed.set(id, t);
    }
    if (warmed.size > WARM_CACHE_MAX) {
      let drop = warmed.size - Math.floor(WARM_CACHE_MAX * 0.85);
      for (const k of warmed.keys()) {
        if (drop-- <= 0) break;
        warmed.delete(k);
      }
    }
  }

  function abortInFlight() {
    if (!inFlightCtl) return false;
    const ctl = inFlightCtl;
    inFlightCtl = null;
    inFlightKey = "";
    stats.aborted++;
    try { ctl.abort(); } catch { /* ignore */ }
    return true;
  }

  function clearPendingTimer() {
    if (timer) {
      clearTimer(timer);
      timer = 0;
    }
    pendingIds = null;
  }

  function dispatch(rawIds) {
    if (disposed || !sendRequest) return false;
    if (unsupported) {
      stats.skippedUnsupported++;
      return false;
    }
    if (!enabled()) {
      stats.skippedDisabled++;
      abortInFlight();
      return false;
    }
    const t = now();
    const ids = rawIds.filter((id) => !isFresh(id, t)).slice(0, maxIds);
    if (!ids.length) {
      stats.deduped++;
      return false;
    }
    const key = ids.join(",");
    if (inFlightCtl && key === inFlightKey) {
      stats.deduped++;
      return false;
    }
    // Outdated in-flight warm hint: abort before starting the newer viewport hint.
    abortInFlight();
    const ctl = new AbortController();
    inFlightCtl = ctl;
    inFlightKey = key;
    stats.sent++;
    const handleFailure = (err) => {
      if (disposed || ctl.signal.aborted || err?.name === "AbortError") return;
      const st = err?.status;
      if (st === 404 || st === 405 || st === 501 || err?.code === "not_implemented" || err?.code === "not_found") {
        unsupported = true;
      }
      stats.failed++;
    };
    const cleanup = () => {
      if (inFlightCtl === ctl) {
        inFlightCtl = null;
        inFlightKey = "";
      }
    };
    let req;
    try {
      req = sendRequest(ids, ctl.signal);
    } catch (err) {
      handleFailure(err);
      cleanup();
      return true;
    }
    Promise.resolve(req)
      .then(async (res) => {
        if (res && typeof res.json === "function") await res.json().catch(() => null);
        if (disposed || ctl.signal.aborted) return;
        recordWarmed(ids, now());
        stats.completed++;
      })
      .catch(handleFailure)
      .finally(cleanup);
    return true;
  }

  function hint(rawIds, {immediate = false} = {}) {
    if (disposed || !sendRequest) return false;
    const ids = normalizeWarmIds(rawIds, maxIds);
    lastViewportIds = ids;
    clearPendingTimer();
    if (!ids.length) {
      abortInFlight();
      return false;
    }
    if (unsupported) {
      stats.skippedUnsupported++;
      return false;
    }
    if (!enabled()) {
      stats.skippedDisabled++;
      abortInFlight();
      return false;
    }
    const t = now();
    const needed = ids.filter((id) => !isFresh(id, t));
    if (!needed.length) {
      stats.deduped++;
      return false;
    }
    const key = needed.join(",");
    if (inFlightCtl && key === inFlightKey) {
      stats.deduped++;
      return false;
    }
    // If an older hint is in-flight for a different viewport, abort it immediately even while debouncing.
    if (inFlightCtl && key !== inFlightKey) abortInFlight();
    if (immediate || debounceMs <= 0) {
      return dispatch(ids);
    }
    pendingIds = ids;
    timer = setTimer(() => {
      const next = pendingIds;
      timer = 0;
      pendingIds = null;
      if (next) dispatch(next);
    }, debounceMs);
    return false;
  }

  function onEnabledChange() {
    if (disposed) return;
    if (!enabled()) {
      clearPendingTimer();
      abortInFlight();
      return;
    }
    if (!unsupported && lastViewportIds.length) {
      hint(lastViewportIds, {immediate: true});
    }
  }

  function invalidate(ids = null) {
    if (ids == null) {
      warmed.clear();
      return;
    }
    for (const id of ids) warmed.delete(Number(id));
  }

  function abort() {
    clearPendingTimer();
    abortInFlight();
  }

  function dispose() {
    disposed = true;
    clearPendingTimer();
    abortInFlight();
    warmed.clear();
    lastViewportIds = [];
  }

  return {
    hint,
    abort,
    invalidate,
    onEnabledChange,
    dispose,
    get unsupported() { return unsupported; },
    get active() { return Boolean(inFlightCtl); },
    stats: () => ({...stats, unsupported, active: Boolean(inFlightCtl), cached: warmed.size}),
  };
}
