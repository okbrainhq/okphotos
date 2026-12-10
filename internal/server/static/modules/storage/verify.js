// modules/storage/verify.js - verify the library (API.md 8.6; PLAN 6.10): quick (names and sizes)
// or deep (re-hashes every original: long, throttled, resumable). An offline root is never
// verified: its checkbox is disabled with the reason and no request names it. Pause is a cancel:
// a cancelled deep verify continues from where it stopped the next time it starts. The findings,
// and the repair plan they produce, reviewed and applied like any plan.
import {el, setText, render} from "../../lib/dom.js";
import {button, badge, checkbox} from "../../lib/components.js";
import {bytes, count, plural, ago} from "../../lib/format.js";
import * as M from "./model.js";
import {followJob, jobPanel, errorText, notice} from "./shared.js";
import {createPlanView} from "./plan.js";

// Survives leaving the module: the last verify job of this session.
const kept = {jobId: null, depth: new Map()};

export function createVerify(ctx, {roots, tracker, keys = {}}) {
  const chosen = new Set(M.TIER_ROLES);
  const boxes = new Map();
  const roleNodes = el("div.st-verify-roles");
  for (const role of M.TIER_ROLES) {
    const c = checkbox(`${role} root`, {checked: true, onChange: (on) => { if (on) chosen.add(role); else chosen.delete(role); paintButtons(); }});
    c.dataset.role = role;
    boxes.set(role, c);
    roleNodes.append(c);
  }
  const quickBtn = button("Quick verify", () => start("quick"), {kind: "primary", glyph: "check", keys: keys.quick || null, cls: "st-verify-quick"});
  const deepBtn = button("Deep verify", () => start("deep"), {glyph: "shield", keys: keys.deep || null, cls: "st-verify-deep"});
  const reasonNode = el("p.st-verify-reason.attention", {hidden: true});
  const panel = jobPanel({title: "Verify", onCancel: () => pause(), cancelLabel: "Stop", cancelKeys: keys.pause || null});
  panel.hidden = true;
  const messages = el("div.st-verify-messages");
  const findingsNode = el("div.st-findings");
  const repairHost = el("div.st-repair");
  let job = null;
  let follow = null;
  let repairView = null;

  const node = el("div.st-verify",
    el("div.card",
      el("div.card-head", el("h2", "Verify the library"), el("p", "Quick compares names and sizes on the tier roots with the catalog. Deep also re-hashes every original through the mount: it is throttled and resumable, so it can run a slice at a time. Nothing on a root is changed by verify; it produces a repair plan to review.")),
      el("div.inset.st-verify-controls", roleNodes, el("div.actions", quickBtn, deepBtn), reasonNode, messages, panel)),
    findingsNode, repairHost);

  function paintButtons() {
    const st = roots.states();
    const blocked = [];
    for (const [role, c] of boxes) {
      const online = M.isOnline(st, role);
      c.input.disabled = !online;
      c.dataset.state = st.get(role) || "unknown";
      c.querySelector("span").textContent = online ? `${role} root` : `${role} root (${st.get(role) || "unknown"})`;
      if (!online) blocked.push(`${role} root ${st.get(role) || "unknown"}`);
    }
    const roles = selectedRoles();
    const running = job && (job.state === "queued" || job.state === "running");
    quickBtn.disabled = deepBtn.disabled = !roles.length || running;
    reasonNode.hidden = !blocked.length && roles.length > 0;
    reasonNode.textContent = !roles.length
      ? `Nothing to verify: ${blocked.length ? `${blocked.join(", ")}. An offline root is never verified (nothing is reported missing).` : "choose a root."}`
      : blocked.length ? `Not verified now: ${blocked.join(", ")}. An offline root is never verified, so nothing on it is reported missing.` : "";
    const resumable = job && job.kind === "storage_verify" && job.state === "cancelled" && job.result?.depth === "deep" && job.result?.complete === false;
    setText(deepBtn.querySelector("span"), resumable ? "Resume deep verify" : "Deep verify");
    deepBtn.dataset.resume = resumable ? "1" : "";
  }

  // Only roles that are online and ticked; an offline root is never named in a request.
  function selectedRoles() {
    const st = roots.states();
    return M.TIER_ROLES.filter((r) => chosen.has(r) && M.isOnline(st, r));
  }

  async function start(depth) {
    const roles = selectedRoles();
    if (!roles.length) { paintButtons(); return; }
    messages.replaceChildren();
    try {
      const r = await ctx.api.post("/api/storage/verify", {depth, roles}, {expect: ["job_running", "root_offline"]});
      kept.depth.set(r.job_id, depth);
      watch(r.job_id);
    } catch (err) {
      if (err?.code === "job_running") {
        render(messages, notice("attention", "A verify is already running; following it."));
        watch(err.data?.job_id);
      } else if (err?.code === "root_offline") {
        render(messages, notice("error", `The ${err.data?.root || ""} root went offline: nothing was verified.`));
        roots.refresh();
      } else {
        render(messages, notice("error", `Verify could not start: ${errorText(err)}`));
      }
    }
  }

  async function pause() {
    if (!job) return;
    try { await ctx.api.cancelJob(job.id); } catch { /* toast */ }
  }

  function watch(jobId) {
    if (!jobId) return;
    follow?.stop();
    kept.jobId = jobId;
    panel.hidden = false;
    panel.dataset.job = jobId;
    follow = followJob(ctx, jobId, (j) => {
      job = j;
      panel.update(j);
      const deep = (j.result?.depth || kept.depth.get(j.id)) === "deep";
      panel.querySelector("strong").textContent = deep ? "Deep verify" : "Quick verify";
      panel.dataset.depth = deep ? "deep" : "quick";
      const btn = panel.querySelector(".st-job-head button");
      if (btn) btn.querySelector("span").textContent = deep ? "Pause" : "Stop";
      if (M.isTerminalJob(j)) showResult(j);
      paintButtons();
    });
  }

  function showResult(j) {
    const r = j.result;
    if (j.state === "failed") {
      render(findingsNode, notice("error", `Verify failed: ${j.error?.message || "error"} (${j.error?.error || "?"}).`));
      return;
    }
    if (!r) { findingsNode.replaceChildren(); return; }
    const total = M.findingsTotal(r.findings);
    const partial = r.complete === false;
    render(findingsNode, el("div.card.st-findings-card", {dataset: {complete: String(!partial), total: String(total), planId: r.plan_id || ""}},
      el("div.card-head.split",
        el("div", el("h2", `${r.depth === "deep" ? "Deep" : "Quick"} verify ${partial ? "paused" : "finished"}`),
          el("p", `${plural(r.checked, "photo")} checked${r.depth === "deep" ? ` · ${bytes(r.bytes_hashed)} hashed` : ""} · ${ago(j.finished_at)}`)),
        badge(partial ? "incomplete" : total ? `${count(total)} findings` : "all good", partial ? "attention" : total ? "attention" : "good")),
      partial ? el("div.inset", notice("attention", "Paused before the end. Deep verify continues from where it stopped the next time it starts (Resume).")) : null,
      el("table.table.dense.st-findings-table",
        el("thead", el("tr", el("th", "Finding"), el("th", "What it means"), el("th.size-col", "Count"), el("th", "Repair"))),
        el("tbody", M.findingRows(r.findings).map((f) => el("tr", {dataset: {finding: f.key, n: f.n}, class: f.n ? "has" : null},
          el("td", f.label), el("td.muted", f.desc), el("td.size-col", {class: f.n ? "attention" : "muted"}, count(f.n)), el("td.muted", f.repair))))),
      r.findings?.sidecar_stale ? el("div.inset.muted", "Stale sidecars need no repair plan: they show up as sidecar writes in the normal plan.") : null));
    repairView = null;
    repairHost.replaceChildren();
    if (r.plan_id) {
      repairView = createPlanView({ctx, roots, planId: r.plan_id, keys: {apply: keys.apply, approve: keys.approve},
        onApplied: (info) => { tracker.attach(info); repairView.refresh(); }});
      repairHost.append(el("div.card.st-repair-card", el("div.card-head", el("h2", "Repair plan"), el("p", "What verify proposes. Nothing changes until you apply it; forgetting assets needs its own approval.")), el("div.inset", repairView.node)));
      repairView.refresh();
    }
  }

  roots.on(paintButtons);

  async function init() {
    paintButtons();
    // The newest verify job: a running one is followed, a finished one shows its findings.
    let id = kept.jobId;
    if (!id) {
      try {
        const r = await ctx.api.get("/api/jobs?kind=storage_verify&limit=1", {quiet: true, signal: ctx.signal});
        id = r.jobs[0]?.id || null;
      } catch { /* none */ }
    }
    if (id) watch(id);
  }

  return {node, init, start, pause, get job() { return job; }, get repair() { return repairView; }, approveRepair: () => repairView?.approveHeld(), applyRepair: () => repairView?.applySelected()};
}
