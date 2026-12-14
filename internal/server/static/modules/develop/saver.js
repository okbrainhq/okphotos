// modules/develop/saver.js - saves the edit of the open photo with a debounce through
// PUT /api/assets/{id}/edit (API.md 6.1). Pure: the transport is injected; unit-tested.
//
//   const saver = createSaver({put, rev: 3, stored: {...}|null, onState});
//   saver.set(doc, label)   doc: canonical params, or null to remove the stored edit (Reset)
//   await saver.flush()     send now and wait (leaving the photo or the module)
//
// Revision rule: every PUT carries base_rev = the edit_rev the client last saw. A 409
// edit_conflict means somebody else (another tab, a paste or a sync from the Library) changed the
// edit since: the user's current state is what they see and are working on, so it is written on
// top of the new revision and `onConflict` lets the UI say so (and offer theirs). Any other
// failure leaves the state "error" and is retried with a backoff; nothing is dropped.
//
// States: "saved" (server has the current state), "pending" (waiting for the debounce),
// "saving", "error". onState(state, info) fires on every change.

import {clampEditLabel} from "./schema.js";

const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
const RETRY = [1000, 3000, 8000, 20000];

export function createSaver({put, rev = 0, stored = null, debounce = 400, onState = null, onSaved = null, onConflict = null, onError = null,
  setTimer = (fn, ms) => setTimeout(fn, ms), clearTimer = (t) => clearTimeout(t)}) {
  let base = rev;
  let savedDoc = stored;
  let target = null;          // {doc, label} the user wants stored; null = nothing to do
  let timer = 0;
  let running = null;         // promise of the PUT in flight
  let state = "saved";
  let attempts = 0;
  let lastError = null;
  let closed = false;

  const setState = (s, info = null) => {
    if (s === state && !info) return;
    state = s;
    onState?.(s, info);
  };

  function set(doc, label = "Edit") {
    if (closed) return;
    target = {doc, label: clampEditLabel(label)};
    clearTimer(timer);
    timer = 0;
    if (!running && same(doc, savedDoc)) { target = null; attempts = 0; setState("saved"); return; }
    if (!running) setState("pending");
    timer = setTimer(() => { timer = 0; run(); }, debounce);
  }

  async function run() {
    if (running) { await running.catch(() => {}); if (running) return running; }
    if (!target) return null;
    const job = target;
    if (same(job.doc, savedDoc)) { target = null; setState("saved"); return null; }
    setState("saving");
    running = (async () => {
      try {
        const res = await put({params: job.doc, base_rev: base, label: job.label});
        base = res.edit_rev;
        savedDoc = res.params;
        attempts = 0;
        lastError = null;
        onSaved?.(res);
        if (target === job) { target = null; setState("saved"); }
        // A newer state arrived meanwhile: its own timer (or flush) sends it.
        else if (target && !timer) timer = setTimer(() => { timer = 0; run(); }, debounce);
        else setState("pending");
      } catch (err) {
        if (err?.code === "edit_conflict" && err.data && typeof err.data.edit_rev === "number") {
          base = err.data.edit_rev;
          savedDoc = err.data.params ?? null;
          onConflict?.(err.data);
          if (target && !timer) timer = setTimer(() => { timer = 0; run(); }, 0);
          return;
        }
        lastError = err;
        onError?.(err);
        setState("error", {error: err});
        // A rejected document (bad_params) or a photo that cannot be developed will not get
        // better by retrying; anything else (offline daemon, 5xx) is retried.
        const fatal = err?.code === "bad_params" || err?.code === "unsupported_file" || err?.code === "asset_not_found" || err?.code === "bad_request";
        if (!fatal && !closed && !timer) {
          const delay = RETRY[Math.min(attempts, RETRY.length - 1)];
          attempts++;
          timer = setTimer(() => { timer = 0; run(); }, delay);
        }
        throw err;
      } finally {
        running = null;
      }
    })();
    return running.catch(() => null);
  }

  return {
    set,
    get state() { return state; },
    get rev() { return base; },
    get stored() { return savedDoc; },
    get dirty() { return !!target || !!running; },
    get error() { return lastError; },
    // Adopt a revision seen elsewhere (an `assets` event, a reload) without writing.
    adopt(rev, doc) { base = rev; savedDoc = doc; if (target && same(target.doc, doc)) { target = null; clearTimer(timer); timer = 0; setState("saved"); } },
    async flush() {
      clearTimer(timer);
      timer = 0;
      for (let i = 0; i < 3 && (target || running); i++) {
        if (running) await running.catch(() => {});
        if (target) await run();
      }
      return state;
    },
    // The request to send synchronously at page unload (keepalive), or null when clean.
    pendingBody() { return target && !same(target.doc, savedDoc) ? {params: target.doc, base_rev: base, label: target.label} : null; },
    close() { closed = true; clearTimer(timer); timer = 0; },
  };
}
