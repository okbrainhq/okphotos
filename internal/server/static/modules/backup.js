// modules/backup.js - the Backup module (WP-D5): catalog snapshots, schedule, retention, "Back up
// now", and the restore flow.
//
//   #backup           Snapshots: state, Back up now, schedule, retention, snapshot list (backup/overview.js)
//   #backup/restore   Restore from a backup (backup/restore.js)
//
// Without a library (409 no_library) the restore flow is where a new install starts; the empty
// state also points at Settings, where the roots are set.
import {el, render} from "../lib/dom.js";
import {tabs, button} from "../lib/components.js";
import {CSS, createRootsModel, linkButton, notice} from "./storage/shared.js";
import {createOverview} from "./backup/overview.js";
import {createRestore} from "./backup/restore.js";

const TABS = [
  {id: "snapshots", label: "Snapshots", glyph: "backup", key: "1"},
  {id: "restore", label: "Restore", glyph: "undo", key: "2"},
];
const tabFor = (route) => (route?.path === "restore" ? "restore" : "snapshots");

export default {
  async mount(root, ctx) {
    ctx.css(CSS);
    const roots = createRootsModel(ctx);
    const fmt = (k) => ctx.keys.format(k);
    const overview = createOverview(ctx, {roots, keys: {run: fmt("B"), list: fmt("L"), save: fmt("Mod+S")}});
    const restore = createRestore(ctx, {roots, keys: {restore: fmt("Shift+R")}});
    const firstRun = el("div.st-firstrun", {hidden: true});
    const tabset = tabs([
      {...TABS[0], panel: el("div", overview.node)},
      {...TABS[1], panel: el("div", restore.node)},
    ], {label: "Backup sections", value: tabFor(ctx.route), cls: "st-tabs", onChange: (id) => ctx.navigate(id === "restore" ? "#backup/restore" : "#backup")});
    const page = el("div.page.st-page", {dataset: {module: "backup"}},
      el("header.page-head", el("div", el("p.eyebrow", "Backup"), el("h1", {tabindex: "-1"}, "Backup"),
        el("p", "Catalog snapshots on the backup root, their schedule, and restore.")),
      el("div.actions", button("Restore…", () => ctx.navigate("#backup/restore"), {glyph: "undo", keys: fmt("Shift+R")}))),
      firstRun, tabset.node);
    root.append(page);
    this._tabset = tabset;
    ctx.setTitle("Backup");

    for (const t of TABS) ctx.keys.register({keys: t.key, label: `${t.label} section`, group: "Sections", run: () => ctx.navigate(t.id === "restore" ? "#backup/restore" : "#backup")});
    ctx.keys.register({keys: "B", label: "Back up now", group: "Backup", run: () => { ctx.navigate("#backup"); overview.run(); }});
    ctx.keys.register({keys: "L", label: "Check the backup folder (list its snapshots)", group: "Backup", run: () => overview.listRoot()});
    ctx.keys.register({keys: "Mod+S", label: "Save the schedule", group: "Backup", allowInInput: true, run: () => overview.save()});
    ctx.keys.register({keys: "Shift+R", label: "Restore from a backup…", group: "Backup", run: () => ctx.navigate("#backup/restore")});

    await roots.refresh();
    const ok = await overview.load();
    if (!ok && overview.node.dataset.unavailable === "no_library") {
      firstRun.hidden = false;
      render(firstRun, el("div.card", el("div.inset", notice("attention", el("strong", "No library yet. "),
        "Restore a catalog from a backup below, or create a new library by setting the storage folders in Settings. ", linkButton("Set up storage folders", "#settings", {glyph: "settings"})))));
      if (tabFor(ctx.route) !== "restore") ctx.navigate("#backup/restore", {replace: true});
    }
    await restore.load();
    page.dataset.ready = String(Date.now());
    globalThis.okphotosBackup = {overview, restore, roots};
  },
  onRoute(route) { this._tabset?.select(tabFor(route)); },
  unmount() { this._tabset = null; globalThis.okphotosBackup = null; },
};
