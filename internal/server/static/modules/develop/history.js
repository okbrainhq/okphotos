// modules/develop/history.js - the Develop undo/redo list for one photo. Pure; unit-tested.
//
// Entries are whole states, not patches: {label, params (full), reset, key, at}. `reset` marks a
// state whose stored form is "no stored edit" (PUT params: null, API.md 6.1). The list behaves
// like Lightroom's History panel: moving back and then making a change drops the steps above.
//
// Consecutive changes of the same control (`key`) within `coalesceMs` merge into one step, so
// holding an arrow key on a slider is one step, not fifty.

export function createHistory(initial, {limit = 300, coalesceMs = 1500, now = () => Date.now()} = {}) {
  let entries = [{label: initial.label || "Open", params: initial.params, reset: !!initial.reset, key: null, at: now()}];
  let index = 0;

  const api = {
    get index() { return index; },
    get length() { return entries.length; },
    current: () => entries[index],
    list: () => entries.slice(),
    canUndo: () => index > 0,
    canRedo: () => index < entries.length - 1,

    // Record a new state. Returns the entry now current.
    push(label, params, {key = null, reset = false} = {}) {
      const t = now();
      const top = entries[index];
      if (index === entries.length - 1 && key && top.key === key && index > 0 && t - top.at <= coalesceMs) {
        top.params = params;
        top.reset = reset;
        top.at = t;
        return top;
      }
      entries = entries.slice(0, index + 1);
      entries.push({label, params, reset, key, at: t});
      if (entries.length > limit) entries.splice(0, entries.length - limit);
      index = entries.length - 1;
      return entries[index];
    },

    // Close the current step for coalescing: the next change starts a new one.
    seal() { const top = entries[index]; if (top) top.key = null; },

    undo() { if (index === 0) return null; index--; return entries[index]; },
    redo() { if (index >= entries.length - 1) return null; index++; return entries[index]; },
    go(i) { if (i < 0 || i >= entries.length) return null; index = i; return entries[index]; },
  };
  return api;
}
