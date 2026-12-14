// modules/storage/shared.js - DOM helpers shared by the Storage, Backup and Settings modules
// (WP-D5): root badges and the live roots model, the "no library / not available" states,
// explicit confirmations for destructive actions, following a job to its end, and requests that
// ride through a restore's 503 window.
import {el} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {badge, button, emptyState, progressBar} from "../../lib/components.js";
import {stamp, ago, bytes, jobProgressText} from "../../lib/format.js";
import {ROLES, isTerminalJob} from "./model.js";

export const CSS = "./static/modules/storage.css";
export const ROOT_TONE = {online: "good", offline: "error", stalled: "attention", foreign: "error", unset: "dim"};
export const ROLE_TITLE = {working: "Working", picked: "Picked", backup: "Backup", previews: "Previews"};

export function rootBadge(state, {title = null} = {}) {
  const b = badge(state || "unknown", ROOT_TONE[state] || "", {title});
  b.dataset.state = state || "unknown";
  return b;
}

export const errorText = (err) => (err?.code && err.code !== "http_error" ? `${err.message} (${err.code})` : String(err?.message || err));

// A link that looks like a button (navigation is a link, not a script action).
export function linkButton(label, href, {glyph = null, kind = ""} = {}) {
  return el("a.button", {href, class: kind || null}, glyph ? icon(glyph) : null, el("span", label));
}

// The state shown instead of a module's content when its data cannot be loaded. The first-run
// case (409 no_library) points at Settings, where the roots are set, and at restore.
export function unavailableState(err, {what, retry = null, unset = null} = {}) {
  // A library whose working or picked folder is not set (restored before its roots were set):
  // there is no plan to show until they are (API.md 8.2, 503 root_offline).
  if (err?.code === "root_offline" && unset) {
    return el("div.st-unavailable", {dataset: {reason: "roots_unset"}}, emptyState("storage", "The storage folders are not set",
      `This library has no ${unset} folder yet, so there is no plan to review or apply. Set the working, picked and backup folders in Settings; the library's photos stay as they are.`,
      linkButton("Set storage folders", "#settings", {glyph: "settings", kind: "primary"})));
  }
  if (err?.code === "no_library") {
    return el("div.st-unavailable", {dataset: {reason: "no_library"}}, emptyState("storage", "No library yet",
      "OKPhotos has no catalog yet. Set the three storage folders (working, picked, backup) in Settings to create the library, or restore a catalog backup.",
      linkButton("Set up storage folders", "#settings", {glyph: "settings", kind: "primary"}),
      linkButton("Restore from a backup", "#backup/restore", {glyph: "backup"})));
  }
  if (err?.code === "not_implemented") {
    return el("div.st-unavailable", {dataset: {reason: "not_implemented"}}, emptyState("pending", `${what} is not available yet`,
      `The daemon answers 501 for this (work package ${err.data?.owner || "C4"}). Add ?mock=1 to the address to work with the mock API.`));
  }
  if (err?.code === "unavailable") {
    return el("div.st-unavailable", {dataset: {reason: "unavailable"}}, emptyState("pending", "The daemon is busy",
      `${err.message}. This view comes back by itself.`, retry ? button("Try again", retry, {glyph: "refresh"}) : null));
  }
  return el("div.st-unavailable", {dataset: {reason: err?.code || "error"}}, emptyState("error", `${what} could not be loaded`, errorText(err),
    retry ? button("Try again", retry, {glyph: "refresh"}) : null));
}

// A notice line: tone "", "good", "attention", "error".
export function notice(tone, ...content) {
  return el("div.st-notice", {class: tone ? `tone-${tone}` : null, role: tone === "error" ? "alert" : null},
    icon(tone === "error" ? "error" : tone === "attention" ? "warn" : tone === "good" ? "success" : "info"), el("div", content));
}

