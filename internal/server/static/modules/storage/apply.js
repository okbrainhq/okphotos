// modules/storage/apply.js - live progress of an applied batch (API.md 8.3, 8.4; PLAN 6.7): the
// two phases (copy, then release) from `batch` events, the operations as they change from `op`
// events, the job (cancel), then a clear result: done, failed with the reason, retrying (with the
// next try), blocked (waiting for a root). Retry puts failed operations back in the queue.
import {el, setText, render} from "../../lib/dom.js";
import {button, badge, progressBar} from "../../lib/components.js";
import {bytes, count, plural} from "../../lib/format.js";
import * as M from "./model.js";
import {followJob, errorText, notice} from "./shared.js";

const FEED = 8;
const clock = (t) => { const d = new Date(t); return Number.isNaN(d.getTime()) ? String(t) : d.toTimeString().slice(0, 8); };

export function createApplyTracker(ctx, {keys = {}, onFinished = null, onDismiss = null} = {}) {
  let current = null; // {job_id, batch_id, kinds, job, batch, ops: Map, follow}
  const title = el("h2", "Apply");
  const stateBadge = badge("idle");
  const cancelBtn = button("Cancel", () => cancel(), {kind: "small", glyph: "stop", keys: keys.cancel || null, cls: "st-cancel-apply"});
  const closeBtn = button("Dismiss", () => dismiss(), {kind: "small quiet", glyph: "x", cls: "st-dismiss-apply"});
  const phases = el("ol.st-phases", M.PHASES.map((p) => el("li", {dataset: {phase: p}}, el("span", p === "copy" ? "1 · Copy" : p === "release" ? "2 · Release" : "Done"))));
  const bar = progressBar({label: "Batch progress"});
  const counts = el("div.st-batch-counts");
  const bytesLine = el("div.st-batch-bytes.muted");
  const feed = el("ol.st-feed", {"aria-label": "Recent operations", "aria-live": "off"});
  const outcome = el("div.st-outcome");
  const problems = el("div.st-problems");
  const node = el("div.card.st-apply-card", {hidden: true, dataset: {state: "idle"}},
    el("div.card-head.split", el("div", title, el("p", "Copies first; originals are released only after every copy of the batch is verified.")), stateBadge, cancelBtn, closeBtn),
    el("div.inset.st-apply-body", phases, bar, counts, bytesLine, outcome, problems, el("details.st-feed-wrap", el("summary", "Recent operations"), feed)));

  ctx.events.on("batch", (b) => {
    if (!current) return;
    if (current.batch_id == null && b.job_id && b.job_id === current.job_id) current.batch_id = b.batch_id;
    if (b.batch_id !== current.batch_id) return;
    current.batch = b;
    // The batch event counts failed, retrying and blocked operations (API.md 2): the list of
    // problems is fetched again only when one of those counts changed.
    const key = `${b.failed}/${b.retrying ?? 0}/${b.blocked ?? 0}`;
    if (current.finished && key !== current.problemKey) loadProblemsSoon();
    paint();
  });
  ctx.events.on("op", ({op}) => {
    if (!current) return;
    if (op.batch_id !== current.batch_id) return;
    current.ops.set(op.id, op);
    if (current.ops.size > 400) current.ops.delete(current.ops.keys().next().value);
    paintFeed();
    // After the job: blocked and retrying operations go on outside it, and batch events may stop.
    // Refetch only when this op leaves or joins the list of problems shown.
    if (current.finished) {
      const shown = (current.problems || []).find((o) => o.id === op.id);
      const problem = op.state === "failed" || op.state === "retrying" || op.state === "blocked";
      if (shown ? shown.state !== op.state : problem) loadProblemsSoon();
    }
  });
  ctx.events.on("reconnect", () => { if (current) loadProblemsSoon(); });

  function attach({job_id, batch_id = null, kinds = [], what = "plan"}) {
    if (current?.job_id === job_id) {
      // The job event may arrive before the apply response: take what the later call knows.
      if (current.batch_id == null && batch_id != null) current.batch_id = batch_id;
      if (kinds.length && !current.kinds.length) { current.kinds = kinds; current.what = what; }
      paint();
      return;
    }
    current?.follow?.stop();
    current = {job_id, batch_id, kinds, what, job: null, batch: null, ops: new Map(), finished: false, problems: null, follow: null};
    node.hidden = false;
    feed.replaceChildren();
    problems.replaceChildren();
    outcome.replaceChildren();
    current.follow = followJob(ctx, job_id, (job) => {
      if (!current || current.job_id !== job_id) return;
      current.job = job;
      if (current.batch_id == null && job.result?.batch_id) current.batch_id = job.result.batch_id;
      if (M.isTerminalJob(job) && !current.finished) {
        current.finished = true;
        loadProblems();
        onFinished?.(job);
      }
      paint();
    });
    paint();
  }

  function dismiss() {
    if (!current || !current.finished) return;
    current.follow?.stop();
    current = null;
    node.hidden = true;
    onDismiss?.();
  }

  async function cancel() {
    if (!current || current.finished) return;
    try {
      await ctx.api.cancelJob(current.job_id);
      setText(outcome, "");
      render(outcome, notice("attention", "Cancel requested: the operations in flight finish, the rest of the batch is cancelled. Nothing is rolled back and nothing is lost."));
    } catch (err) {
      render(outcome, notice("error", `Cancel failed: ${errorText(err)}`));
    }
  }

  function paint() {
    if (!current) return;
    const {job, batch} = current;
    const state = job?.state || "queued";
    const running = state === "queued" || state === "running";
    const what = current.what === "approval" && current.kinds.length ? `approved ${current.kinds.map((k) => M.kindLabel(k).toLowerCase()).join(", ")}` : "";
    const b = current.batch_id != null ? `batch ${current.batch_id}` : "the batch";
    setText(title, running ? `Applying ${what || b}` : `${what ? `${what[0].toUpperCase()}${what.slice(1)}: ` : ""}${b[0].toUpperCase()}${b.slice(1)} ${state === "done" ? "applied" : state}`);
    node.dataset.state = state;
    node.dataset.batch = String(current.batch_id ?? "");
    node.dataset.phase = batch?.phase || (running ? "copy" : "done");
    stateBadge.textContent = state;
    stateBadge.className = `badge ${M.jobTone(state)}`;
    cancelBtn.hidden = !running;
    closeBtn.hidden = running;
    const phase = M.phaseIndex(batch?.phase || (running ? "copy" : "done"));
    [...phases.children].forEach((li, i) => {
      li.classList.toggle("current", i === phase && running);
      li.classList.toggle("passed", i < phase || !running);
    });
    const total = batch?.total ?? job?.result?.ops ?? job?.progress?.total ?? 0;
    const done = batch ? batch.done + batch.failed : job?.progress?.done ?? 0;
    if (running) bar.set({done, total});
    else bar.set({done: 1, total: 1, tone: state === "done" ? (job?.result?.failed ? "error" : job?.result?.retrying || job?.result?.blocked ? "attention" : "good") : state === "failed" ? "error" : ""});
    const r = job?.result;
    const live = batch ? [
      ["done", batch.done, "good"], ["failed", batch.failed, "error"], ["running", batch.running, "info"],
      ["retrying", batch.retrying ?? 0, "attention"], ["blocked", batch.blocked ?? 0, "attention"],
      ["left", Math.max(0, batch.total - batch.done - batch.failed - batch.running - (batch.retrying ?? 0) - (batch.blocked ?? 0)), ""],
    ].filter(([l, n]) => n > 0 || l === "done" || l === "left") : [];
    render(counts, ...(r && !running ? M.applyResultRows(r).map((x) => badge(`${count(x.n)} ${x.label}`, x.tone)) : live.map(([l, n, t]) => badge(`${count(n)} ${l}`, t))));
    counts.dataset.result = r && !running ? JSON.stringify({done: r.done, failed: r.failed, retrying: r.retrying, blocked: r.blocked, skipped: r.skipped}) : "";
    setText(bytesLine, batch ? `${bytes(batch.bytes_done)} of ${bytes(batch.bytes_total)}${running && job?.progress?.message ? ` · ${job.progress.message}` : ""}` : running ? (job?.progress?.message || "Starting…") : r ? `${bytes(r.bytes)} moved` : "");
    if (!running && job) {
      const o = M.applyOutcome(job);
      render(outcome, notice(o.tone, el("strong", state === "done" ? "Batch finished. " : ""), o.text,
        r?.by_kind ? el("span.muted", ` · ${Object.entries(r.by_kind).map(([k, v]) => `${M.kindLabel(k).toLowerCase()}: ${v.done} done${v.failed ? `, ${v.failed} failed` : ""}`).join("; ")}`) : null));
      outcome.dataset.tone = o.tone;
    }
  }

  function paintFeed() {
    const ops = [...current.ops.values()].sort((a, b) => String(b.updated_at).localeCompare(String(a.updated_at)) || b.id - a.id).slice(0, FEED);
    render(feed, ...ops.map((op) => el("li", {dataset: {state: op.state}},
      badge(op.state, M.opTone(op.state)), el("span.st-feed-kind", M.kindLabel(op.kind)), el("span.st-feed-name", op.name || `#${op.asset_id}`), el("span.muted", op.step))));
  }

  let problemsTimer = 0;
  function loadProblemsSoon() { clearTimeout(problemsTimer); problemsTimer = setTimeout(loadProblems, 400); }
  ctx.onCleanup(() => clearTimeout(problemsTimer));

  // Failed, retrying and blocked operations of the batch, with their reasons.
  async function loadProblems() {
    if (!current?.batch_id) return;
    const c = current;
    const b = c.batch;
    if (b) c.problemKey = `${b.failed}/${b.retrying ?? 0}/${b.blocked ?? 0}`;
    try {
      const r = await ctx.api.get(`/api/storage/ops${ctx.api.query({batch: c.batch_id, state: ["failed", "retrying", "blocked"], limit: 50})}`, {quiet: true, signal: ctx.signal});
      if (current !== c) return;
      c.problems = r.items;
      paintProblems();
    } catch { /* shown on the next try */ }
  }

  function paintProblems() {
    const items = current?.problems || [];
    problems.dataset.count = String(items.length);
    if (!items.length) { problems.replaceChildren(); return; }
    const failed = items.filter((o) => o.state === "failed");
    const retry = failed.length ? button(`Retry ${plural(failed.length, "failed operation")}`, () => retryOps(failed.map((o) => o.id)), {kind: "small", glyph: "refresh", keys: keys.retry || null, cls: "st-retry"}) : null;
    render(problems, 
      el("div.st-problems-head", el("strong", "Needs attention"), retry),
      el("ul.st-problem-list", items.map((op) => el("li", {dataset: {state: op.state, op: op.id}},
        badge(op.state, M.opTone(op.state)),
        el("span.st-feed-kind", M.kindLabel(op.kind)),
        el("span.st-feed-name", op.name || `#${op.asset_id}`),
        el("span.st-problem-why", op.state === "failed" ? `${op.last_error?.message || "failed"} (${op.last_error?.error || "error"})`
          : op.state === "retrying" ? `${op.last_error ? `${op.last_error.message} (${op.last_error.error}); ` : ""}attempt ${op.attempts}, next try ${op.next_try_at ? `at ${clock(op.next_try_at)}` : "soon"}`
            : `waiting for ${[op.src?.root, op.dst?.root].filter(Boolean).filter((x, i, a) => a.indexOf(x) === i).join(" and ")} to be online`)))));
  }

  async function retryOps(ids) {
    try {
      const r = await ctx.api.post("/api/storage/ops/retry", {ids}, {expect: ["conflict", "op_not_found"]});
      ctx.ui.toast({kind: "success", title: "Retrying", message: `${plural(r.retried, "operation")} queued again.`});
    } catch (err) {
      ctx.ui.toast({kind: "warn", title: "Retry refused", message: errorText(err)});
    }
    loadProblemsSoon();
  }

  return {
    node, attach, cancel,
    retryFailed: () => { const f = (current?.problems || []).filter((o) => o.state === "failed"); if (f.length) retryOps(f.map((o) => o.id)); return f.length; },
    get current() { return current; },
    get running() { return !!current && !current.finished; },
  };
}
