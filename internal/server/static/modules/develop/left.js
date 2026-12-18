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
  const resetLabel = resetBtn.querySelector("span") || resetBtn;
  copyBtn.dataset.action = "copy";
  pasteBtn.dataset.action = "paste";
  syncBtn.dataset.action = "sync";
  resetBtn.dataset.action = "reset";

  const node = el("div.dev-left",
    panelSection("Photo", info, {id: "dev-left-photo"}),
    panelSection("Presets", presetList, {actions: [addPreset], id: "dev-left-presets"}),
    panelSection("Settings", el("div.dev-actions", el("div.dev-action-grid", copyBtn, pasteBtn, syncBtn, resetBtn), clip), {id: "dev-left-settings"}),
    panelSection("History", el("div", historyList, savedHead, savedList), {actions: [undoBtn, redoBtn], id: "dev-left-history"}));

  let disabled = false;
  let canBatch = false;
  let syncCount = 0;
  let selectedCount = 0;
  const infoRows = []; // [{dt, dd}]
  const historyRows = []; // [{li, btn, label}]
  const savedRows = []; // [{li, btn, label, meta}]

  const setBtnDisabled = (btn, off) => { if (btn.disabled !== off) btn.disabled = off; };

  function paintControls() {
    const multi = selectedCount > 1;
    const singleEditable = !disabled && !multi;
    const batchAllowed = multi ? canBatch : !disabled;

    setBtnDisabled(copyBtn, !singleEditable);
    setTip(copyBtn, multi ? "Select a single photo to copy its settings" : "Copy settings", "Mod+Shift+C");

    setBtnDisabled(pasteBtn, !batchAllowed);
    setTip(pasteBtn, multi ? `Paste settings to all ${selectedCount.toLocaleString("en-US")} selected photos` : "Paste settings", "Mod+Shift+V");

    setBtnDisabled(syncBtn, disabled || !multi || syncCount < 1);
    setTip(syncBtn, multi && syncCount ? `Sync settings to the ${syncCount.toLocaleString("en-US")} other selected photo${syncCount === 1 ? "" : "s"}` : "Select multiple photos in the filmstrip or Library to sync", "Mod+Shift+S");

    setBtnDisabled(resetBtn, !batchAllowed);
    setText(resetLabel, multi ? "Reset all" : "Reset");
    setTip(resetBtn, multi ? `Reset all ${selectedCount.toLocaleString("en-US")} selected photos to their initial defaults` : "Reset all settings to the image defaults");

    setBtnDisabled(addPreset, !singleEditable);
    setTip(addPreset, multi ? "Select a single photo to save a preset" : "Save the current settings as a preset", "Mod+Shift+N");

    for (const b of presetList.querySelectorAll("button")) {
      setBtnDisabled(b, !batchAllowed);
    }
    for (const b of historyList.querySelectorAll("button")) {
      setBtnDisabled(b, !singleEditable);
    }
    for (const b of savedList.querySelectorAll("button")) {
      setBtnDisabled(b, !singleEditable);
    }
  }

  return {
    node,
    setInfo(pairs) {
      const list = pairs.filter(Boolean);
      for (let i = 0; i < list.length; i++) {
        const [k, v] = list[i];
        const text = String(v ?? "–");
        let row = infoRows[i];
        if (!row) {
          row = {dt: el("dt", k), dd: el("dd", text)};
          infoRows.push(row);
          info.append(row.dt, row.dd);
        } else {
          setText(row.dt, k);
          setText(row.dd, text);
        }
        if (text && text !== "–") setTip(row.dd, text);
        else delete row.dd.dataset.tip;
      }
      while (infoRows.length > list.length) {
        const row = infoRows.pop();
        row.dt.remove();
        row.dd.remove();
      }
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
      const count = entries.length;
      for (let pos = 0; pos < count; pos++) {
        const i = count - 1 - pos;
        const e = entries[i];
        let row = historyRows[pos];
        if (!row) {
          const label = el("span.dev-item-label", e.label);
          const btn = el("button.dev-item", {type: "button"}, label);
          btn.addEventListener("click", () => h.onHistory(Number(btn.dataset.step)));
          const li = el("li", btn);
          row = {li, btn, label};
          historyRows.push(row);
          historyList.append(li);
        } else {
          setText(row.label, e.label);
        }
        row.btn.dataset.step = String(i);
        row.btn.classList.toggle("undone", i > index);
        if (i === index) row.btn.setAttribute("aria-current", "step");
        else row.btn.removeAttribute("aria-current");
      }
      while (historyRows.length > count) historyRows.pop().li.remove();

      savedHead.hidden = !saved.length;
      for (let pos = 0; pos < saved.length; pos++) {
        const s = saved[pos];
        const when = String(s.at || "").replace("T", " ").replace(/:\d\dZ$/, "");
        let row = savedRows[pos];
        if (!row) {
          const label = el("span.dev-item-label", s.label);
          const meta = el("span.dev-item-meta", when);
          const btn = el("button.dev-item", {type: "button"}, label, meta);
          btn.addEventListener("click", () => h.onSavedHistory(btn._savedItem));
          const li = el("li", btn);
          row = {li, btn, label, meta};
          savedRows.push(row);
          savedList.append(li);
        } else {
          setText(row.label, s.label);
          setText(row.meta, when);
        }
        row.btn._savedItem = s;
        row.btn.dataset.rev = String(s.rev);
        setTip(row.btn, `Go back to this saved state (revision ${s.rev})`);
      }
      while (savedRows.length > saved.length) savedRows.pop().li.remove();

      if (!globalHistoryBound) {
        setBtnDisabled(undoBtn, index <= 0);
        setBtnDisabled(redoBtn, index >= entries.length - 1);
      }
      paintControls();
    },
    setGlobalUndoRedo(hs, {undoKey = "Mod+Z", redoKeys = "Mod+Shift+Z"} = {}) {
      globalHistoryBound = true;
      const undoTip = hs.undoLabel ? `Undo: ${hs.undoLabel}` : "Nothing to undo";
      const redoTip = hs.redoLabel ? `Redo: ${hs.redoLabel}` : "Nothing to redo";
      setBtnDisabled(undoBtn, !hs.canUndo || !!hs.busy);
      setBtnDisabled(redoBtn, !hs.canRedo || !!hs.busy);
      undoBtn.setAttribute("aria-label", undoTip);
      redoBtn.setAttribute("aria-label", redoTip);
      setTip(undoBtn, undoTip, undoKey);
      setTip(redoBtn, redoTip, redoKeys);
    },
    setClipboard(text) { setText(clip, text || "Clipboard empty"); },
    setSync(n, totalSelected = n + 1) {
      if (syncCount === n && selectedCount === totalSelected) return;
      syncCount = n;
      selectedCount = totalSelected;
      paintControls();
    },
    setDisabled(on, {allowBatch = false} = {}) {
      const nextDisabled = !!on;
      const nextBatch = !!allowBatch;
      if (disabled === nextDisabled && canBatch === nextBatch) return;
      disabled = nextDisabled;
      canBatch = nextBatch;
      paintControls();
    },
  };
}
