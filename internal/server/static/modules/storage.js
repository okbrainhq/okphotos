// modules/storage.js - the Storage module (WP-D5): the root status of the three storage folders
// (live from `root` events), the progress of an applied batch, and five sections:
//
//   #storage          Plan: the pending plan grouped by kind, Apply, held demotions (plan.js)
//   #storage/ops      Operation log with filters and paging (ops.js)
//   #storage/verify   Verify quick and deep, findings and the repair plan (verify.js)
//   #storage/trash    Trash: restore, empty (trash.js)
//   #storage/usage    Tier and cache usage (usage.js)
//
// When a root is not online it is shown as such and nothing is attempted on it: the actions that
// need it are disabled with the reason, and no request names it. Without a library (409
// no_library) the module points at Settings, where the roots are set.
// Pure logic: storage/model.js. Styles: modules/storage.css (shared with Backup and Settings).
import {el, render} from "../lib/dom.js";
import {tabs, button} from "../lib/components.js";
import {CSS, createRootsModel, rootTile, unavailableState} from "./storage/shared.js";
import {createPlanView} from "./storage/plan.js";
import {createApplyTracker} from "./storage/apply.js";
import {createOpsLog} from "./storage/ops.js";
import {createVerify} from "./storage/verify.js";
import {createTrash} from "./storage/trash.js";
import {createUsage} from "./storage/usage.js";

const TABS = [
  {id: "plan", label: "Plan", glyph: "pending", key: "1"},
  {id: "ops", label: "Operations", glyph: "menu", key: "2"},
  {id: "verify", label: "Verify", glyph: "shield", key: "3"},
  {id: "trash", label: "Trash", glyph: "trash", key: "4"},
  {id: "usage", label: "Usage", glyph: "drive", key: "5"},
];
const KEYS = {apply: "A", approve: "Shift+A", cancel: "X", retry: "Shift+R", quick: "V", deep: "Shift+V", pause: "P", empty: "Shift+Delete", restore: "U", all: "Mod+A"};

// Survives leaving and re-entering the module: the batch being followed.
const kept = {apply: null};
let instance = null;

export default {
  async mount(root, ctx) {
    instance = createStorage(root, ctx);
    await instance.start();
  },
  onRoute(route) { instance?.onRoute(route); },
  unmount() { instance = null; if (globalThis.okphotosStorage) globalThis.okphotosStorage = null; },
};

const tabFor = (route) => (TABS.some((t) => t.id === route?.path) ? route.path : "plan");

