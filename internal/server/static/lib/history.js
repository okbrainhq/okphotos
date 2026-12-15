// lib/history.js - global session Undo/Redo engine for non-filesystem photo work across
// Library and Develop. Pure ES module (no DOM dependency: unit-tested under Node in
// tests/ui/history.test.mjs).
//
// Design:
//   - One chronological, bounded session stack shared across Library and Develop (and surviving
//     photo and module switches). Scoped to the active catalog and cleared on catalog change or
//     backup restore / catalog rebuild.
//   - New edits invalidate the redo stack.
//   - Async mutations reserve a chronological slot synchronously (preserving exact order across
//     mixed sync and async actions) and commit once their write succeeds, or cancel on error/no-op.
//   - Undo and Redo execute sequentially on one queue, waiting for earlier pending reservations
//     before stepping. Each executor verifies current state before writing so newer edits are
//     never overwritten: missing/conflicting targets are skipped cleanly, while transient
//     failures keep the step on the stack for retry.
//   - Never touches filesystem/folder/storage/import/export endpoints.
import {canonical, fullParams, clampEditLabel} from "../modules/develop/schema.js";

const MARK_CHUNK = 50000;
const BATCH_CHUNK = 1000;
const EDIT_CONCURRENCY = 6;

// Matches modules/library/model.js catalogKey(status, mode).
export function catalogKey(status, mode = "real") {
  const libId = status?.library?.library_id;
  if (!libId) return null;
  return `${mode || "real"}:${libId}:${status.state_dir || ""}`;
}

export function normalizeEditDoc(doc) {
  return doc == null ? null : canonical(fullParams(doc));
}

export function sameEditDoc(a, b) {
  if (a == null || b == null) return a == null && b == null;
  return JSON.stringify(normalizeEditDoc(a)) === JSON.stringify(normalizeEditDoc(b));
}

export function marksActionLabel(write, count = 1) {
  const w = write || {};
  let base = "Update marks";
  if (w.flag === "pick") base = "Pick";
  else if (w.flag === "reject") base = "Reject";
  else if (w.flag === "none") base = "Clear flag";
  else if (w.rating === 0) base = "Clear stars";
  else if (typeof w.rating === "number") base = `Set ${w.rating} ${w.rating === 1 ? "star" : "stars"}`;
  else if (w.rating_delta > 0) base = "Raise stars";
  else if (w.rating_delta < 0) base = "Lower stars";
  else if (w.label === "none") base = "Clear colour label";
  else if (w.label) base = `Label ${w.label}`;
  return count > 1 ? `${base} (${count} photos)` : base;
}

export async function runPool(items, limit, fn) {
  const list = [...items];
  const results = new Array(list.length);
  let next = 0;
  const workers = Array.from({length: Math.min(limit, list.length)}, async () => {
    while (next < list.length) {
      const i = next++;
      results[i] = await fn(list[i], i);
    }
  });
  await Promise.all(workers);
  return results;
}

