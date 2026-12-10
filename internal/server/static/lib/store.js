// lib/store.js - a tiny observable store. Pure (unit-tested under Node).
//
//   const s = createStore({count: 0});
//   const stop = s.subscribe((state, prev) => …);              // every change
//   s.select((st) => st.count, (count, prevCount) => …);        // only when the selected value changes (Object.is)
//   s.set({count: 1});  s.update((st) => ({count: st.count + 1}));
//
// State is treated as immutable: `set` shallow-merges a patch into a new object, `update` takes a
// function returning a patch. Listeners run synchronously in subscription order; a listener that
// throws is reported and does not stop the others.

export function createStore(initial = {}) {
  let state = Object.freeze({...initial});
  const listeners = new Set();

  function notify(prev) {
    for (const fn of [...listeners]) {
      try { fn(state, prev); } catch (err) { console.error("store listener failed", err); }
    }
  }

  return {
    get: () => state,
    set(patch) {
      if (!patch) return state;
      let changed = false;
      for (const k of Object.keys(patch)) if (!Object.is(state[k], patch[k])) { changed = true; break; }
      if (!changed) return state;
      const prev = state;
      state = Object.freeze({...state, ...patch});
      notify(prev);
      return state;
    },
    update(fn) { return this.set(fn(state)); },
    subscribe(fn) {
      listeners.add(fn);
      return () => listeners.delete(fn);
    },
    select(selector, fn, {immediate = false} = {}) {
      let last = selector(state);
      if (immediate) fn(last, undefined);
      return this.subscribe((st) => {
        const next = selector(st);
        if (Object.is(next, last)) return;
        const prev = last;
        last = next;
        fn(next, prev);
      });
    },
  };
}

// A minimal event emitter, used by the SSE client and the module context.
export function createEmitter() {
  const map = new Map();
  return {
    on(type, fn) {
      if (!map.has(type)) map.set(type, new Set());
      map.get(type).add(fn);
      return () => map.get(type)?.delete(fn);
    },
    emit(type, payload) {
      for (const fn of [...(map.get(type) || [])]) {
        try { fn(payload); } catch (err) { console.error(`listener for ${type} failed`, err); }
      }
      for (const fn of [...(map.get("*") || [])]) {
        try { fn(type, payload); } catch (err) { console.error("wildcard listener failed", err); }
      }
    },
  };
}
