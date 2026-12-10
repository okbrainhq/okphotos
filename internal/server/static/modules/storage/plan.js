// modules/storage/plan.js - plan review (API.md 8.2, 8.3; PLAN 6.6): the operations grouped by
// kind with counts and bytes, each group expandable to its photos (a virtual list), a checkbox per
// group for the general Apply, and the held groups (demotions; `forget` in a repair plan) with
// their own explicit approval. The general Apply never includes a held group: it sends `kinds`
// explicitly, without them.
//
// Used for the sync plan (Storage → Plan) and for a verify's repair plan (Storage → Verify).
import {el, setText, render} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {button, badge, setTip} from "../../lib/components.js";
import {bytes, count, plural, ago} from "../../lib/format.js";
import * as M from "./model.js";
import {createVirtualList} from "./vlist.js";
import {confirmExplicit, errorText, notice, unavailableState} from "./shared.js";

// opts: ctx, roots (shared.createRootsModel), planId (null: the current sync plan; "r_…": a
// repair plan), onApplied({job_id, batch_id, kinds}), keys {apply, approve} for the hints.
export function createPlanView({ctx, roots, planId = null, onApplied = null, keys = {}}) {
  const repair = !!planId;
  const deselected = new Set(); // kinds the owner unticked (kept across refreshes)
  const lists = new Map(); // kind -> {vlist, planId}
  const expanded = new Set();
  let plan = null;
  let loadErr = null;
  let busy = false;
  let seq = 0;

  const head = el("div.st-plan-head");
  const groupsNode = el("div.st-groups", {role: "list", "aria-label": repair ? "Repair plan groups" : "Plan groups"});
  const heldNode = el("div.st-held");
  const messages = el("div.st-plan-messages");
  const applyBtn = button("Apply", () => applySelected(), {kind: "primary", glyph: "play", keys: keys.apply || null, cls: "st-apply"});
  const applyInfo = el("span.st-apply-info.muted");
  const foot = el("div.st-plan-foot", applyBtn, applyInfo);
  const node = el("div.st-plan", {dataset: {kind: repair ? "repair" : "sync"}}, messages, head, groupsNode, foot, heldNode);

  async function refresh() {
    const my = ++seq;
    try {
      const p = await ctx.api.get(`/api/storage/plan${repair ? `?plan_id=${encodeURIComponent(planId)}` : ""}`, {quiet: true, signal: ctx.signal});
      if (my !== seq) return;
      const changed = plan?.plan_id !== p.plan_id;
      plan = p;
      loadErr = null;
      paint();
      if (changed) for (const kind of expanded) openList(kind, {keepScroll: true});
    } catch (err) {
      if (err?.name === "AbortError" || my !== seq) return;
      loadErr = err;
      paint();
    }
  }

  function states() { return roots.states(); }

  function paint() {
    node.dataset.planId = plan?.plan_id || "";
    if (loadErr) {
      if (loadErr.code === "plan_stale" && repair) {
        render(head, notice("attention", "This repair plan is no longer current: a newer verify of the same roots finished, or it is older than 24 hours. Run verify again."));
      } else {
        render(head, unavailableState(loadErr, {what: "The plan", retry: () => refresh()}));
      }
      groupsNode.replaceChildren();
      heldNode.replaceChildren();
      foot.hidden = true;
      return;
    }
    if (!plan) { render(head, el("span.spinner")); foot.hidden = true; return; }
    foot.hidden = false;
    const st = states();
    const inflight = plan.in_flight || {};
    render(head, 
      el("div.st-plan-summary",
        el("strong", plan.totals.count ? `${plural(plan.totals.count, "operation")} · ${bytes(plan.totals.bytes)}` : "Nothing to apply"),
        el("span.muted", ` · ${repair ? "repair plan from verify" : "computed"} ${ago(plan.computed_at)}`),
        repair ? null : el("span.muted", ` · policy ${plan.policy?.apply || "manual"}${plan.policy?.auto_demote ? ", demotions applied automatically" : ""}`)),
      !repair && (inflight.store || inflight.ops || inflight.batch_id) ? el("div.st-inflight.muted", {dataset: {store: inflight.store || 0, ops: inflight.ops || 0}},
        "Outside this plan: ",
        [inflight.store ? plural(inflight.store, "store") + " from imports" : null, inflight.ops ? `${plural(inflight.ops, "operation")} queued, running, retrying or blocked` : null, inflight.batch_id ? `batch ${inflight.batch_id} is being applied` : null].filter(Boolean).join(" · "),
        ". A photo with a live operation gets nothing new until it ends.") : null);

    // Groups: everything but the held ones (those get their own approval below). Group nodes are
    // kept per kind and updated in place, so an open list keeps its scroll position and focus.
    place(groupsNode, plan.groups.filter((g) => !g.held).map((g) => groupShell(g, st)));
    const kinds = M.applyKinds(plan, new Set(M.selectableKinds(plan, st).filter((k) => !deselected.has(k))), st);
    const t = M.totalsOf(plan, kinds);
    applyBtn.disabled = busy || !kinds.length;
    applyBtn.dataset.kinds = kinds.join(",");
    setText(applyBtn.querySelector("span"), kinds.length ? `Apply ${plural(t.count, "operation")}` : "Apply");
    const heldCount = M.heldGroups(plan).reduce((s, g) => s + g.count, 0);
    applyInfo.textContent = kinds.length
      ? `${bytes(t.bytes)} · ${kinds.map((k) => M.kindLabel(k).toLowerCase()).join(", ")}${heldCount ? ` · ${plural(heldCount, "held operation")} not included` : ""}`
      : plan.totals.count ? reasonNothing(plan, st) : "The catalog and the storage roots agree.";

    // Held groups: a separate approval each.
    const autoNote = !repair && !plan.groups.some((g) => g.kind === "demote" && g.held) && plan.policy?.auto_demote;
    place(heldNode, [...plan.groups.filter((g) => g.held && g.count > 0).map((g) => heldShell(g, st)), ...(autoNote ? [autoNoteNode] : [])]);
  }
  const autoNoteNode = notice("", "auto_demote is on: demotions are applied with the rest of the plan (Settings).");

  // Puts exactly `nodes` into `parent`, in order, moving only what is out of place.
  function place(parent, nodes) {
    nodes.forEach((n, i) => { if (parent.children[i] !== n) parent.insertBefore(n, parent.children[i] || null); });
    while (parent.children.length > nodes.length) parent.lastElementChild.remove();
  }

  function reasonNothing(p, st) {
    const blocked = p.groups.filter((g) => !g.held && g.count && M.groupStatus(g, st).fullyBlocked);
    if (blocked.length) return `Blocked: ${blocked.map((g) => `${M.kindLabel(g.kind).toLowerCase()} (${M.groupStatus(g, st).reason})`).join("; ")}.`;
    if (p.groups.every((g) => g.held || !g.count)) return "Only held operations are pending; they need your approval below.";
    return "Select at least one group.";
  }

  const shells = new Map(); // "group:kind" | "held:kind" -> shell node with its parts

  function groupShell(g, st) {
    let sh = shells.get(`group:${g.kind}`);
    if (!sh) {
      const box = el("input", {type: "checkbox", "aria-label": `Include ${M.kindLabel(g.kind)} in Apply`});
      box.addEventListener("change", () => {
        if (box.checked) deselected.delete(g.kind); else deselected.add(g.kind);
        paint();
      });
      const toggle = button("Show photos", () => toggleList(g.kind), {kind: "small quiet", glyph: "chevron", cls: "st-group-toggle"});
      const parts = {box, toggle, count: el("span.st-group-count"), bytes: el("span.st-group-bytes"), badges: el("span.st-group-badges"),
        reason: el("span.st-group-reason"), items: el("div.st-group-items")};
      sh = el("div.st-group", {role: "listitem", dataset: {kind: g.kind}},
        el("div.st-group-row", el("label.st-group-check", box, el("span.st-group-label", M.kindLabel(g.kind))), parts.count, parts.bytes, parts.badges, toggle),
        el("div.st-group-desc.muted", M.KIND_META[g.kind]?.desc || "", parts.reason),
        parts.items);
      sh.parts = parts;
      shells.set(`group:${g.kind}`, sh);
    }
    const s = M.groupStatus(g, st);
    const p = sh.parts;
    const selectable = !s.empty && !s.fullyBlocked;
    p.box.disabled = !selectable;
    p.box.checked = selectable && !deselected.has(g.kind);
    setText(p.count, count(g.count));
    setText(p.bytes, g.count ? bytes(g.bytes) : "–");
    render(p.badges, ...(s.fullyBlocked ? [badge("blocked", "error", {title: s.reason})] : s.partlyBlocked ? [badge(`${count(g.blocked)} blocked`, "attention", {title: s.reason})] : []));
    setText(p.reason, s.reason ? ` ${s.fullyBlocked ? "Not applied now: " : ""}${s.reason}.` : "");
    paintToggle(p.toggle, g, s.empty);
    sh.classList.toggle("is-empty", s.empty);
    Object.assign(sh.dataset, {count: String(g.count), blocked: s.fullyBlocked ? "all" : s.partlyBlocked ? "some" : "none", selected: String(p.box.checked)});
    attachList(g.kind, p.items);
    return sh;
  }

  function heldShell(g, st) {
    let sh = shells.get(`held:${g.kind}`);
    const isForget = g.kind === "forget";
    if (!sh) {
      const approve = button("Approve", () => approveHeld(g.kind), {kind: isForget ? "destructive" : "", glyph: "check", keys: keys.approve || null, cls: "st-approve"});
      approve.dataset.kind = g.kind;
      const toggle = button("Show photos", () => toggleList(g.kind), {kind: "small quiet", glyph: "chevron", cls: "st-group-toggle"});
      const parts = {approve, toggle, title: el("strong"), reason: el("p.st-group-reason.error"), items: el("div.st-group-items")};
      sh = el("div.st-held-block", {dataset: {kind: g.kind}},
        el("div.st-held-head", icon("lock"), parts.title, badge("held", "attention"), el("span.st-spacer"), toggle),
        el("p.muted", isForget
          ? "These assets have no intact copy anywhere. Forgetting removes them from the catalog; a bad copy on the root is left where it is. The general Apply never includes this group."
          : "Unpicked photos go back to the working root, and their picked copy is released after the copy is verified. This lowers the replica count, so demotions are never part of the general Apply and never run unattended while auto_demote is off."),
        parts.reason, el("div.actions", approve), parts.items);
      sh.parts = parts;
      shells.set(`held:${g.kind}`, sh);
    }
    const s = M.groupStatus(g, st);
    const p = sh.parts;
    const one = M.KIND_META[g.kind]?.one || "operation";
    setText(p.title, `${M.kindLabel(g.kind)}: ${plural(g.count, one)} · ${bytes(g.bytes)}`);
    setText(p.approve.querySelector("span"), isForget ? `Approve forgetting ${plural(g.count, "asset")}…` : `Approve ${plural(g.count, one)}…`);
    p.approve.disabled = busy || s.fullyBlocked;
    p.reason.hidden = !s.fullyBlocked;
    setText(p.reason, s.fullyBlocked ? `Not possible now: ${s.reason}. Nothing is attempted on a root that is not online.` : "");
    paintToggle(p.toggle, g, false);
    Object.assign(sh.dataset, {count: String(g.count), blocked: s.fullyBlocked ? "all" : "none"});
    attachList(g.kind, p.items);
    return sh;
  }

  function paintToggle(t, g, disabled) {
    const open = expanded.has(g.kind);
    setText(t.querySelector("span"), open ? "Hide photos" : "Show photos");
    t.setAttribute("aria-expanded", String(open));
    t.disabled = disabled;
  }

  function attachList(kind, host) {
    const l = lists.get(kind);
    if (expanded.has(kind) && l) { if (l.vlist.node.parentNode !== host) host.append(l.vlist.node); }
    else host.replaceChildren();
  }

  function toggleList(kind) {
    if (expanded.has(kind)) {
      expanded.delete(kind);
      lists.get(kind)?.vlist.dispose();
      lists.delete(kind);
      paint();
    } else {
      expanded.add(kind);
      openList(kind);
      paint();
    }
  }

  function openList(kind, {keepScroll = false} = {}) {
    const g = plan?.groups.find((x) => x.kind === kind);
    if (!g) { expanded.delete(kind); return; }
    const pid = plan.plan_id;
    const fetchPage = async (after, limit, signal) => {
      try {
        return await ctx.api.get(`/api/storage/plan/items${ctx.api.query({plan_id: pid, kind, after, limit})}`, {quiet: true, signal});
      } catch (err) {
        if (err?.code === "plan_stale" && !repair) refreshSoon();
        throw err;
      }
    };
    let l = lists.get(kind);
    if (l && l.planId === pid) return;
    if (l) {
      l.planId = pid;
      l.vlist.reset({fetchPage, total: g.count, keepScroll});
      return;
    }
    const vlist = createVirtualList({
      fetchPage, total: g.count, key: (it) => `${it.kind}:${it.asset_id ?? it.name}:${it.src?.path ?? ""}`, rowHeight: 28, height: Math.min(360, Math.max(84, g.count * 28 + 4)),
      label: `${M.kindLabel(kind)}: photos`, renderRow: renderItem, cls: "st-items",
    });
    lists.set(kind, {vlist, planId: pid});
    vlist.reset({fetchPage, total: g.count});
  }

  function renderItem(row, it) {
    if (!it) { render(row, el("span.muted", "Loading…")); return; }
    const path = (p) => (p ? `${p.root}:${p.path}` : "–");
    render(row, 
      el("span.st-i-name", it.name || "–"),
      el("span.st-i-path.muted", it.src && it.dst ? [path(it.src), " → ", path(it.dst)] : path(it.dst || it.src)),
      el("span.st-i-size", it.kind === "sidecar_put" ? "" : bytes(it.size)),
      it.blocked ? badge("blocked", "attention", {title: "Its root is not online: it waits until the root returns."}) : el("span"));
    row.dataset.blocked = it.blocked ? "1" : "";
    if (it.blocked) setTip(row, `${it.name}: waits for an offline root`);
  }

  let refreshTimer = 0;
  function refreshSoon(ms = 250) { clearTimeout(refreshTimer); refreshTimer = setTimeout(refresh, ms); }
  ctx.onCleanup(() => { clearTimeout(refreshTimer); for (const l of lists.values()) l.vlist.dispose(); });

  // ---- apply ------------------------------------------------------------------------------------
  async function post(kinds, what) {
    busy = true;
    paint();
    try {
      const r = await ctx.api.post("/api/storage/apply", {plan_id: plan.plan_id, kinds}, {expect: ["plan_stale", "job_running", "plan_empty", "root_offline"]});
      showMessage(null);
      onApplied?.({...r, kinds, what});
      return r;
    } catch (err) {
      if (err?.code === "plan_stale") {
        showMessage(notice("attention", "The plan changed since you reviewed it, so nothing was started. Review the new plan below and apply again."));
        await refresh();
      } else if (err?.code === "job_running") {
        showMessage(notice("attention", "Another apply is already running (", el("code", err.data?.job_id || "?"), "). Its progress is shown here; apply again when it has finished."));
        onApplied?.({job_id: err.data?.job_id, batch_id: plan?.in_flight?.batch_id ?? null, kinds: [], what: "running", attached: true});
      } else if (err?.code === "plan_empty") {
        showMessage(notice("attention", "Nothing was selected to apply."));
        await refresh();
      } else if (err?.name !== "AbortError") {
        showMessage(notice("error", `Apply failed: ${errorText(err)}`));
      }
      return null;
    } finally {
      busy = false;
      paint();
    }
  }

  function showMessage(n) {
    render(messages, ...(n ? [n] : []));
  }

  async function applySelected() {
    if (!plan || busy) return;
    const st = states();
    const kinds = M.applyKinds(plan, new Set(M.selectableKinds(plan, st).filter((k) => !deselected.has(k))), st);
    if (!kinds.length) {
      showMessage(notice("attention", reasonNothing(plan, st)));
      return;
    }
    const t = M.totalsOf(plan, kinds);
    const held = M.heldGroups(plan);
    const blockedSome = plan.groups.filter((g) => kinds.includes(g.kind) && M.groupStatus(g, st).partlyBlocked);
    const ok = await ctx.ui.confirm({
      title: `Apply ${plural(t.count, "operation")}?`,
      message: `${kinds.map((k) => `${count(plan.groups.find((g) => g.kind === k).count)} ${M.kindLabel(k).toLowerCase()}`).join(", ")} · ${bytes(t.bytes)}.`,
      body: el("div.st-confirm-notes",
        el("p.muted", "Copies come first; originals are released only after every copy of the batch is verified. A cancelled or interrupted batch loses nothing."),
        held.length ? el("p.attention", `Not included: ${held.map((g) => `${plural(g.count, M.KIND_META[g.kind]?.one || "operation")} (held)`).join(", ")}.`) : null,
        blockedSome.length ? el("p.attention", `${blockedSome.map((g) => `${count(g.blocked)} ${M.kindLabel(g.kind).toLowerCase()}`).join(", ")} wait for a root that is not online and run when it returns.`) : null),
      confirmLabel: "Apply",
    });
    if (!ok) return;
    await post(kinds, "plan");
  }

  async function approveHeld(kind = null) {
    if (!plan || busy) return;
    const held = M.heldGroups(plan).filter((g) => !kind || g.kind === kind);
    const g = held[0];
    if (!g) {
      showMessage(notice("", repair ? "Nothing in this plan waits for approval." : "No demotions wait for approval."));
      return;
    }
    const st = states();
    const s = M.groupStatus(g, st);
    if (s.fullyBlocked) {
      showMessage(notice("attention", `${M.kindLabel(g.kind)} cannot run now: ${s.reason}. Nothing was sent.`));
      return;
    }
    const isForget = g.kind === "forget";
    const ok = await confirmExplicit(ctx.ui, {
      title: isForget ? `Forget ${plural(g.count, "asset")}?` : `Approve ${plural(g.count, "demotion")}?`,
      message: isForget
        ? `${plural(g.count, "asset")} with no intact copy anywhere will be removed from the catalog. This cannot be undone from OKPhotos.`
        : `${plural(g.count, "photo")} (${bytes(g.bytes)}) move back to the working root. Each picked copy is released only after its working copy is verified.`,
      confirmLabel: isForget ? `Forget ${plural(g.count, "asset")}` : `Apply ${plural(g.count, "demotion")}`,
      typed: isForget ? "FORGET" : null,
      destructive: isForget,
    });
    if (!ok) return;
    await post([g.kind], "approval");
  }

  return {
    node, refresh, refreshSoon, applySelected, approveHeld,
    get plan() { return plan; },
    get planId() { return plan?.plan_id ?? null; },
    lists: () => lists,
    repaint: paint,
  };
}
