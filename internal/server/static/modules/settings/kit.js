// modules/settings/kit.js - Settings → UI kit: every base component of D1, for trying dialogs,
// toasts, menus and the keyboard manager. Moved here unchanged from the D1 placeholder of
// modules/settings.js.
import {el, setText} from "../../lib/dom.js";
import {icon, iconNames} from "../../lib/icons.js";
import {tabs, button, iconButton, badge, progressBar, segmented, slider, field, textInput, select, checkbox, panelSection, sidebar, splitPane, table, kbd, setTip} from "../../lib/components.js";
import {bytes} from "../../lib/format.js";

// ---- UI kit --------------------------------------------------------------------------------------------
export function buildKit(ctx, panel) {
  const ui = ctx.ui;
  const demo = (title, ...body) => el("div.card", el("div.card-head", el("h2", title)), el("div.inset", body));

  const bar = progressBar({done: 35, total: 100});
  const indet = progressBar({total: 0});
  const sliderOut = el("span.muted", "–");
  const s1 = slider({label: "Exposure", min: -5, max: 5, step: 0.05, value: 0.35, format: (v) => `${v >= 0 ? "+" : ""}${v.toFixed(2)} EV`, onInput: (v) => setText(sliderOut, v.toFixed(2))});
  const s2 = slider({label: "Sharpening", min: 0, max: 150, step: 1, value: 40, reset: 40});
  const iconsGrid = el("div.kit-icons", iconNames().map((n) => setTip(el("span", icon(n)), n)));

  const sideDemo = el("div.kit-demo-side", sidebar(el("div", panelSection("Folders", el("p.muted", "A resizable side panel")), panelSection("Collections", el("p.muted", "Collapsed section"), {open: false})), {side: "left", width: 170, min: 120, max: 260, label: "Demo panel"}), el("div.kit-demo-main", "Main area. Drag or focus the edge and use the arrow keys."));
  const splitDemo = el("div.kit-demo-split", splitPane(el("div", "First pane"), el("div", "Second pane"), {initial: 0.4, label: "Demo divider"}));

  const menuBtn = button("Context menu", (e) => ui.contextMenu(e.currentTarget, [
    {label: "Set 3 stars", glyph: "star", keys: "3", run: () => ui.toast({kind: "info", title: "Menu", message: "3 stars"})},
    {label: "Flag as pick", glyph: "flag", keys: "P", run: () => {}},
    {label: "Show filter bar", checked: true, run: () => {}},
    "-",
    {label: "Disabled item", disabled: true},
    {label: "Move to trash", glyph: "trash", danger: true, run: () => ui.toast({kind: "warn", title: "Trash", message: "Demo only"})},
  ], {label: "Demo menu"}), {glyph: "more"});
  const kitCtx = el("p.muted", "Right-click this line for a context menu.");
  kitCtx.addEventListener("contextmenu", (e) => { e.preventDefault(); ui.contextMenu(e, [{label: "Copy", glyph: "copy", run: () => {}}, {label: "Paste", glyph: "paste", run: () => {}}]); });

  const grid = el("div.kit-grid",
    demo("Buttons",
      el("div.actions", button("Default", null), button("Primary", null, {kind: "primary"}), button("Destructive", null, {kind: "destructive"}), button("Quiet", null, {kind: "quiet"})),
      el("div.actions", button("Small", null, {kind: "small"}), button("With icon", null, {glyph: "refresh"}), iconButton("star", "Star", null, {kind: "", keys: "1"}), iconButton("flag", "Pick", null, {kind: "", pressed: true}), button("Disabled", null, {disabled: true}))),
    demo("Badges and keys",
      el("div.actions", badge("online", "good"), badge("held", "attention"), badge("offline", "error"), badge("info", "info"), badge("neutral")),
      el("div.actions", kbd("G"), kbd(ctx.keys.format("Mod+Shift+C")), kbd("?"), kbd("←")),
      el("div.kit-labels", ["red", "yellow", "green", "blue", "purple"].map((c) => setTip(el("span", {class: `l-${c}`}), `${c} label`)))),
    demo("Progress", bar, indet, el("div.actions", button("Advance", () => bar.set({done: Math.min(100, Number(bar.getAttribute("aria-valuenow")) + 15), total: 100}), {kind: "small"}), button("Fail", () => bar.set({done: 100, total: 100, tone: "error"}), {kind: "small"}))),
    demo("Sliders", s1, s2, el("p.muted", "Value: ", sliderOut, ". Double-click resets; click the number to type.")),
    demo("Inputs",
      field("Folder name", textInput({placeholder: "2026-12 Harbour"})),
      field("Sort", select([{value: "captured_at:asc", label: "Capture time"}, {value: "name:asc", label: "File name"}, {value: "rating:desc", label: "Rating"}])),
      checkbox("Keep filter when the folder changes", {checked: true}),
      segmented([{value: "ge", label: "≥"}, {value: "eq", label: "="}, {value: "le", label: "≤"}], {label: "Rating comparison"})),
    demo("Tabs", tabs([{id: "a", label: "Basic", panel: el("p.muted", "Basic panel")}, {id: "b", label: "Tone curve", panel: el("p.muted", "Curve panel")}, {id: "c", label: "HSL", panel: el("p.muted", "HSL panel")}], {label: "Demo tabs"}).node),
    demo("Side panel and resizer", sideDemo),
    demo("Split pane", splitDemo),
    demo("Table", table([{key: "kind", label: "Operation"}, {key: "count", label: "Count", cls: "size-col", align: "right"}, {key: "bytes", label: "Size", cls: "size-col", render: (r) => bytes(r.bytes)}], [{kind: "promote", count: 12, bytes: 1020149760}, {kind: "demote", count: 1, bytes: 85012480}], {dense: true})),
    demo("Dialogs",
      el("div.actions",
        button("Confirm", async () => { const ok = await ui.confirm({title: "Apply the plan?", message: "12 promotions, 1 held demotion.", confirmLabel: "Apply"}); ui.toast({kind: ok ? "success" : "info", title: ok ? "Confirmed" : "Cancelled"}); }, {kind: "small"}),
        button("Destructive", async () => { await ui.confirm({title: "Empty the trash?", message: "Files under .okphotos/trash/ are removed.", confirmLabel: "Empty trash", destructive: true}); }, {kind: "small"}),
        button("Prompt", async () => { const v = await ui.prompt({title: "New folder", label: "Name", value: "Untitled", validate: (x) => (!x.trim() ? "A name is required." : /\//.test(x) ? "No / in folder names." : null)}); if (v !== null) ui.toast({kind: "success", title: "Created", message: v}); }, {kind: "small"}),
        button("Alert", () => ui.alert({title: "Root offline", message: "The picked tier is offline. Nothing is attempted on it."}), {kind: "small"}))),
    demo("Toasts",
      el("div.actions",
        button("Info", () => ui.toast({kind: "info", title: "Plan changed", message: "3 promotions pending."}), {kind: "small"}),
        button("Success", () => ui.toast({kind: "success", title: "Backup written", message: "okphotos-20261210T030000Z.db.gz"}), {kind: "small"}),
        button("Warning", () => ui.toast({kind: "warn", title: "Inbox paused", message: "Waiting for free space."}), {kind: "small"}),
        button("Error", () => ui.toast({kind: "error", title: "Apply failed", message: "io_error: input/output error", actions: [{label: "Retry", run: () => {}}]}), {kind: "small"}),
        button("Job", async () => {
          try { const {job_id} = await ctx.api.post("/api/storage/verify", {depth: "quick"}); ui.job(job_id); } catch { /* toast */ }
        }, {kind: "small"}))),
    demo("Menus", el("div.actions", menuBtn), kitCtx),
    demo("Icons", iconsGrid),
  );
  panel.append(grid);
}
