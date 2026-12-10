// modules/settings/activity.js - Settings → Activity (API.md 2.3): every job (running, queued,
// finished, failed) with its progress, Cancel while it may be cancelled, and its log
// (GET /api/jobs/{id}, paged by log_after; followed while the job runs). Live from `job` events;
// the list itself is GET /api/jobs.
import {el, setText, render} from "../../lib/dom.js";
import {button, badge, progressBar, segmented} from "../../lib/components.js";
import {ago, stamp, jobTitle, jobProgressText} from "../../lib/format.js";
import * as M from "../storage/model.js";
import {errorText} from "../storage/shared.js";

const FILTERS = [
  {value: "all", label: "All"},
  {value: "active", label: "Running and queued"},
  {value: "finished", label: "Finished"},
  {value: "failed", label: "Failed"},
];
const match = (f, j) => f === "all" || (f === "active" ? j.state === "running" || j.state === "queued" : f === "failed" ? j.state === "failed" : j.state === "done" || j.state === "cancelled");

export function createActivity(ctx, {keys = {}} = {}) {
  let known = [];
  let filter = "all";
  const open = new Map(); // job id -> {node, next, timer}
  const importPaused = new Map(); // import job id -> inbox_paused from the latest `import` event
  const list = el("div.st-joblist");
  const filterNode = segmented(FILTERS, {label: "Show jobs", value: filter, onChange: (v) => { filter = v; paint(); }});
  const refreshBtn = button("Refresh", () => load(), {kind: "small", glyph: "refresh", keys: keys.refresh || null});
  const node = el("div.card.st-activity",
    el("div.card-head.split", el("div", el("h2", "Jobs"), el("p", "Imports, applies, verifies, probes, backups, restores and exports. Live from the event stream; older ones from GET /api/jobs (the last 500 are kept).")), el("div.st-activity-tools", filterNode, refreshBtn)),
    list);

  function jobs() {
    const live = ctx.store.get().jobs || new Map();
    const merged = new Map(known.map((j) => [j.id, j]));
    for (const [id, j] of live) merged.set(id, j);
    return [...merged.values()].sort((a, b) => String(b.created_at).localeCompare(String(a.created_at)) || String(b.id).localeCompare(String(a.id)));
  }

  function paint() {
    const all = jobs();
    const shown = all.filter((j) => match(filter, j)).slice(0, 150);
    node.dataset.count = String(shown.length);
    if (!shown.length) { render(list, el("div.inset.muted", filter === "all" ? "No jobs yet." : "No jobs match.")); return; }
    // Rows are kept per job id so an open log and the focus survive repaints.
    const rows = shown.map((j) => rowFor(j));
    rows.forEach((n, i) => { if (list.children[i] !== n) list.insertBefore(n, list.children[i] || null); });
    while (list.children.length > rows.length) list.lastElementChild.remove();
  }

  const rowCache = new Map();
  function rowFor(j) {
    let r = rowCache.get(j.id);
    if (!r) {
      const title = el("strong");
      const state = badge(j.state);
      const meta = el("span.muted");
      const cancel = button("Cancel", () => cancel_(j.id), {kind: "small", glyph: "stop", cls: "st-job-cancel"});
      const logBtn = button("Log", () => toggleLog(j.id), {kind: "small quiet", cls: "st-job-log"});
      logBtn.setAttribute("aria-expanded", "false");
      const bar = progressBar({label: "Job progress"});
      const text = el("div.muted.st-job-line");
      const logHost = el("div.st-job-loghost");
      const nodeJ = el("div.activity-job", {dataset: {job: j.id}}, el("div.activity-job-head", title, state, meta, el("div.actions", cancel, logBtn)), bar, text, logHost);
      r = {node: nodeJ, title, state, meta, cancel, logBtn, bar, text, logHost};
      rowCache.set(j.id, r);
    }
    const running = j.state === "running" || j.state === "queued";
    setText(r.title, jobTitle(j));
    r.state.textContent = j.state;
    r.state.className = `badge ${M.jobTone(j.state)}`;
    setText(r.meta, `${j.id} · ${ago(j.created_at)}${j.finished_at ? ` · ended ${ago(j.finished_at)}` : ""}`);
    r.meta.title = `created ${stamp(j.created_at)}`;
    r.cancel.hidden = !running;
    // An import waits while its inbox is full (`import` event, API.md 2), as the Import view shows.
    const paused = running && j.kind === "import" && importPaused.get(j.id);
    if (paused) { r.state.textContent = "paused"; r.state.className = "badge attention"; }
    r.node.dataset.paused = String(!!paused);
    if (running) r.bar.set({done: j.progress?.done, total: j.progress?.total, tone: paused ? "attention" : ""});
    else r.bar.set({done: 1, total: 1, tone: j.state === "done" ? "good" : j.state === "failed" ? "error" : ""});
    setText(r.text, j.error ? `${j.error.error}: ${j.error.message}` : paused ? `Paused: the inbox is full. ${jobProgressText(j) || ""}`.trim() : jobProgressText(j) || (running ? j.state : "–"));
    r.text.classList.toggle("error", !!j.error);
    r.node.dataset.state = j.state;
    return r.node;
  }

  async function cancel_(id) {
    try {
      await ctx.api.cancelJob(id);
      ctx.ui.toast({kind: "info", id: `cancel:${id}`, title: "Cancel requested", message: `${id}: the job stops at its next safe point.`});
    } catch (err) {
      if (err?.code === "job_finished") ctx.ui.toast({kind: "info", title: "Already finished", message: id});
    }
  }

  async function toggleLog(id) {
    const r = rowCache.get(id);
    if (open.has(id)) {
      clearTimeout(open.get(id).timer);
      open.delete(id);
      render(r.logHost);
      r.logBtn.setAttribute("aria-expanded", "false");
      return;
    }
    const pre = el("pre.st-log", {tabindex: "0", "aria-label": `Log of ${id}`});
    const result = el("div.st-job-result");
    const more = button("Earlier lines", () => loadLog(id, 0), {kind: "small quiet", cls: "st-log-earlier"});
    more.hidden = true;
    render(r.logHost, more, pre, result);
    r.logBtn.setAttribute("aria-expanded", "true");
    open.set(id, {pre, result, more, next: null, first: null, timer: 0});
    await loadLog(id);
  }

  // First call: the last 200 lines. Then `log_after = log_next` while the job runs.
  async function loadLog(id, from = undefined) {
    const o = open.get(id);
    if (!o) return;
    clearTimeout(o.timer);
    try {
      const after = from !== undefined ? from : o.next;
      const r = await ctx.api.get(`/api/jobs/${encodeURIComponent(id)}${after != null ? `?log_after=${after}` : ""}`, {quiet: true, signal: ctx.signal});
      const lines = r.log.map((l) => el("span", {class: l.level === "error" ? "error" : l.level === "warn" ? "warn" : null}, `${stamp(l.t)} ${l.level.padEnd(5)} ${l.msg}\n`));
      if (from === 0) { render(o.pre, lines); o.more.hidden = true; }
      else if (after == null) { render(o.pre, lines.length ? lines : "(empty log)"); o.first = r.log_next - r.log.length; o.more.hidden = !(o.first > 0); }
      else if (lines.length) { if (o.pre.textContent === "(empty log)") render(o.pre); o.pre.append(...lines); }
      o.pre.scrollTop = o.pre.scrollHeight;
      o.next = r.log_next;
      o.pre.dataset.next = String(r.log_next);
      render(o.result, r.job.result ? el("details", el("summary", "Result"), el("pre", JSON.stringify(r.job.result, null, 2))) : null);
      if (!M.isTerminalJob(r.job)) o.timer = setTimeout(() => loadLog(id), 1000);
    } catch (err) {
      if (err?.name !== "AbortError") render(o.pre, errorText(err));
    }
  }
  ctx.onCleanup(() => { for (const o of open.values()) clearTimeout(o.timer); });

  async function load() {
    try {
      known = (await ctx.api.get("/api/jobs?limit=200", {quiet: true, signal: ctx.signal})).jobs;
    } catch (err) {
      if (err?.name === "AbortError") return;
      render(list, el("div.inset.muted", errorText(err)));
      return;
    }
    paint();
  }

  ctx.onCleanup(ctx.store.select((s) => s.jobs, () => paint()));
  ctx.events.on("reconnect", () => load());
  ctx.events.on("import", (e) => {
    if (!e?.job_id || !!importPaused.get(e.job_id) === !!e.inbox_paused) return;
    importPaused.set(e.job_id, !!e.inbox_paused);
    paint();
  });
  return {node, load, cancelNewest: () => { const j = jobs().find((x) => x.state === "running" || x.state === "queued"); if (j) cancel_(j.id); return !!j; }};
}
