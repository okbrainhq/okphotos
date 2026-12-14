// modules/settings.js - Settings / Activity (WP-D5). Tabs, one per route path:
//
//   #settings            the storage folders with probe results and online state (settings/roots.js),
//                        the settings object (settings/general.js), STATE and CACHE
//   #settings/activity   jobs, cancel, logs (settings/activity.js)
//   #settings/system     the WP-00 status page (settings/system.js)
//   #settings/kit        the D1 UI kit (settings/kit.js)
//
// With no library yet this is where the first run starts: the first save of the three folders
// creates the library (API.md 8.1); the other modules' empty states point here.
import {el, render} from "../lib/dom.js";
import {tabs} from "../lib/components.js";
import {CSS, createRootsModel, notice, linkButton} from "./storage/shared.js";
import {createRootsForm} from "./settings/roots.js";
import {createRecoveryCard} from "./settings/recovery.js";
import {createGeneralForm} from "./settings/general.js";
import {createActivity} from "./settings/activity.js";
import {buildSystem} from "./settings/system.js";
import {buildKit} from "./settings/kit.js";

const TABS = [
  {id: "settings", label: "Settings", glyph: "settings", key: "1"},
  {id: "activity", label: "Activity", glyph: "activity", key: "2"},
  {id: "system", label: "System", glyph: "computer", key: "3"},
  {id: "kit", label: "UI kit", glyph: "grid", key: "4"},
];
const tabFor = (route) => (TABS.some((t) => t.id === route?.path) ? route.path : "settings");
let tabset = null;

export default {
  async mount(root, ctx) {
    ctx.css(CSS);
    const fmt = (k) => ctx.keys.format(k);
    const roots = createRootsModel(ctx);
    let recovery = null;
    const general = createGeneralForm(ctx, {keys: {save: fmt("Mod+S")}});
    const rootsForm = createRootsForm(ctx, {roots, keys: {save: fmt("Mod+Shift+S"), probe: fmt("Shift+P")}, onConfigSaved: () => recovery?.load(true)});
    recovery = createRecoveryCard(ctx, {roots, onRestored: () => general.load()});
    const activity = createActivity(ctx, {keys: {refresh: fmt("R")}});
    const firstRun = el("div.st-firstrun", {hidden: true});
    const panels = {settings: el("div", firstRun, rootsForm.node, recovery.node, general.node), activity: el("div", activity.node), system: el("div"), kit: el("div")};
    tabset = tabs(TABS.map((t) => ({...t, panel: panels[t.id]})), {label: "Settings sections", value: tabFor(ctx.route), cls: "st-tabs",
      onChange: (id) => ctx.navigate(id === "settings" ? "#settings" : `#settings/${id}`)});
    const page = el("div.page.st-page", {dataset: {module: "settings"}},
      el("header.page-head", el("div", el("p.eyebrow", "Settings"), el("h1", {tabindex: "-1"}, "Settings"),
        el("p", "Storage folders, how storage behaves, jobs and logs, and the system."))),
      tabset.node);
    root.append(page);
    ctx.setTitle("Settings");
    buildSystem(ctx, panels.system);
    buildKit(ctx, panels.kit);

    for (const t of TABS) ctx.keys.register({keys: t.key, label: `${t.label} tab`, group: "Sections", run: () => ctx.navigate(t.id === "settings" ? "#settings" : `#settings/${t.id}`)});
    ctx.keys.register({keys: "Mod+S", label: "Save the settings", group: "Settings", allowInInput: true, run: () => { if (tabset.value === "settings") general.save(); }});
    ctx.keys.register({keys: "Mod+Shift+S", label: "Save the storage folders", group: "Settings", allowInInput: true, run: () => { if (tabset.value === "settings") rootsForm.save(); }});
    ctx.keys.register({keys: "Shift+P", label: "Probe every online storage folder", group: "Settings", run: () => rootsForm.probe()});
    ctx.keys.register({keys: "R", label: "Refresh the job list", group: "Activity", run: () => activity.load()});
    ctx.keys.register({keys: "X", label: "Cancel the newest running job", group: "Activity", when: () => tabset.value === "activity", run: () => activity.cancelNewest()});

    const paintFirstRun = () => {
      const none = roots.loaded && !roots.libraryId;
      firstRun.hidden = !none;
      if (!none) return;
      const configured = ["working", "picked", "backup"].every((role) => !!roots.get(role)?.path);
      render(firstRun, el("div.card.st-firstrun-card", el("div.inset", notice("attention",
        el("strong", configured ? "Storage folders configured (no catalog yet). " : "No library yet. "),
        configured
          ? "Select a valid catalog backup below to restore your catalog while keeping your storage folders and settings, or click Create the library above for a brand-new empty catalog."
          : "If local var storage was lost or this is a new setup, set your Working, Picked, and Backup folders below and click Save storage folders only to list and restore existing backups—or click Create the library to start fresh. ",
        !configured ? linkButton("Restore from another folder", "#backup/restore", {glyph: "backup"}) : null))));
    };
    roots.on(paintFirstRun);
    activity.load();
    await roots.refresh();
    await Promise.all([general.load(), recovery.load()]);
    page.dataset.ready = String(Date.now());
    globalThis.okphotosSettings = {roots, rootsForm, recovery, general, activity};
  },
  onRoute(route) { tabset?.select(tabFor(route)); },
  unmount() { tabset = null; globalThis.okphotosSettings = null; },
};