// A confirmation for a destructive or approval action. The confirm button is never the default:
// the focus starts on Cancel (or on the typed-confirmation field), Mod+Enter does not run it, and
// with `typed` it stays disabled until the exact word is typed. Resolves true or false.
export function confirmExplicit(ui, {title, message = "", body = null, confirmLabel, typed = null, destructive = true, size = "sm"}) {
  const input = typed ? el("input.st-typed", {type: "text", autocomplete: "off", spellcheck: "false", "aria-label": `Type ${typed} to confirm`}) : null;
  const content = el("div.st-confirm", body,
    typed ? el("label.dialog-field", el("span.field-label", "Type ", el("code", typed), " to confirm"), input) : null);
  // kind "… explicit": the dialog treats only kind "primary"/"destructive" as the default action.
  const d = ui.dialog({
    title, message, body: content, size, dismissValue: false,
    actions: [{label: "Cancel", value: false}, {label: confirmLabel, value: true, kind: `${destructive ? "destructive" : "primary"} explicit`, disabled: !!typed}],
    initialFocus: input || ".dialog-footer button",
  });
  const confirmBtn = d.buttons[1];
  confirmBtn.classList.add("st-confirm-btn");
  if (input) {
    input.addEventListener("input", () => {
      const ok = input.value.trim() === typed;
      confirmBtn.disabled = !ok;
      confirmBtn.dataset.disabled = ok ? "0" : "1";
    });
    input.addEventListener("keydown", (e) => { if (e.key === "Enter") e.preventDefault(); });
  }
  return d.result;
}

// Follows a job: SSE `job` events through the store, plus a poll of GET /api/jobs/{id} whenever
// the stream has been quiet for a while (the stream may be down, e.g. during a restore).
// onUpdate(job) runs for every change; returns {done: Promise<job>, stop()}.
export function followJob(ctx, jobId, onUpdate, {pollMs = 1200} = {}) {
  let last = null;
  let lastAt = 0;
  let stopped = false;
  let timer = 0;
  let resolveDone;
  const done = new Promise((r) => { resolveDone = r; });
  const take = (job) => {
    if (!job || stopped) return;
    if (last && last.state === job.state && JSON.stringify(last.progress) === JSON.stringify(job.progress) && JSON.stringify(last.result) === JSON.stringify(job.result)) { lastAt = Date.now(); return; }
    last = job;
    lastAt = Date.now();
    try { onUpdate(job); } catch (err) { console.error(err); }
    if (isTerminalJob(job)) stop(job);
  };
  const off = ctx.store.select((s) => s.jobs?.get?.(jobId), take);
  const poll = async () => {
    if (stopped) return;
    if (Date.now() - lastAt >= pollMs || !last) {
      try {
        const r = await ctx.api.get(`/api/jobs/${encodeURIComponent(jobId)}`, {quiet: true, signal: ctx.signal});
        take(r.job);
      } catch { /* daemon busy or unreachable: keep polling */ }
    }
    if (!stopped) timer = setTimeout(poll, pollMs);
  };
  function stop(job = null) {
    if (stopped) return;
    stopped = true;
    clearTimeout(timer);
    off();
    resolveDone(job || last);
  }
  take(ctx.store.get().jobs?.get?.(jobId));
  if (!stopped) timer = setTimeout(poll, 300);
  ctx.onCleanup(() => stop());
  return {done, stop: () => stop(), get job() { return last; }};
}

// A small job panel: title, state badge, progress bar, progress text, optional cancel button.
export function jobPanel({title, onCancel = null, cancelLabel = "Cancel", cancelKeys = null}) {
  const head = el("strong", title);
  const state = badge("queued", "attention");
  const bar = progressBar({label: title});
  const text = el("span.muted.st-job-text", "Queued");
  const cancel = onCancel ? button(cancelLabel, onCancel, {kind: "small", glyph: "stop", keys: cancelKeys}) : null;
  const node = el("div.st-job", el("div.st-job-head", icon("activity"), head, state, el("span.st-spacer"), cancel), bar, text);
  node.update = (job) => {
    node.dataset.state = job.state;
    state.textContent = job.state;
    state.className = `badge ${job.state === "done" ? "good" : job.state === "failed" ? "error" : job.state === "cancelled" ? "dim" : "attention"}`;
    const running = job.state === "running" || job.state === "queued";
    if (running) bar.set({done: job.progress?.done, total: job.progress?.total});
    else bar.set({done: 1, total: 1, tone: job.state === "done" ? "good" : job.state === "failed" ? "error" : ""});
    text.textContent = running ? (jobProgressText(job) || (job.state === "queued" ? "Queued" : "Running")) : job.error ? `${job.error.message} (${job.error.error})` : job.state === "cancelled" ? "Cancelled" : "Finished";
    if (cancel) cancel.hidden = !running;
  };
  return node;
}