function createStorage(root, ctx) {
  ctx.css(CSS);
  const fmt = (k) => ctx.keys.format(k);
  const roots = createRootsModel(ctx);
  const rootsNode = el("div.st-roots", {"aria-live": "polite"});
  const gate = el("div.st-gate", {hidden: true});
  const tracker = createApplyTracker(ctx, {keys: {cancel: fmt(KEYS.cancel), retry: fmt(KEYS.retry)}, onFinished: () => { plan.refreshSoon(0); ops.reload(); roots.refresh(); }, onDismiss: () => { kept.apply = null; }});
  const plan = createPlanView({ctx, roots, keys: {apply: fmt(KEYS.apply), approve: fmt(KEYS.approve)}, onApplied: (info) => onApplied(info)});
  const ops = createOpsLog(ctx, {keys: {retry: fmt(KEYS.retry)}});
  const verify = createVerify(ctx, {roots, tracker, keys: {quick: fmt(KEYS.quick), deep: fmt(KEYS.deep), pause: fmt(KEYS.pause), apply: fmt(KEYS.apply), approve: fmt(KEYS.approve)}});
  const trash = createTrash(ctx, {roots, keys: {empty: fmt(KEYS.empty), restore: fmt(KEYS.restore), all: fmt(KEYS.all)}});
  const usage = createUsage(ctx, {roots});

  const planCard = el("div.card.st-plan-card",
    el("div.card-head", el("h2", "Pending plan"), el("p", "The difference between what the catalog wants and what the roots hold, grouped by operation. Nothing moves until you apply it.")),
    el("div.inset", plan.node));
  const panels = {plan: el("div", planCard), ops: el("div", ops.node), verify: el("div", verify.node), trash: el("div", trash.node), usage: el("div", usage.node)};
  const tabset = tabs(TABS.map((t) => ({...t, panel: panels[t.id]})), {label: "Storage sections", value: tabFor(ctx.route), cls: "st-tabs",
    onChange: (id) => ctx.navigate(id === "plan" ? "#storage" : `#storage/${id}`)});
  const refreshBtn = button("Refresh", () => refreshAll(), {glyph: "refresh", keys: fmt("R")});
  const page = el("div.page.st-page", {dataset: {module: "storage"}},
    el("header.page-head", el("div", el("p.eyebrow", "Storage"), el("h1", {tabindex: "-1"}, "Storage"),
      el("p", "Plan and apply, operations, verification, trash and usage of the working, picked and backup folders.")), el("div.actions", refreshBtn)),
    el("div.card.st-roots-card", el("div.card-head.split", el("div", el("h2", "Storage folders"), el("p", "Live state of each root. A root that is not online is never written to, and nothing on it is reported missing.")),
      button("Settings", () => ctx.navigate("#settings"), {kind: "small quiet", glyph: "settings"})), el("div.inset", rootsNode)),
    gate, tracker.node, tabset.node);
  root.append(page);
  let hasLibrary = null;
  const loaded = new Set();

  function paintRoots() {
    render(rootsNode, ...roots.roots.map(rootTile));
    page.dataset.roots = roots.roots.map((r) => `${r.role}:${r.state}`).join(",");
    plan.repaint();
  }
  roots.on(paintRoots);

  function onApplied(info) {
    if (!info?.job_id) return;
    kept.apply = info;
    tracker.attach(info);
  }

  async function checkLibrary() {
    // The plan answers 409 no_library before the roots are set (API.md 1.5).
    try {
      await ctx.api.get("/api/storage/plan", {quiet: true, signal: ctx.signal});
      hasLibrary = true;
    } catch (err) {
      if (err?.name === "AbortError") return;
      hasLibrary = false;
      const unset = ["working", "picked"].find((r) => roots.get(r)?.state === "unset") || null;
      render(gate, unavailableState(err, {what: "Storage", retry: () => refreshAll(), unset}));
    }
    gate.hidden = hasLibrary;
    tabset.node.hidden = !hasLibrary;
    page.dataset.library = hasLibrary ? "1" : "0";
  }

  function show(tab) {
    tabset.select(tab);
    if (!hasLibrary || loaded.has(tab)) return;
    loaded.add(tab);
    if (tab === "plan") plan.refresh();
    else if (tab === "ops") ops.reload();
    else if (tab === "verify") verify.init();
    else if (tab === "trash") trash.reload();
    else if (tab === "usage") usage.load();
  }

  async function refreshAll() {
    await roots.refresh();
    await checkLibrary();
    loaded.clear();
    if (!hasLibrary) return;
    plan.refresh();
    loaded.add("plan");
    show(tabFor(ctx.route));
  }

  // Live updates.
  ctx.events.on("plan", (ev) => { if (hasLibrary && ev.plan_id !== plan.planId) plan.refreshSoon(300); });
  ctx.events.on("root", (ev) => { if (hasLibrary && ev?.role !== "backup" && ev?.role !== "previews") plan.refreshSoon(200); });
  ctx.events.on("settings", () => { if (hasLibrary) plan.refreshSoon(200); });
  ctx.events.on("reconnect", () => refreshAll());
  ctx.events.on("job", ({job}) => {
    // An apply started elsewhere (the policy, or another tab) is followed here too.
    if (job.kind === "storage_apply" && (job.state === "queued" || job.state === "running") && tracker.current?.job_id !== job.id) {
      onApplied({job_id: job.id, batch_id: plan.plan?.in_flight?.batch_id ?? null, kinds: [], what: "plan"});
    }
    // The first library (PUT roots or a restore) makes the module usable without a reload.
    if (hasLibrary === false && job.state === "done" && (job.kind === "restore" || job.kind === "storage_probe")) refreshAll();
  });

  // Keys: registered with the D1 key manager, so the cheat sheet lists them.
  for (const t of TABS) ctx.keys.register({keys: t.key, label: `${t.label} section`, group: "Sections", run: () => ctx.navigate(t.id === "plan" ? "#storage" : `#storage/${t.id}`)});
  const inPlan = () => tabset.value === "plan";
  ctx.keys.register({keys: KEYS.apply, label: "Apply the selected plan groups (held demotions excluded)", group: "Plan", run: () => { if (!inPlan()) ctx.navigate("#storage"); plan.applySelected(); }});
  ctx.keys.register({keys: KEYS.approve, label: "Approve held demotions (or forget, in a repair plan)", group: "Plan", run: () => {
    if (tabset.value === "verify" && verify.repair) return verify.approveRepair();
    if (!inPlan()) ctx.navigate("#storage");
    return plan.approveHeld();
  }});
  ctx.keys.register({keys: KEYS.cancel, label: "Cancel the running apply", group: "Plan", run: () => tracker.cancel()});
  ctx.keys.register({keys: KEYS.retry, label: "Retry failed operations", group: "Operations", run: () => { if (!tracker.retryFailed()) ops.retryAllFailed(); }});
  ctx.keys.register({keys: "R", label: "Refresh", group: "Sections", run: () => refreshAll()});
  ctx.keys.register({keys: KEYS.quick, label: "Quick verify", group: "Verify", run: () => { ctx.navigate("#storage/verify"); verify.start("quick"); }});
  ctx.keys.register({keys: KEYS.deep, label: "Deep verify (or resume it)", group: "Verify", run: () => { ctx.navigate("#storage/verify"); verify.start("deep"); }});
  ctx.keys.register({keys: KEYS.pause, label: "Pause the running verify (deep resumes later)", group: "Verify", run: () => verify.pause()});
  ctx.keys.register({keys: [KEYS.empty, "Shift+Backspace"], label: "Empty the trash… (asks first)", group: "Trash", run: () => { ctx.navigate("#storage/trash"); trash.emptyTrash(); }});
  ctx.keys.register({keys: KEYS.restore, label: "Restore the selected trashed photos", group: "Trash", when: () => tabset.value === "trash", run: () => trash.restoreSelected()});
  ctx.keys.register({keys: KEYS.all, label: "Select every trashed photo", group: "Trash", when: () => tabset.value === "trash", run: () => trash.selectAll()});

  globalThis.okphotosStorage = {roots, plan, tracker, ops, verify, trash, usage, tabs: tabset};

  return {
    async start() {
      ctx.setTitle("Storage");
      paintRoots();
      await roots.refresh();
      await checkLibrary();
      if (!hasLibrary) { page.dataset.ready = String(Date.now()); return; }
      if (kept.apply) tracker.attach(kept.apply);
      show(tabFor(ctx.route));
      if (!loaded.has("plan")) { loaded.add("plan"); plan.refresh(); }
      // Follow an apply that is already running.
      const running = [...(ctx.store.get().jobs?.values() || [])].find((j) => j.kind === "storage_apply" && (j.state === "running" || j.state === "queued"));
      if (running && tracker.current?.job_id !== running.id) {
        await plan.refresh();
        onApplied({job_id: running.id, batch_id: plan.plan?.in_flight?.batch_id ?? null, kinds: [], what: "plan"});
      }
      page.dataset.ready = String(Date.now());
    },
    onRoute(route) { show(tabFor(route)); },
  };
}
