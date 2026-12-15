// modules/develop/dialogs.js - the Develop dialogs: choose parameter groups (copy, sync, apply a
// preset to the selection) and name a preset. Built on lib/dialog.js.
import {el} from "../../lib/dom.js";
import {openDialog} from "../../lib/dialog.js";
import {GROUP_NAMES, GROUP_LABELS, GROUP_HINTS} from "./schema.js";

// The groups Lightroom leaves out of Copy by default: the crop belongs to one photo.
export const DEFAULT_COPY_GROUPS = GROUP_NAMES.filter((g) => g !== "crop");

function groupPicker(initial, changed = null) {
  const boxes = new Map();
  const list = el("div.group-picker", GROUP_NAMES.map((g) => {
    const input = el("input", {type: "checkbox", name: g, dataset: {group: g}});
    input.checked = initial.includes(g);
    boxes.set(g, input);
    const hint = GROUP_HINTS[g];
    return el("label.check", input, el("span", GROUP_LABELS[g]), hint ? el("small.muted", ` · ${hint}`) : null, changed && changed.includes(g) ? el("small.muted", " · changed") : null);
  }));
  const all = el("button.quiet.small", {type: "button"}, "All");
  const none = el("button.quiet.small", {type: "button"}, "None");
  all.addEventListener("click", () => boxes.forEach((b) => { b.checked = true; }));
  none.addEventListener("click", () => boxes.forEach((b) => { b.checked = false; }));
  const node = el("div.group-dialog", el("div.dev-row", el("span.field-label", "Settings"), el("span.grow"), all, none), list);
  node.value = () => GROUP_NAMES.filter((g) => boxes.get(g).checked);
  return node;
}

// Resolves to the chosen groups, or null when cancelled.
export function chooseGroups({title, message = "", note = null, confirmLabel = "OK", initial = DEFAULT_COPY_GROUPS, changed = null, cls = ""}) {
  const picker = groupPicker(initial, changed);
  const body = note ? el("div.dialog-body-grid", picker, el("p.dialog-note.muted", note)) : picker;
  const d = openDialog({
    title, message, body, size: "sm", cls: `dev-dialog ${cls}`.trim(), dismissValue: null,
    actions: [
      {label: "Cancel", value: null},
      {label: confirmLabel, kind: "primary", run: () => {
        const g = picker.value();
        if (!g.length) throw new Error("Choose at least one group of settings.");
        return g;
      }},
    ],
  });
  return d.result;
}

// Resolves to {name, groups} or null. `submit` may throw (a name conflict) to keep it open.
export function presetDialog({title = "New preset", name = "", note = null, initial = DEFAULT_COPY_GROUPS, changed = null, submit}) {
  const input = el("input", {type: "text", maxlength: "100", autocomplete: "off", spellcheck: "false", "aria-label": "Preset name"});
  input.value = name;
  const picker = groupPicker(initial, changed);
  let d;
  const run = async () => {
    const n = input.value.trim();
    if (!n) throw new Error("Give the preset a name.");
    const groups = picker.value();
    if (!groups.length) throw new Error("Choose at least one group of settings.");
    await submit({name: n, groups});
    return {name: n, groups};
  };
  d = openDialog({
    title, size: "sm", cls: "dev-dialog preset-dialog", dismissValue: null, initialFocus: input,
    body: el("div.dialog-body-grid", el("label.dialog-field", el("span.field-label", "Name"), input), picker, note ? el("p.dialog-note.muted", note) : null),
    actions: [{label: "Cancel", value: null}, {label: "Save preset", kind: "primary", run}],
  });
  input.addEventListener("keydown", (e) => { if (e.key === "Enter" && !e.isComposing) { e.preventDefault(); d.run("Save preset"); } });
  return d.result;
}