export async function fetchAssetsBatch(api, ids) {
  const uniq = [...new Set((ids || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  const map = new Map();
  for (let i = 0; i < uniq.length; i += BATCH_CHUNK) {
    const res = await api.post("/api/assets/batch", {ids: uniq.slice(i, i + BATCH_CHUNK)}, {quiet: true});
    for (const a of res?.items || []) map.set(a.id, a);
  }
  return map;
}

export async function fetchEditsMap(api, ids, {concurrency = EDIT_CONCURRENCY} = {}) {
  const uniq = [...new Set((ids || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  const map = new Map();
  await runPool(uniq, concurrency, async (id) => {
    try {
      const res = await api.get(`/api/assets/${id}/edit`, {quiet: true});
      map.set(id, res);
    } catch (err) {
      if (err?.code === "asset_not_found" || err?.code === "unsupported_file") return;
      throw err;
    }
  });
  return map;
}

export function createGlobalHistory({
  limit = 100,
  coalesceMs = 1500,
  now = () => Date.now(),
  onNotify = null,
} = {}) {
  const undoStack = []; // committed entries and pending reservation slots (oldest -> newest)
  const redoStack = []; // committed undone entries (oldest -> newest)
  const listeners = new Set();
  const hosts = new Map();       // live module bridges: "library", "develop"
  const flushHooks = new Set();  // async (assetId) => void, e.g. Develop orphan savers
  let nextId = 1;
  let clearEpoch = 0;
  let mutationSeq = 0;
  let currentCatalogKey = null;
  let busy = null;               // "undo" | "redo" | null
  let execQueue = Promise.resolve();
  let activeExecPromise = null;  // currently executing undo/redo step (for write ordering)

  function topCommitted(stack) {
    for (let i = stack.length - 1; i >= 0; i--) {
      if (!stack[i].pending) return stack[i];
    }
    return null;
  }

  function committedCount(stack) {
    let n = 0;
    for (const e of stack) if (!e.pending) n++;
    return n;
  }

  function trimStack(stack) {
    let count = committedCount(stack);
    for (let i = 0; i < stack.length && count > limit; ) {
      if (!stack[i].pending) {
        stack.splice(i, 1);
        count--;
      } else {
        i++;
      }
    }
  }

  function state() {
    const u = topCommitted(undoStack);
    const r = topCommitted(redoStack);
    return Object.freeze({
      canUndo: !!u,
      canRedo: !!r,
      undoCount: committedCount(undoStack),
      redoCount: committedCount(redoStack),
      undoLabel: u?.label || null,
      redoLabel: r?.label || null,
      busy,
      catalogKey: currentCatalogKey,
    });
  }

  function emit() {
    const s = state();
    for (const fn of listeners) {
      try { fn(s); } catch (err) { console.error("history subscriber failed", err); }
    }
  }

  function subscribe(fn) {
    listeners.add(fn);
    return () => listeners.delete(fn);
  }

  function registerHost(name, hostObj) {
    hosts.set(name, hostObj);
    return () => {
      if (hosts.get(name) === hostObj) hosts.delete(name);
    };
  }

  function host(name) {
    return hosts.get(name) || null;
  }

  function registerFlushHook(fn) {
    flushHooks.add(fn);
    return () => flushHooks.delete(fn);
  }

  async function flushAsset(assetId) {
    const h = hosts.get("develop");
    if (h?.flushAsset) await h.flushAsset(assetId);
    for (const fn of [...flushHooks]) {
      try { await fn(assetId); } catch { /* best effort */ }
    }
  }

  function canCoalesce(coalesceKey) {
    if (!coalesceKey || redoStack.length > 0) return false;
    const last = undoStack[undoStack.length - 1];
    if (!last || last.pending || last.coalesceKey !== coalesceKey) return false;
    return now() - last.at <= coalesceMs;
  }

  function push(entry) {
    if (!entry || typeof entry.undo !== "function" || typeof entry.redo !== "function") return null;
    const t = now();
    if (entry.coalesceKey && canCoalesce(entry.coalesceKey)) {
      const last = undoStack[undoStack.length - 1];
      if (typeof entry.mergeInto === "function") {
        entry.mergeInto(last, t);
      } else {
        last.label = entry.label;
        last.redo = entry.redo;
        last.at = t;
      }
      mutationSeq++;
      emit();
      return last;
    }
    const item = {
      id: nextId++,
      pending: false,
      kind: entry.kind || "edit",
      label: entry.label || "Edit",
      coalesceKey: entry.coalesceKey || null,
      at: t,
      undo: entry.undo,
      redo: entry.redo,
      meta: entry.meta || null,
    };
    undoStack.push(item);
    redoStack.length = 0;
    mutationSeq++;
    trimStack(undoStack);
    emit();
    return item;
  }

  // Reserve a chronological slot before an async mutation starts. Commit when it succeeds (with
  // real changes), or cancel if it failed or changed nothing.
  function reserve() {
    let done = false;
    let resolveDone;
    const promise = new Promise((resolve) => { resolveDone = resolve; });
    const slot = {
      id: nextId++,
      pending: true,
      epoch: clearEpoch,
      promise,
      resolve: resolveDone,
    };
    undoStack.push(slot);
    return {
      id: slot.id,
      commit(entry) {
        if (done) return null;
        done = true;
        const idx = undoStack.indexOf(slot);
        if (slot.epoch !== clearEpoch || idx < 0 || !entry) {
          if (idx >= 0) undoStack.splice(idx, 1);
          resolveDone();
          return null;
        }
        const item = {
          id: slot.id,
          pending: false,
          kind: entry.kind || "edit",
          label: entry.label || "Edit",
          coalesceKey: entry.coalesceKey || null,
          at: now(),
          undo: entry.undo,
          redo: entry.redo,
          meta: entry.meta || null,
        };
        undoStack[idx] = item;
        redoStack.length = 0;
        mutationSeq++;
        trimStack(undoStack);
        resolveDone();
        emit();
        return item;
      },
      cancel() {
        if (done) return;
        done = true;
        const idx = undoStack.indexOf(slot);
        if (idx >= 0) undoStack.splice(idx, 1);
        resolveDone();
      },
    };
  }

  async function waitPending(maxId = Infinity) {
    for (;;) {
      const waiting = undoStack.filter((e) => e.pending && e.id <= maxId).map((e) => e.promise);
      if (!waiting.length) return;
      await Promise.all(waiting);
    }
  }

  function clear(reason = "manual") {
    clearEpoch++;
    mutationSeq++;
    for (const e of undoStack) if (e.pending) e.resolve();
    undoStack.length = 0;
    redoStack.length = 0;
    emit();
    return reason;
  }

  function setCatalog(nextKey) {
    const key = nextKey || null;
    if (key === currentCatalogKey) return false;
    const had = currentCatalogKey !== null;
    currentCatalogKey = key;
    if (had || key === null) {
      clear("catalog_change");
      return true;
    }
    emit();
    return false;
  }

  function runStep(dir) {
    const barrierId = nextId - 1;
    const run = execQueue.then(async () => {
      await waitPending(barrierId);
      const stack = dir === "undo" ? undoStack : redoStack;
      const other = dir === "undo" ? redoStack : undoStack;
      const entry = topCommitted(stack);
      if (!entry) {
        onNotify?.({
          kind: "info",
          id: "global-history",
          title: dir === "undo" ? "Nothing to undo" : "Nothing to redo",
          timeout: 1600,
        });
        return {status: "empty"};
      }
      const startEpoch = clearEpoch;
      const startMutationSeq = mutationSeq;
      busy = dir;
      emit();

      let resolveOp;
      activeExecPromise = new Promise((resolve) => { resolveOp = resolve; });
      let res;
      try {
        res = await (dir === "undo" ? entry.undo() : entry.redo());
      } catch (err) {
        res = {status: "failed", error: err, message: err?.message || String(err)};
      } finally {
        busy = null;
        activeExecPromise = null;
        resolveOp();
      }

      if (clearEpoch !== startEpoch) {
        emit();
        return {status: "cleared"};
      }

      const status = res?.status || "applied";
      const idx = stack.indexOf(entry);
      const verb = dir === "undo" ? "Undid" : "Redid";
      const verbLower = dir === "undo" ? "undo" : "redo";
      const verbTitle = dir === "undo" ? "Undo" : "Redo";

      if (status === "applied" || status === "partial") {
        if (idx >= 0) stack.splice(idx, 1);
        if (dir === "undo") {
          // A brand-new edit committed while undo was running invalidates redo.
          if (mutationSeq === startMutationSeq) {
            other.push(entry);
            trimStack(other);
          }
        } else {
          if (mutationSeq === startMutationSeq) {
            other.push(entry);
            trimStack(other);
          }
        }
        if (!(status === "applied" && res?.silent)) {
          onNotify?.({
            kind: status === "partial" ? "warn" : "info",
            id: "global-history",
            title: res?.title || `${verb}: ${entry.label}`,
            message: res?.message || "",
            timeout: status === "partial" ? 3200 : 2200,
          });
        }
      } else if (status === "skipped") {
        // Remove stale/conflicting entry so it never deadlocks earlier steps behind it.
        if (idx >= 0) stack.splice(idx, 1);
        onNotify?.({
          kind: "warn",
          id: "global-history",
          title: res?.title || `Skipped ${verbLower}: ${entry.label}`,
          message: res?.message || "Newer edits exist or the photo is no longer available.",
          timeout: 3200,
        });
      } else {
        // Keep entry (or narrowed retry entry) on the stack so the user can retry after failure.
        if (res?.retryEntry && idx >= 0) {
          stack[idx] = {
            ...entry,
            ...res.retryEntry,
            id: entry.id,
            pending: false,
            at: entry.at,
          };
        }
        onNotify?.({
          kind: "error",
          id: "global-history",
          title: res?.title || `${verbTitle} failed: ${entry.label}`,
          message: res?.message || res?.error?.message || "Could not complete the operation. Try again.",
          timeout: 4000,
        });
      }
      emit();
      return {status, entry: {kind: entry.kind, label: entry.label}, ...res};
    });
    execQueue = run.catch(() => null);
    return run;
  }

  return {
    reserve,
    push,
    canCoalesce,
    undo: () => runStep("undo"),
    redo: () => runStep("redo"),
    clear,
    setCatalog,
    state,
    subscribe,
    registerHost,
    host,
    registerFlushHook,
    flushAsset,
    currentOp: () => activeExecPromise || Promise.resolve(),
    async settled() {
      await waitPending();
      await execQueue;
      await waitPending();
    },
    peekUndo: () => {
      const e = topCommitted(undoStack);
      return e ? {kind: e.kind, label: e.label, meta: e.meta} : null;
    },
    peekRedo: () => {
      const e = topCommitted(redoStack);
      return e ? {kind: e.kind, label: e.label, meta: e.meta} : null;
    },
    entries: () => ({
      undo: undoStack.filter((e) => !e.pending).map((e) => ({kind: e.kind, label: e.label, meta: e.meta})),
      redo: redoStack.filter((e) => !e.pending).map((e) => ({kind: e.kind, label: e.label, meta: e.meta})),
    }),
    get canUndo() { return !!topCommitted(undoStack); },
    get canRedo() { return !!topCommitted(redoStack); },
    get undoCount() { return committedCount(undoStack); },
    get redoCount() { return committedCount(redoStack); },
    get busy() { return busy; },
    get catalogKey() { return currentCatalogKey; },
  };
}

// ---- action entry factories --------------------------------------------------------------------

// Marks (flags, ratings, color labels) on 1..N assets (POST /api/assets/marks).
export function createMarksEntry({api, history, label, before, after}) {
  const beforeList = before.map((x) => ({id: x.id, rating: x.rating, flag: x.flag, label: x.label}));
  const afterList = after.map((x) => ({id: x.id, rating: x.rating, flag: x.flag, label: x.label}));
  const beforeById = new Map(beforeList.map((x) => [x.id, x]));
  const afterById = new Map(afterList.map((x) => [x.id, x]));

  async function apply(direction) {
    const expected = direction === "undo" ? afterById : beforeById;
    const targets = direction === "undo" ? beforeList : afterList;
    const current = await fetchAssetsBatch(api, targets.map((t) => t.id));
    const toApply = [];
    let skippedMissing = 0;
    let skippedConflict = 0;
    for (const t of targets) {
      const cur = current.get(t.id);
      const exp = expected.get(t.id);
      if (!cur || cur.trashed_at) { skippedMissing++; continue; }
      if (cur.rating !== exp.rating || cur.flag !== exp.flag || cur.label !== exp.label) {
        skippedConflict++;
        continue;
      }
      toApply.push(t);
    }
    if (!toApply.length) {
      return {
        status: "skipped",
        skipped: targets.length,
        message: skippedConflict
          ? "Newer mark changes exist; skipped to avoid overwriting them."
          : "Photo is no longer available.",
      };
    }

    const settled = [];
    const failedIds = new Set();
    let lastError = null;
    for (let i = 0; i < toApply.length; i += MARK_CHUNK) {
      const chunk = toApply.slice(i, i + MARK_CHUNK);
      try {
        const res = await api.post("/api/assets/marks", {items: chunk}, {quiet: true});
        if (Array.isArray(res?.assets)) settled.push(...res.assets);
      } catch (err) {
        lastError = err;
        for (const it of chunk) failedIds.add(it.id);
      }
    }
    if (settled.length) history.host("library")?.onMarksApplied?.(settled);
    if (failedIds.size) {
      if (settled.length) {
        const retryBefore = beforeList.filter((x) => failedIds.has(x.id));
        const retryAfter = afterList.filter((x) => failedIds.has(x.id));
        return {
          status: "failed",
          error: lastError,
          applied: settled.length,
          failed: failedIds.size,
          retryEntry: createMarksEntry({api, history, label, before: retryBefore, after: retryAfter}),
          message: `Updated ${settled.length} photo${settled.length === 1 ? "" : "s"}, ${failedIds.size} failed. Retry to finish.`,
        };
      }
      return {status: "failed", error: lastError};
    }
    const skipped = skippedMissing + skippedConflict;
    if (skipped > 0) {
      const verb = direction === "undo" ? "Undid" : "Redid";
      return {
        status: "partial",
        applied: settled.length,
        skipped,
        title: `${verb}: ${label} (${settled.length} of ${targets.length})`,
        message: `${skipped} ${skipped === 1 ? "photo" : "photos"} skipped (newer edits or unavailable).`,
      };
    }
    return {status: "applied", applied: settled.length};
  }

  return {
    kind: "marks",
    label,
    meta: {ids: beforeList.map((x) => x.id)},
    undo: () => apply("undo"),
    redo: () => apply("redo"),
  };
}

// Keyword membership add/remove (POST /api/assets/keywords).
// Looks up keyword by name so removing the last use (which deletes the keyword row in SQLite)
// and re-adding it cleanly handles regenerated keyword IDs.
export function createKeywordsEntry({api, history, op, keywordName, assetIds}) {
  const ids = [...new Set((assetIds || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  const countSuffix = ids.length > 1 ? ` (${ids.length} photos)` : "";
  const label = op === "add"
    ? `Add keyword “${keywordName}”${countSuffix}`
    : `Remove keyword “${keywordName}”${countSuffix}`;

  async function apply(wantOp, direction) {
    const current = await fetchAssetsBatch(api, ids);
    const liveIds = [];
    let skippedMissing = 0;
    for (const id of ids) {
      const cur = current.get(id);
      if (!cur || cur.trashed_at) skippedMissing++;
      else liveIds.push(id);
    }
    if (!liveIds.length) {
      return {status: "skipped", skipped: ids.length, message: "Photo is no longer available."};
    }

    const kwRes = await api.get("/api/keywords", {quiet: true});
    const needle = String(keywordName).toLowerCase();
    const existing = (kwRes?.keywords || []).find((k) => String(k.name).toLowerCase() === needle) || null;
    let memberSet = new Set();
    if (existing) {
      const idsRes = await api.get(`/api/assets/ids?keyword=${existing.id}&stacks=expand`, {quiet: true});
      memberSet = new Set(idsRes?.ids || []);
    }

    let toApply;
    if (wantOp === "remove") {
      if (!existing) {
        return {
          status: "skipped",
          skipped: ids.length,
          message: `Keyword “${keywordName}” was already removed.`,
        };
      }
      toApply = liveIds.filter((id) => memberSet.has(id));
    } else {
      toApply = liveIds.filter((id) => !memberSet.has(id));
    }
    const skippedConflict = liveIds.length - toApply.length;
    if (!toApply.length) {
      return {
        status: "skipped",
        skipped: ids.length,
        message: "Newer keyword changes exist; skipped to avoid overwriting them.",
      };
    }

    const applied = [];
    const failed = [];
    let lastError = null;
    for (let i = 0; i < toApply.length; i += MARK_CHUNK) {
      const chunk = toApply.slice(i, i + MARK_CHUNK);
      const body = wantOp === "add" ? {ids: chunk, add: [keywordName]} : {ids: chunk, remove: [existing.id]};
      try {
        await api.post("/api/assets/keywords", body, {quiet: true});
        applied.push(...chunk);
      } catch (err) {
        lastError = err;
        failed.push(...chunk);
      }
    }
    if (applied.length) history.host("library")?.onKeywordsChanged?.(applied);
    if (failed.length) {
      if (applied.length) {
        return {
          status: "failed",
          error: lastError,
          applied: applied.length,
          failed: failed.length,
          retryEntry: createKeywordsEntry({api, history, op, keywordName, assetIds: failed}),
          message: `Updated ${applied.length} photo${applied.length === 1 ? "" : "s"}, ${failed.length} failed. Retry to finish.`,
        };
      }
      return {status: "failed", error: lastError};
    }
    const skipped = skippedMissing + skippedConflict;
    if (skipped > 0) {
      const verb = direction === "undo" ? "Undid" : "Redid";
      return {
        status: "partial",
        applied: applied.length,
        skipped,
        title: `${verb}: ${label} (${applied.length} of ${ids.length})`,
        message: `${skipped} ${skipped === 1 ? "photo" : "photos"} skipped (newer edits or unavailable).`,
      };
    }
    return {status: "applied", applied: applied.length};
  }

  return {
    kind: "keywords",
    label,
    meta: {op, keywordName, ids},
    undo: () => apply(op === "add" ? "remove" : "add", "undo"),
    redo: () => apply(op, "redo"),
  };
}

// Manual collection membership change (POST /api/collections/{id}/assets).
export function createCollectionEntry({api, history, collectionId, collectionName, addedIds = [], removedIds = []}) {
  const added = [...new Set((addedIds || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  const removed = [...new Set((removedIds || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  let label;
  if (added.length && !removed.length) {
    label = added.length === 1 ? `Add to “${collectionName}”` : `Add ${added.length} photos to “${collectionName}”`;
  } else if (removed.length && !added.length) {
    label = removed.length === 1 ? `Remove from “${collectionName}”` : `Remove ${removed.length} photos from “${collectionName}”`;
  } else {
    label = `Update “${collectionName}” (${added.length + removed.length} photos)`;
  }

  async function apply(wantAdd, wantRemove, direction) {
    const colRes = await api.get("/api/collections", {quiet: true});
    const exists = (colRes?.collections || []).some((c) => c.id === collectionId);
    if (!exists) {
      return {
        status: "skipped",
        skipped: wantAdd.length + wantRemove.length,
        message: `Collection “${collectionName}” no longer exists.`,
      };
    }

    const allIds = [...new Set([...wantAdd, ...wantRemove])];
    const current = await fetchAssetsBatch(api, allIds);
    const liveAdd = [];
    const liveRemove = [];
    let skippedMissing = 0;
    for (const id of wantAdd) {
      const cur = current.get(id);
      if (!cur || cur.trashed_at) skippedMissing++;
      else liveAdd.push(id);
    }
    for (const id of wantRemove) {
      const cur = current.get(id);
      if (!cur || cur.trashed_at) skippedMissing++;
      else liveRemove.push(id);
    }
    if (!liveAdd.length && !liveRemove.length) {
      return {status: "skipped", skipped: allIds.length, message: "Photos are no longer available."};
    }

    const idsRes = await api.get(`/api/assets/ids?collection=${collectionId}&stacks=expand`, {quiet: true});
    const memberSet = new Set(idsRes?.ids || []);
    const toAdd = liveAdd.filter((id) => !memberSet.has(id));
    const toRemove = liveRemove.filter((id) => memberSet.has(id));
    const skippedConflict = (liveAdd.length - toAdd.length) + (liveRemove.length - toRemove.length);
    if (!toAdd.length && !toRemove.length) {
      return {
        status: "skipped",
        skipped: allIds.length,
        message: "Collection membership already changed; skipped to avoid overwriting newer changes.",
      };
    }

    const ops = [];
    for (let i = 0; i < toAdd.length; i += MARK_CHUNK) ops.push({add: toAdd.slice(i, i + MARK_CHUNK)});
    for (let i = 0; i < toRemove.length; i += MARK_CHUNK) ops.push({remove: toRemove.slice(i, i + MARK_CHUNK)});

    const appliedIds = [];
    const failedAdd = [];
    const failedRemove = [];
    let lastError = null;
    for (const body of ops) {
      try {
        await api.post(`/api/collections/${collectionId}/assets`, body, {quiet: true});
        if (body.add) appliedIds.push(...body.add);
        if (body.remove) appliedIds.push(...body.remove);
      } catch (err) {
        lastError = err;
        if (body.add) failedAdd.push(...body.add);
        if (body.remove) failedRemove.push(...body.remove);
      }
    }
    if (appliedIds.length) history.host("library")?.onCollectionChanged?.(collectionId, appliedIds);
    if (failedAdd.length || failedRemove.length) {
      if (appliedIds.length) {
        const retryEntry = direction === "undo"
          ? createCollectionEntry({api, history, collectionId, collectionName, addedIds: failedRemove, removedIds: failedAdd})
          : createCollectionEntry({api, history, collectionId, collectionName, addedIds: failedAdd, removedIds: failedRemove});
        return {
          status: "failed",
          error: lastError,
          applied: appliedIds.length,
          failed: failedAdd.length + failedRemove.length,
          retryEntry,
          message: `Updated ${appliedIds.length} photo${appliedIds.length === 1 ? "" : "s"}, ${failedAdd.length + failedRemove.length} failed. Retry to finish.`,
        };
      }
      return {status: "failed", error: lastError};
    }
    const skipped = skippedMissing + skippedConflict;
    if (skipped > 0) {
      const verb = direction === "undo" ? "Undid" : "Redid";
      return {
        status: "partial",
        applied: appliedIds.length,
        skipped,
        title: `${verb}: ${label} (${appliedIds.length} of ${allIds.length})`,
        message: `${skipped} ${skipped === 1 ? "photo" : "photos"} skipped (newer changes or unavailable).`,
      };
    }
    return {status: "applied", applied: appliedIds.length};
  }

  return {
    kind: "collection",
    label,
    meta: {collectionId, collectionName, addedIds: added, removedIds: removed},
    undo: () => apply(removed, added, "undo"),
    redo: () => apply(added, removed, "redo"),
  };
}

// Temporary session Quick Collection (B, Remove selected, Clear). No server/FS writes.
export function createQuickCollectionEntry({quick, history, action, ids, cleared = false}) {
  const list = [...new Set((ids || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  let label;
  if (cleared) {
    label = `Clear Quick Collection (${list.length} ${list.length === 1 ? "photo" : "photos"})`;
  } else if (action === "add") {
    label = list.length === 1 ? "Add to Quick Collection" : `Add ${list.length} photos to Quick Collection`;
  } else {
    label = list.length === 1 ? "Remove from Quick Collection" : `Remove ${list.length} photos from Quick Collection`;
  }

  function apply(wantAction, direction) {
    const res = wantAction === "add" ? quick.add(list) : quick.remove(list);
    if (!res.changed.length) {
      return {
        status: "skipped",
        skipped: list.length,
        message: "Quick Collection membership already changed.",
      };
    }
    history.host("library")?.onQuickChanged?.(res.changed);
    const skipped = list.length - res.changed.length;
    if (skipped > 0) {
      const verb = direction === "undo" ? "Undid" : "Redid";
      return {
        status: "partial",
        applied: res.changed.length,
        skipped,
        title: `${verb}: ${label} (${res.changed.length} of ${list.length})`,
        message: `${skipped} ${skipped === 1 ? "photo" : "photos"} already matched.`,
      };
    }
    return {status: "applied", applied: res.changed.length};
  }

  return {
    kind: "quick_collection",
    label,
    meta: {action, ids: list, cleared},
    undo: () => apply(action === "add" ? "remove" : "add", "undo"),
    redo: () => apply(action, "redo"),
  };
}

// Shared helper to apply one asset's Develop edit transition (fromDoc -> toDoc), either live in
// the mounted Develop editor or in the background via GET + base_rev PUT.
async function applySingleDevelopTransition({
  api, history, assetId, assetName, label, fromDoc, toDoc, direction,
  localSessionId = null, localTargetIndex = null,
}) {
  const devHost = history.host("develop");
  if (devHost?.applyLiveEdit) {
    const live = devHost.applyLiveEdit({
      assetId, fromDoc, toDoc, label, direction, localSessionId, localTargetIndex,
    });
    if (live) return live;
  }

  await history.flushAsset(assetId);
  let cur;
  try {
    cur = await api.get(`/api/assets/${assetId}/edit`, {quiet: true});
  } catch (err) {
    if (err?.code === "asset_not_found" || err?.code === "unsupported_file") {
      return {status: "skipped", reason: "missing", message: `${assetName} is no longer available to develop.`};
    }
    return {status: "failed", error: err};
  }
  if (!sameEditDoc(cur.params, fromDoc)) {
    return {
      status: "skipped",
      reason: "conflict",
      message: `${assetName} has newer edits; skipped to avoid overwriting them.`,
    };
  }
  const verb = direction === "undo" ? "Undo" : "Redo";
  const saveLabel = clampEditLabel(`${verb}: ${label}`);
  try {
    const putRes = await api.put(`/api/assets/${assetId}/edit`, {
      params: toDoc,
      base_rev: cur.edit_rev,
      label: saveLabel,
    }, {quiet: true, expect: ["edit_conflict"]});
    devHost?.onExternalEditApplied?.(assetId, putRes.edit_rev);
    return {status: "applied", editRev: putRes.edit_rev};
  } catch (err) {
    if (err?.code === "edit_conflict") {
      return {
        status: "skipped",
        reason: "conflict",
        message: `${assetName} was changed concurrently; skipped to avoid overwriting newer edits.`,
      };
    }
    if (err?.code === "asset_not_found" || err?.code === "unsupported_file") {
      return {status: "skipped", reason: "missing", message: `${assetName} is no longer available to develop.`};
    }
    return {status: "failed", error: err};
  }
}

// Single-photo Develop edit (sliders, WB, curve, HSL, crop, rotate, flip, panel/full reset,
// paste, preset, local history jump, saved history restore).
export function createDevelopEditEntry({
  api, history, assetId, assetName = `Photo ${assetId}`, label, before, after,
  coalesceKey = null, localSessionId = null, localBeforeIndex = null, localAfterIndex = null,
}) {
  const data = {
    label,
    before: normalizeEditDoc(before),
    after: normalizeEditDoc(after),
    localSessionId,
    localBeforeIndex,
    localAfterIndex,
  };

  async function apply(direction) {
    const fromDoc = direction === "undo" ? data.after : data.before;
    const toDoc = direction === "undo" ? data.before : data.after;
    const localTargetIndex = direction === "undo" ? data.localBeforeIndex : data.localAfterIndex;
    const res = await applySingleDevelopTransition({
      api, history, assetId, assetName, label: data.label, fromDoc, toDoc, direction,
      localSessionId: data.localSessionId, localTargetIndex,
    });
    if (res.status === "applied") {
      history.host("library")?.onDevelopEditChanged?.([assetId]);
    }
    return res;
  }

  return {
    kind: "develop_edit",
    label: data.label,
    coalesceKey,
    meta: {assetId, assetName, __data: data},
    mergeInto(prev, t) {
      // Preserve prev's original `before` and `localBeforeIndex`; update `after` and `localAfterIndex`.
      if (prev.meta?.__data) {
        prev.meta.__data.after = data.after;
        prev.meta.__data.localAfterIndex = data.localAfterIndex;
        prev.meta.__data.label = data.label;
      }
      prev.label = data.label;
      prev.at = t;
    },
    undo: () => apply("undo"),
    redo: () => apply("redo"),
  };
}

// Batch Develop Sync / Apply preset to selection as ONE chronological step across all affected targets.
export function createDevelopBatchEntry({api, history, label, targets}) {
  const list = (targets || []).map((t) => ({
    id: t.id,
    name: t.name || `Photo ${t.id}`,
    before: normalizeEditDoc(t.before),
    after: normalizeEditDoc(t.after),
  }));

  async function apply(direction) {
    const results = await runPool(list, EDIT_CONCURRENCY, async (t) => {
      const fromDoc = direction === "undo" ? t.after : t.before;
      const toDoc = direction === "undo" ? t.before : t.after;
      const res = await applySingleDevelopTransition({
        api, history, assetId: t.id, assetName: t.name, label, fromDoc, toDoc, direction,
      });
      return {target: t, res};
    });

    const appliedIds = [];
    const failedTargets = [];
    let skippedConflict = 0;
    let skippedMissing = 0;
    let lastError = null;

    for (const {target, res} of results) {
      if (res.status === "applied") appliedIds.push(target.id);
      else if (res.status === "skipped") {
        if (res.reason === "conflict") skippedConflict++;
        else skippedMissing++;
      } else {
        failedTargets.push(target);
        lastError = res.error || new Error(res.message || "Request failed");
      }
    }

    if (appliedIds.length) history.host("library")?.onDevelopEditChanged?.(appliedIds);

    if (failedTargets.length) {
      if (appliedIds.length) {
        return {
          status: "failed",
          error: lastError,
          applied: appliedIds.length,
          failed: failedTargets.length,
          skipped: skippedConflict + skippedMissing,
          retryEntry: createDevelopBatchEntry({api, history, label, targets: failedTargets}),
          message: `Updated ${appliedIds.length} photo${appliedIds.length === 1 ? "" : "s"}, ${failedTargets.length} failed. Retry to finish.`,
        };
      }
      return {status: "failed", error: lastError};
    }

    const skipped = skippedConflict + skippedMissing;
    if (!appliedIds.length) {
      return {
        status: "skipped",
        skipped,
        message: skippedConflict
          ? "Newer edits exist on all targets; skipped to avoid overwriting them."
          : "Target photos are no longer available.",
      };
    }
    if (skipped > 0) {
      const verb = direction === "undo" ? "Undid" : "Redid";
      return {
        status: "partial",
        applied: appliedIds.length,
        skipped,
        title: `${verb}: ${label} (${appliedIds.length} of ${list.length})`,
        message: `${skipped} ${skipped === 1 ? "photo" : "photos"} skipped (newer edits or unavailable).`,
      };
    }
    return {status: "applied", applied: appliedIds.length};
  }

  return {
    kind: "develop_batch",
    label,
    meta: {ids: list.map((t) => t.id)},
    undo: () => apply("undo"),
    redo: () => apply("redo"),
  };
}

// Execute chunked POST /api/edits/paste and record ONE global Undo/Redo step for verified updates.
// Only tracks successful posts whose fetched afterDoc matches the returned edit_rev (and whose
// edit_rev immediately followed the captured before state) so later or intervening concurrent edits
// can never be silently undone. If a later chunk fails, earlier chunk successes stay undoable.
export async function executeDevelopPaste({
  api,
  history,
  ids,
  params,
  groups,
  what = "Settings",
  nameFor = (id) => `Photo ${id}`,
  onChunkUpdated = null,
  chunkSize = 10000,
}) {
  const targets = [...new Set((ids || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  if (!targets.length) {
    return {updated: [], skipped: [], records: [], failedCount: 0, error: null, afterError: null, untrackable: 0};
  }
  const afterOp = history.currentOp();
  const slot = history.reserve();
  const updated = [];
  const skipped = [];
  const records = [];
  const afterDocs = new Map();
  let failedCount = 0;
  let error = null;
  let afterError = null;
  let untrackable = 0;
  try {
    await afterOp;
    await Promise.all(targets.map((id) => history.flushAsset(id)));
    for (let i = 0; i < targets.length; i += chunkSize) {
      const chunk = targets.slice(i, i + chunkSize);
      let beforeMap;
      let res;
      try {
        beforeMap = await fetchEditsMap(api, chunk);
        res = await api.post("/api/edits/paste", {params, to: chunk, groups}, {quiet: true});
      } catch (err) {
        error = err;
        failedCount = targets.length - i;
        break;
      }
      const chunkUpdated = Array.isArray(res?.updated) ? res.updated : [];
      const chunkSkipped = Array.isArray(res?.skipped) ? res.skipped : [];
      updated.push(...chunkUpdated);
      skipped.push(...chunkSkipped);
      if (chunkUpdated.length) {
        onChunkUpdated?.(chunkUpdated);
        let afterMap = null;
        try {
          afterMap = await fetchEditsMap(api, chunkUpdated.map((u) => u.id));
        } catch (err) {
          afterError = err;
        }
        if (afterMap) {
          for (const u of chunkUpdated) {
            const before = beforeMap.get(u.id);
            const after = afterMap.get(u.id);
            if (after) afterDocs.set(u.id, after);
            if (!before || !after) { untrackable++; continue; }
            if (typeof u.edit_rev !== "number" || after.edit_rev !== u.edit_rev) { untrackable++; continue; }
            if (typeof before.edit_rev === "number" && u.edit_rev !== before.edit_rev + 1) { untrackable++; continue; }
            const beforeDoc = normalizeEditDoc(before.params);
            const afterDoc = normalizeEditDoc(after.params);
            if (sameEditDoc(beforeDoc, afterDoc)) continue;
            records.push({id: u.id, name: nameFor(u.id), before: beforeDoc, after: afterDoc});
          }
        }
      }
    }
    if (records.length) {
      const base = what === "Settings" ? "Sync settings" : what;
      const label = `${base} (${records.length} ${records.length === 1 ? "photo" : "photos"})`;
      slot.commit(createDevelopBatchEntry({api, history, label, targets: records}));
    } else {
      slot.cancel();
    }
    return {updated, skipped, records, afterDocs, failedCount, error, afterError, untrackable};
  } catch (err) {
    slot.cancel();
    return {updated, skipped, records, afterDocs, failedCount: targets.length - updated.length - skipped.length, error: err, afterError, untrackable};
  }
}

// Reset stored Develop edits to null across 1..N assets and record ONE global Undo/Redo step.
// Checks batch asset summaries first so already-unedited and unsupported assets require zero
// per-asset GET/PUT round trips.
export async function executeDevelopReset({
  api,
  history,
  ids,
  nameFor = (id) => `Photo ${id}`,
  activeId = null,
  resetActiveLive = null,
  onAssetUpdated = null,
  concurrency = EDIT_CONCURRENCY,
}) {
  const targets = [...new Set((ids || []).filter((id) => Number.isSafeInteger(id) && id > 0))];
  if (!targets.length) {
    return {updated: [], skipped: [], records: [], failedCount: 0, error: null};
  }
  const afterOp = history.currentOp();
  const slot = history.reserve();
  const updated = [];
  const skipped = [];
  const records = [];
  let failedCount = 0;
  let error = null;
  try {
    await afterOp;
    const handleActive = activeId != null && targets.includes(activeId) && typeof resetActiveLive === "function";
    if (handleActive) {
      const r = await resetActiveLive();
      if (r?.status === "updated") {
        updated.push({id: activeId, edit_rev: r.editRev ?? null});
        if (r.before != null) {
          records.push({id: activeId, name: r.name || nameFor(activeId), before: normalizeEditDoc(r.before), after: null});
        }
      } else if (r?.status === "unchanged") {
        skipped.push({id: activeId, reason: "unchanged"});
      } else if (r?.status === "unsupported") {
        skipped.push({id: activeId, reason: "unsupported_file"});
      } else if (r?.status === "error") {
        failedCount++;
        error = r.error || new Error("Could not reset the active photo.");
      }
    }

    const rest = handleActive ? targets.filter((id) => id !== activeId) : targets;
    if (rest.length) {
      await Promise.all(rest.map((id) => history.flushAsset(id)));
      const summaries = await fetchAssetsBatch(api, rest);
      const toReset = [];
      for (const id of rest) {
        const a = summaries.get(id);
        if (!a || a.trashed_at) { skipped.push({id, reason: "not_found"}); continue; }
        if (a.develop && !a.develop.ok) { skipped.push({id, reason: "unsupported_file"}); continue; }
        if (!a.edited) { skipped.push({id, reason: "unchanged"}); continue; }
        toReset.push({id, name: a.name || nameFor(id)});
      }

      await runPool(toReset, concurrency, async (item) => {
        for (let attempt = 0; attempt < 2; attempt++) {
          let cur;
          try {
            cur = await api.get(`/api/assets/${item.id}/edit`, {quiet: true});
          } catch (err) {
            if (err?.code === "unsupported_file") { skipped.push({id: item.id, reason: "unsupported_file"}); return; }
            if (err?.code === "asset_not_found") { skipped.push({id: item.id, reason: "not_found"}); return; }
            failedCount++;
            if (!error) error = err;
            return;
          }
          if (cur.params == null) {
            skipped.push({id: item.id, reason: "unchanged"});
            return;
          }
          const beforeDoc = normalizeEditDoc(cur.params);
          try {
            const putRes = await api.put(`/api/assets/${item.id}/edit`, {
              params: null,
              base_rev: cur.edit_rev,
              label: "Reset",
            }, {quiet: true, expect: ["edit_conflict"]});
            updated.push({id: item.id, edit_rev: putRes.edit_rev});
            records.push({id: item.id, name: item.name, before: beforeDoc, after: null});
            onAssetUpdated?.({id: item.id, edit_rev: putRes.edit_rev, edited: false});
            return;
          } catch (err) {
            if (err?.code === "edit_conflict" && attempt === 0) continue;
            if (err?.code === "unsupported_file") { skipped.push({id: item.id, reason: "unsupported_file"}); return; }
            if (err?.code === "asset_not_found") { skipped.push({id: item.id, reason: "not_found"}); return; }
            failedCount++;
            if (!error) error = err;
            return;
          }
        }
      });
    }

    if (records.length) {
      const label = records.length === 1 ? "Reset" : `Reset settings (${records.length} photos)`;
      slot.commit(createDevelopBatchEntry({api, history, label, targets: records}));
    } else {
      slot.cancel();
    }
    if (updated.length) {
      history.host("library")?.onDevelopEditChanged?.(updated.map((u) => u.id));
    }
    return {updated, skipped, records, failedCount, error};
  } catch (err) {
    slot.cancel();
    return {updated, skipped, records, failedCount: Math.max(1, failedCount), error: err};
  }
}
