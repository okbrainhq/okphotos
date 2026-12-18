// modules/develop/left.js - the left Develop panel: photo facts, presets (apply, save, update,
// delete, apply to the selection), history (click a step to go back to it; earlier saved steps
// below) and the settings actions (copy, paste, sync, reset).
import {el, setText} from "../../lib/dom.js";
import {panelSection, button, iconButton, setTip} from "../../lib/components.js";
import {icon} from "../../lib/icons.js";
import {GROUP_LABELS} from "./schema.js";

export function buildLeft(h) {
  const info = el("dl.kv.dev-info");
  const presetList = el("ul.dev-list.preset-list", {role: "list"});
  const historyList = el("ul.dev-list.history-list", {role: "list"});
  const savedList = el("ul.dev-list.history-saved", {role: "list"});
  const savedHead = el("p.dev-subtitle.history-saved-head", {hidden: true}, "Saved earlier");
  const clip = el("p.dev-clipboard.muted", "Clipboard empty");

  const undoBtn = iconButton("undo", "Undo", () => h.onUndo(), {keys: "Mod+Z", cls: "small"});
  const redoBtn = iconButton("redo", "Redo", () => h.onRedo(), {keys: "Mod+Shift+Z", cls: "small"});
  let globalHistoryBound = false;
  const addPreset = iconButton("plus", "Save the current settings as a preset", () => h.onSavePreset(), {keys: "Mod+Shift+N"});

  const copyBtn = button("Copy…", () => h.onCopy(), {glyph: "copy", cls: "small", keys: "Mod+Shift+C", title: "Copy settings"});
  const pasteBtn = button("Paste", () => h.onPaste(), {glyph: "paste", cls: "small", keys: "Mod+Shift+V", title: "Paste settings"});
  const syncBtn = button("Sync…", () => h.onSync(), {glyph: "refresh", cls: "small", keys: "Mod+Shift+S", title: "Sync settings to the other selected photos"});
  const resetBtn = button("Reset", () => h.onReset(), {cls: "small destructive", title: "Reset all settings to the image defaults"});
  copyBtn.dataset.action = "copy";
  pasteBtn.dataset.action = "paste";
  syncBtn.dataset.action = "sync";
  resetBtn.dataset.action = "reset";

  const node = el("div.dev-left",
    panelSection("Photo", info, {id: "dev-left-photo"}),
    panelSection("Presets", presetList, {actions: [addPreset], id: "dev-left-presets"}),
    panelSection("History", el("div", historyList, savedHead, savedList), {actions: [undoBtn, redoBtn], id: "dev-left-history"}),
    panelSection("Settings", el("div.dev-actions", el("div.dev-row.wrap", copyBtn, pasteBtn, syncBtn, resetBtn), clip), {id: "dev-left-settings"}));

  let disabled = false;
  let canBatch = false;
  let syncCount = 0;
  let selectedCount = 0;

  function paintControls() {
    const multi = selectedCount > 1;
    const singleEditable = !disabled && !multi;
    const batchAllowed = multi ? canBatch : !disabled;

    copyBtn.disabled = !singleEditable;
    setTip(copyBtn, multi ? "Select a single photo to copy its settings" : "Copy settings", "Mod+Shift+C");

    pasteBtn.disabled = !batchAllowed;
    setTip(pasteBtn, multi ? `Paste settings to all ${selectedCount.toLocaleString("en-US")} selected photos` : "Paste settings", "Mod+Shift+V");

    syncBtn.disabled = disabled || syncCount < 1;
    setTip(syncBtn, syncCount ? `Sync settings to the ${syncCount.toLocaleString("en-US")} other selected photo${syncCount === 1 ? "" : "s"}` : "Select multiple photos in the filmstrip or Library to sync", "Mod+Shift+S");

    resetBtn.disabled = !batchAllowed;
    setText(resetBtn, multi ? "Reset all" : "Reset");
    setTip(resetBtn, multi ? `Reset all ${selectedCount.toLocaleString("en-US")} selected photos to their initial defaults` : "Reset all settings to the image defaults");

    addPreset.disabled = !singleEditable;
    setTip(addPreset, multi ? "Select a single photo to save a preset" : "Save the current settings as a preset", "Mod+Shift+N");

    for (const b of presetList.querySelectorAll("button")) {
      b.disabled = !batchAllowed;
    }
    for (const b of historyList.querySelectorAll("button")) {
      b.disabled = !singleEditable;
    }
    for (const b of savedList.querySelectorAll("button")) {
      b.disabled = !singleEditable;
    }
  }

  return {
    node,
    setInfo(pairs) {
      info.replaceChildren(...pairs.filter(Boolean).map(([k, v]) => {
        const text = v ?? "–";
        const dd = el("dd", text);
        if (text && text !== "–") setTip(dd, String(text));
        return [el("dt", k), dd];
      }).flat());
    },
    setPresets(list, {busy = false} = {}) {
      presetList.replaceChildren();
      if (busy) { presetList.append(el("li.muted", el("span.spinner"), " Loading…")); return; }
      if (!list) { presetList.append(el("li.muted", "Presets are not available.")); return; }
      if (!list.length) { presetList.append(el("li.muted", "No presets yet.")); return; }
      for (const p of list) {
        const b = el("button.dev-item", {type: "button", dataset: {preset: String(p.id)}}, icon("sparkle"), el("span.dev-item-label", p.name));
        setTip(b, `Apply ${p.name} (${p.groups.map((g) => GROUP_LABELS[g] || g).join(", ")}). Right-click for more.`);
        b.addEventListener("click", () => h.onPreset(p));
        b.addEventListener("contextmenu", (e) => { e.preventDefault(); h.onPresetMenu(p, e); });
        const more = iconButton("more", `More for ${p.name}`, (e) => h.onPresetMenu(p, e.currentTarget), {cls: "small dev-item-more"});
        presetList.append(el("li", b, more));
      }
      paintControls();
    },
    // entries: history entries (oldest first), index: the current one; saved: server items.
    setHistory(entries, index, saved = []) {
      historyList.replaceChildren();
      for (let i = entries.length - 1; i >= 0; i--) {
        const e = entries[i];
        const b = el("button.dev-item", {type: "button", dataset: {step: String(i)}, class: i > index ? "undone" : null, "aria-current": i === index ? "step" : null}, el("span.dev-item-label", e.label));
        b.addEventListener("click", () => h.onHistory(i));
        historyList.append(el("li", b));
      }
      savedHead.hidden = !saved.length;
      savedList.replaceChildren();
      for (const s of saved) {
        const when = String(s.at || "").replace("T", " ").replace(/:\d\dZ$/, "");
        const b = el("button.dev-item", {type: "button", dataset: {rev: String(s.rev)}}, el("span.dev-item-label", s.label), el("span.dev-item-meta", when));
        setTip(b, `Go back to this saved state (revision ${s.rev})`);
        b.addEventListener("click", () => h.onSavedHistory(s));
        savedList.append(el("li", b));
      }
      if (!globalHistoryBound) {
        undoBtn.disabled = index <= 0;
        redoBtn.disabled = index >= entries.length - 1;
      }
      paintControls();
    },
    setGlobalUndoRedo(hs, {undoKey = "Mod+Z", redoKeys = "Mod+Shift+Z"} = {}) {
      globalHistoryBound = true;
      const undoTip = hs.undoLabel ? `Undo: ${hs.undoLabel}` : "Nothing to undo";
      const redoTip = hs.redoLabel ? `Redo: ${hs.redoLabel}` : "Nothing to redo";
      undoBtn.disabled = !hs.canUndo || !!hs.busy;
      redoBtn.disabled = !hs.canRedo || !!hs.busy;
      undoBtn.setAttribute("aria-label", undoTip);
      redoBtn.setAttribute("aria-label", redoTip);
      setTip(undoBtn, undoTip, undoKey);
      setTip(redoBtn, redoTip, redoKeys);
    },
    setClipboard(text) { setText(clip, text || "Clipboard empty"); },
    setSync(n, totalSelected = n + 1) {
      syncCount = n;
      selectedCount = totalSelected;
      paintControls();
    },
    setDisabled(on, {allowBatch = false} = {}) {
      disabled = !!on;
      canBatch = !!allowBatch;
      paintControls();
    },
  };
}