// GET that rides through a restore: 503 unavailable (and an unreachable daemon) are retried with
// a backoff for up to `patience` ms. Other errors are thrown at once.
export async function getPatient(ctx, path, {patience = 60000, signal = ctx.signal} = {}) {
  const end = Date.now() + patience;
  let delay = 300;
  for (;;) {
    try {
      return await ctx.api.get(path, {quiet: true, signal});
    } catch (err) {
      if (err?.name === "AbortError") throw err;
      const transient = err?.code === "unavailable" || err?.code === "network";
      if (!transient || Date.now() + delay > end) throw err;
      await new Promise((r) => setTimeout(r, delay));
      delay = Math.min(3000, delay * 1.6);
    }
  }
}

// The three roots, live: GET /api/storage/roots, then `root` events patch them; a reconnect
// refetches. listeners get the roots array (working, picked, backup).
export function createRootsModel(ctx) {
  let roots = ROLES.map((role) => ({role, path: null, state: "unset", since: null, error: null}));
  let libraryId = null;
  let loaded = false;
  let error = null;
  const listeners = new Set();
  const emit = () => { for (const fn of [...listeners]) { try { fn(roots); } catch (err) { console.error(err); } } };
  async function refresh() {
    try {
      const r = await getPatient(ctx, "/api/storage/roots", {patience: 15000});
      roots = r.roots;
      libraryId = r.library_id;
      loaded = true;
      error = null;
    } catch (err) {
      if (err?.name === "AbortError") return;
      error = err;
    }
    emit();
  }
  ctx.events.on("root", (ev) => {
    const r = roots.find((x) => x.role === ev.role);
    if (!r) return refresh();
    Object.assign(r, {path: ev.path, state: ev.state, since: ev.since, error: ev.error});
    roots = [...roots];
    emit();
  });
  ctx.events.on("reconnect", refresh);
  ctx.events.on("settings", refresh);
  return {
    refresh,
    get: (role) => roots.find((r) => r.role === role),
    get roots() { return roots; },
    get libraryId() { return libraryId; },
    get loaded() { return loaded; },
    get error() { return error; },
    states: () => new Map(roots.map((r) => [r.role, r.state])),
    on(fn) { listeners.add(fn); return () => listeners.delete(fn); },
  };
}

// One root as a tile: role, path, state, since, why it is not online, what it holds.
export function rootTile(root) {
  const isTier = root.role === "working" || root.role === "picked";
  const tile = el("div.st-root", {dataset: {role: root.role, state: root.state}},
    el("div.st-root-head", el("span.st-root-role", ROLE_TITLE[root.role] || root.role), rootBadge(root.state)),
    el("div.st-root-path", root.path || (root.role === "previews" ? "not set (optional)" : "not set")),
    el("div.st-root-meta.muted",
      root.state !== "online" && root.error ? el("span.st-root-error", root.error) : null,
      root.since && root.state !== "unset" ? el("span", {title: stamp(root.since)}, `${root.state} since ${ago(root.since)}`) : null,
      isTier && root.assets != null ? el("span", `${root.assets.toLocaleString("en-US")} photos · ${bytes(root.bytes)}`) : null,
      root.transfers ? el("span", `${root.transfers} transfer${root.transfers === 1 ? "" : "s"}`) : null));
  if (root.state !== "online" && root.state !== "unset") {
    tile.append(el("div.st-root-note", root.state === "stalled"
      ? "A call on this root exceeded the watchdog. No new calls start until it completes."
      : root.state === "foreign" ? "This folder carries another library's or role's marker. It is refused."
        : root.role === "previews" ? "This preview folder is not online; derived previews fall back to the local cache until it returns."
          : "Nothing is attempted on this root; its operations wait and nothing is reported missing."));
  }
  return tile;
}

// Debounce helper with cleanup.
export function debounce(ctx, fn, ms) {
  let t = 0;
  ctx.onCleanup(() => clearTimeout(t));
  const d = (...args) => { clearTimeout(t); t = setTimeout(() => fn(...args), ms); };
  d.cancel = () => clearTimeout(t);
  return d;
}
