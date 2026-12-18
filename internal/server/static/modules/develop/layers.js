// modules/develop/layers.js - compact selective-editing Layers panel & brush controls in the
// right Develop sidebar: implicit global Base + up to 8 brush layers (add + immediate paint,
// select, hide/show, rename, delete, re-edit mask, Paint/Erase, Size & Feather sliders, mask
// overlay toggle, and clear active-target banner when editing a local layer).
import {el, setText, uid} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {panelSection, button, iconButton, segmented, checkbox, setTip, contextMenu} from "../../lib/components.js";
import {LAYER_LIMITS, layersOf, hasLayerAdjustments} from "./schema.js";
import {docStrokeStats, layerStrokeStats} from "./mask.js";

// Log-scale slider mapping for brush size [0.001, 1] so fine brushes (0.1%..5%) and large
// brushes (10%..100%) both have comfortable precision.
const SIZE_STEPS = 1000;
const MIN_SIZE = LAYER_LIMITS.minSize;
const MAX_SIZE = LAYER_LIMITS.maxSize;
const SIZE_RATIO = MAX_SIZE / MIN_SIZE; // 1000

const sizeToPos = (s) => Math.round((Math.log(Math.max(MIN_SIZE, Math.min(MAX_SIZE, s)) / MIN_SIZE) / Math.log(SIZE_RATIO)) * SIZE_STEPS);
const posToSize = (pos) => {
  const t = Math.max(0, Math.min(1, pos / SIZE_STEPS));
  const raw = MIN_SIZE * Math.pow(SIZE_RATIO, t);
  return Math.max(MIN_SIZE, Math.min(MAX_SIZE, Number(raw.toFixed(4))));
};
const fmtSize = (s) => `${(s * 100) < 10 ? (s * 100).toFixed(1) : Math.round(s * 100)}%`;
const fmtFeather = (f) => `${Math.round(f * 100)}%`;

function brushSlider({label, key, min, max, resetVal, toPos, fromPos, toPct, fmt, parseTyped, tip, onChange}) {
  const id = uid("bslider");
  const range = el("input", {type: "range", id, min: String(min), max: String(max), step: "1", "aria-label": label});
  const out = el("output.slider-value", {for: id, tabindex: "-1"});
  const name = el("label.slider-label", {for: id}, label);
  const node = el("div.slider.brush-slider", {dataset: {brushControl: key}}, el("div.slider-head", name, out), range);
  let value = resetVal;
  let disabled = false;

  function paint() {
    setText(out, fmt(value));
    node.style.setProperty("--pct", `${Math.max(0, Math.min(100, toPct(value)))}%`);
    node.style.setProperty("--zero", "0%");
  }
  function set(v) {
    value = v;
    range.value = String(toPos(v));
    paint();
  }
  function emit(v) {
    value = v;
    range.value = String(toPos(v));
    paint();
    onChange?.(v);
  }
  range.addEventListener("input", () => emit(fromPos(Number(range.value))));
  const doReset = () => { if (!disabled) emit(resetVal); };
  name.addEventListener("dblclick", doReset);
  range.addEventListener("dblclick", doReset);
  setTip(range, tip);

  out.addEventListener("click", () => {
    if (disabled) return;
    const input = el("input.slider-edit", {type: "number", step: "any", "aria-label": label});
    input.value = String(Math.round(value * 1000) / 10);
    out.replaceWith(input);
    input.focus();
    input.select();
    let finished = false;
    const done = (commit) => {
      if (finished) return;
      finished = true;
      if (input.isConnected) input.replaceWith(out);
      const n = Number(input.value);
      if (commit && input.value.trim() !== "" && Number.isFinite(n)) emit(parseTyped(n));
      range.focus();
    };
    input.addEventListener("keydown", (e) => {
      if (e.key === "Enter") { e.preventDefault(); done(true); }
      if (e.key === "Escape") { e.preventDefault(); e.stopPropagation(); done(false); }
    });
    input.addEventListener("blur", () => done(true));
  });

  node.input = range;
  node.set = set;
  node.get = () => value;
  node.setDisabled = (on) => {
    disabled = !!on;
    range.disabled = disabled;
    node.classList.toggle("disabled", disabled);
  };
  set(resetVal);
  return node;
}

// handlers: onAdd(), onSelect(index), onToggleVisible(index), onStartBrush(index), onFinishBrush(),
// onRename(index), onDelete(index), onResetAdjustments(index), onBrushChange(patch),
// onToggleInspectOverlay().
export function buildLayers(h) {
  const addBtn = button("Brush", () => h.onAdd(), {glyph: "plus", cls: "small layer-add-btn", keys: "K", title: "Add a brush layer and start painting"});
  addBtn.dataset.action = "add-layer";

  const list = el("ul.dev-list.layer-list", {role: "list", "aria-label": "Selective editing layers"});

  // Compact 1-row action bar when a layer is selected and NOT actively painting.
  const editMaskBtn = button("Edit mask", () => h.onStartBrush(currentIndex), {glyph: "brush", cls: "small grow", keys: "K", title: "Paint or erase this layer's mask"});
  editMaskBtn.dataset.action = "edit-mask";
  const inspectOverlayBtn = iconButton("eye", "Preview mask overlay", () => h.onToggleInspectOverlay(), {keys: "O", pressed: false, cls: "small"});
  inspectOverlayBtn.dataset.action = "toggle-overlay";
  const renameBtn = iconButton("edit", "Rename layer", () => h.onRename(currentIndex), {cls: "small"});
  renameBtn.dataset.action = "rename-layer";
  const deleteBtn = iconButton("trash", "Delete layer", () => h.onDelete(currentIndex), {cls: "small danger-icon"});
  deleteBtn.dataset.action = "delete-layer";
  const layerBar = el("div.layer-bar", {hidden: true}, editMaskBtn, inspectOverlayBtn, renameBtn, deleteBtn);

  // Brush controls drawer when actively painting/erasing (`tool === "brush"`).
  const modeSeg = segmented([
    {value: "paint", label: "Paint", glyph: "brush", title: "Paint into mask", keys: "X"},
    {value: "erase", label: "Erase", glyph: "eraser", title: "Erase from mask (or hold Alt)", keys: "X"},
  ], {value: "paint", label: "Brush mode", onChange: (v) => h.onBrushChange({erase: v === "erase"})});
  modeSeg.dataset.brushControl = "mode";
  const doneBtn = button("Done", () => h.onFinishBrush(), {kind: "primary", cls: "small brush-done", keys: "Enter", title: "Finish painting and view the blended result"});
  doneBtn.dataset.action = "finish-brush";

  const sizeSlider = brushSlider({
    label: "Size",
    key: "size",
    min: 0,
    max: SIZE_STEPS,
    resetVal: 0.1,
    toPos: sizeToPos,
    fromPos: posToSize,
    toPct: (s) => (sizeToPos(s) / SIZE_STEPS) * 100,
    fmt: fmtSize,
    parseTyped: (pct) => Math.max(MIN_SIZE, Math.min(MAX_SIZE, pct / 100)),
    tip: "Brush diameter (% of shorter photo side). [ / ] to resize, double-click to reset.",
    onChange: (size) => h.onBrushChange({size}),
  });
  const featherSlider = brushSlider({
    label: "Feather",
    key: "feather",
    min: 0,
    max: 100,
    resetVal: 0.5,
    toPos: (f) => Math.round(f * 100),
    fromPos: (p) => Math.max(0, Math.min(1, p / 100)),
    toPct: (f) => f * 100,
    fmt: fmtFeather,
    parseTyped: (pct) => Math.max(0, Math.min(1, pct / 100)),
    tip: "Soft outer edge (0% hard, 100% soft). Shift+[ / Shift+] to adjust, double-click to reset.",
    onChange: (feather) => h.onBrushChange({feather}),
  });

  const overlayCheck = checkbox("Mask overlay", {checked: true, onChange: (v) => h.onBrushChange({overlay: v}), title: "Show the mask overlay while painting (O)"});
  overlayCheck.dataset.brushControl = "overlay";
  const budgetNote = el("span.brush-budget.muted", "");
  const brushBox = el("div.brush-box", {hidden: true},
    el("div.dev-row.brush-head", modeSeg, doneBtn),
    sizeSlider,
    featherSlider,
    el("div.dev-row.brush-foot", overlayCheck, el("span.grow"), budgetNote));

  const body = el("div.dev-layers-body", list, layerBar, brushBox);
  const section = panelSection("Layers", body, {open: true, actions: [addBtn], id: "dev-panel-layers"});
  section.dataset.panel = "layers";

  // Compact active-target context banner seated right above the adjustment panels.
  const targetName = el("strong.layer-target-name", "");
  const targetSub = el("span.layer-target-sub.muted", "Local adjustments only");
  const toBaseBtn = button("Base", () => h.onSelect(-1), {cls: "small layer-to-base", title: "Return to global Base adjustments"});
  toBaseBtn.dataset.action = "select-base";
  const targetBanner = el("div.layer-target-bar", {hidden: true, role: "status"},
    el("div.layer-target-info", el("span.layer-target-eyebrow", "Editing layer"), targetName, targetSub),
    toBaseBtn);

  const root = el("div.dev-layers-wrap", section, targetBanner);

  let disabled = false;
  let currentIndex = -1;
  let lastLayerCount = 0;

  // Persistent implicit Base (global) row always sits at the bottom of the stack.
  const baseBtn = el("button.dev-item.layer-select.layer-base", {
    type: "button",
    "aria-current": "true",
    dataset: {layerSelect: "-1"},
  }, icon("layers"), el("span.dev-item-label", "Base"), el("span.dev-item-meta", "Global"));
  setTip(baseBtn, "Global Base adjustments (Profile, WB, Tone, Presence, Curves, HSL, Crop, Lens, Detail)");
  baseBtn.addEventListener("click", () => h.onSelect(-1));
  const baseRow = el("li.layer-row.layer-row-base.is-selected", {dataset: {layerIndex: "-1"}}, baseBtn);
  list.append(baseRow);

  const layerRows = []; // persistent DOM rows for layers, top-down order before baseRow

  function createLayerRow() {
    const visBtn = iconButton("eye", "Hide layer", (e) => {
      e.stopPropagation();
      h.onToggleVisible(row.index);
    }, {cls: "small layer-vis-btn"});
    const labelEl = el("span.dev-item-label", "");
    const metaEl = el("span.dev-item-meta", "");
    const selectBtn = el("button.dev-item.layer-select", {type: "button"}, labelEl, metaEl);
    selectBtn.addEventListener("click", () => h.onSelect(row.index));
    selectBtn.addEventListener("dblclick", (e) => { e.stopPropagation(); h.onRename(row.index); });
    selectBtn.addEventListener("contextmenu", (e) => { e.preventDefault(); if (row.layer) openLayerMenu(row.index, row.layer, e); });
    const paintBtn = iconButton("brush", "Edit mask", (e) => {
      e.stopPropagation();
      if (row.painting) h.onFinishBrush();
      else h.onStartBrush(row.index);
    }, {cls: "small layer-row-btn", pressed: false});
    const moreBtn = iconButton("more", "More", (e) => {
      e.stopPropagation();
      if (row.layer) openLayerMenu(row.index, row.layer, e.currentTarget);
    }, {cls: "small layer-row-btn layer-more-btn"});
    const li = el("li.layer-row", visBtn, selectBtn, paintBtn, moreBtn);
    const row = {li, visBtn, visGlyph: "eye", selectBtn, labelEl, metaEl, paintBtn, moreBtn, index: -1, layer: null, painting: false};
    return row;
  }

  function applyDisabled() {
    const atMax = lastLayerCount >= LAYER_LIMITS.maxLayers;
    addBtn.disabled = disabled || atMax;
    baseBtn.disabled = disabled;
    for (const row of layerRows) {
      row.visBtn.disabled = disabled;
      row.selectBtn.disabled = disabled;
      row.paintBtn.disabled = disabled;
      row.moreBtn.disabled = disabled;
    }
    for (const b of [editMaskBtn, inspectOverlayBtn, renameBtn, deleteBtn]) b.disabled = disabled;
    sizeSlider.setDisabled(disabled);
    featherSlider.setDisabled(disabled);
    overlayCheck.input.disabled = disabled;
    doneBtn.disabled = disabled;
    for (const b of modeSeg.querySelectorAll("button")) b.disabled = disabled;
    toBaseBtn.disabled = disabled;
  }

  function openLayerMenu(idx, layer, anchor) {
    if (disabled) return;
    contextMenu(anchor, [
      {label: "Edit mask", glyph: "brush", keys: "K", run: () => h.onStartBrush(idx)},
      {label: layer.visible ? "Hide layer" : "Show layer", glyph: layer.visible ? "eye-off" : "eye", run: () => h.onToggleVisible(idx)},
      {label: "Rename…", glyph: "edit", run: () => h.onRename(idx)},
      {label: "Reset layer adjustments", glyph: "refresh", disabled: !hasLayerAdjustments(layer.adjustments), run: () => h.onResetAdjustments(idx)},
      "-",
      {label: "Delete layer", glyph: "trash", danger: true, run: () => h.onDelete(idx)},
    ], {label: `Layer ${layer.name}`});
  }

  function render(state) {
    const {params, selectedLayer = -1, painting = false, brush = {erase: false, size: 0.1, feather: 0.5, overlay: true}, inspectMask = false} = state;
    const layers = layersOf(params);
    const stats = docStrokeStats(params);
    lastLayerCount = layers.length;
    currentIndex = selectedLayer >= 0 && selectedLayer < layers.length ? selectedLayer : -1;

    const atMax = layers.length >= LAYER_LIMITS.maxLayers;
    addBtn.disabled = disabled || atMax;
    setTip(addBtn, atMax ? `Maximum of ${LAYER_LIMITS.maxLayers} layers reached` : "Add a brush layer and start painting", atMax ? null : "K");

    // Display top-down (topmost layer first, persistent Base at bottom) while preserving wire indices (0 = bottom).
    for (let pos = 0; pos < layers.length; pos++) {
      const i = layers.length - 1 - pos;
      const layer = layers[i];
      const active = i === currentIndex;
      const isPaintingThis = active && painting;
      const ls = layerStrokeStats(layer);

      let row = layerRows[pos];
      if (!row) {
        row = createLayerRow();
        layerRows.push(row);
        list.insertBefore(row.li, baseRow);
      }
      row.index = i;
      row.layer = layer;
      row.painting = isPaintingThis;
      row.li.dataset.layerIndex = String(i);
      row.li.classList.toggle("is-selected", active);

      const wantGlyph = layer.visible ? "eye" : "eye-off";
      if (row.visGlyph !== wantGlyph) {
        row.visGlyph = wantGlyph;
        row.visBtn.replaceChildren(icon(wantGlyph));
      }
      const visLabel = layer.visible ? `Hide ${layer.name}` : `Show ${layer.name}`;
      row.visBtn.setAttribute("aria-label", visLabel);
      setTip(row.visBtn, visLabel);
      row.visBtn.setAttribute("aria-pressed", String(!!layer.visible));
      row.visBtn.dataset.layerVisible = String(i);
      row.visBtn.disabled = disabled;

      const metaText = !layer.visible ? "hidden" : ls.strokes === 0 ? "empty" : `${ls.strokes}`;
      setText(row.labelEl, layer.name);
      setText(row.metaEl, metaText);
      row.selectBtn.disabled = disabled;
      row.selectBtn.classList.toggle("is-hidden-layer", !layer.visible);
      row.selectBtn.classList.toggle("is-painting", isPaintingThis);
      if (active) row.selectBtn.setAttribute("aria-current", "true");
      else row.selectBtn.removeAttribute("aria-current");
      row.selectBtn.dataset.layerSelect = String(i);
      setTip(row.selectBtn, `${layer.name} · ${ls.strokes} ${ls.strokes === 1 ? "stroke" : "strokes"}${layer.visible ? "" : " · hidden"}. Double-click to rename.`);

      const paintLabel = isPaintingThis ? `Finish painting ${layer.name}` : `Edit mask of ${layer.name}`;
      row.paintBtn.setAttribute("aria-label", paintLabel);
      setTip(row.paintBtn, paintLabel);
      row.paintBtn.setAttribute("aria-pressed", String(isPaintingThis));
      row.paintBtn.dataset.layerPaint = String(i);
      row.paintBtn.disabled = disabled;

      const moreLabel = `More for ${layer.name}`;
      row.moreBtn.setAttribute("aria-label", moreLabel);
      setTip(row.moreBtn, moreLabel);
      row.moreBtn.dataset.layerMenu = String(i);
      row.moreBtn.disabled = disabled;
    }
    while (layerRows.length > layers.length) layerRows.pop().li.remove();

    // Update persistent Base row in place.
    const baseSelected = currentIndex < 0;
    baseRow.classList.toggle("is-selected", baseSelected);
    baseBtn.disabled = disabled;
    if (baseSelected) baseBtn.setAttribute("aria-current", "true");
    else baseBtn.removeAttribute("aria-current");

    // Selected layer controls vs Brush drawer
    const activeLayer = currentIndex >= 0 ? layers[currentIndex] : null;
    section.classList.toggle("brush-active", painting && !!activeLayer);
    layerBar.hidden = !activeLayer || painting;
    brushBox.hidden = !activeLayer || !painting;

    if (activeLayer && !painting) {
      inspectOverlayBtn.setAttribute("aria-pressed", String(!!inspectMask));
      setTip(inspectOverlayBtn, inspectMask ? "Hide mask overlay" : "Show mask overlay", "O");
      for (const b of [editMaskBtn, inspectOverlayBtn, renameBtn, deleteBtn]) b.disabled = disabled;
    }

    if (activeLayer && painting) {
      modeSeg.set(brush.erase ? "erase" : "paint");
      sizeSlider.set(brush.size);
      featherSlider.set(brush.feather);
      overlayCheck.input.checked = !!brush.overlay;
      const strokeRatio = stats.strokes / LAYER_LIMITS.maxStrokes;
      const pointRatio = stats.points / LAYER_LIMITS.maxPoints;
      const warn = strokeRatio >= 0.8 || pointRatio >= 0.8;
      const full = stats.remainingStrokes === 0 || stats.remainingPoints === 0;
      budgetNote.className = `brush-budget ${full ? "error" : warn ? "attention" : "muted"}`;
      setText(budgetNote, full ? "Limit reached" : `${stats.strokes}/${LAYER_LIMITS.maxStrokes} strokes`);
      setTip(budgetNote, `${stats.strokes} of ${LAYER_LIMITS.maxStrokes} strokes, ${stats.points} of ${LAYER_LIMITS.maxPoints} points used across all layers`);
      sizeSlider.setDisabled(disabled);
      featherSlider.setDisabled(disabled);
      overlayCheck.input.disabled = disabled;
      doneBtn.disabled = disabled;
      for (const b of modeSeg.querySelectorAll("button")) b.disabled = disabled;
    }

    // Active-target banner above Basic/Tone Curve/HSL panels
    targetBanner.hidden = !activeLayer;
    if (activeLayer) {
      setText(targetName, activeLayer.name);
      setTip(targetName, `Adjustments below edit "${activeLayer.name}" only. Global panels are locked.`);
      setText(targetSub, activeLayer.visible ? "Local adjustments only" : "Layer hidden · local edits");
      toBaseBtn.disabled = disabled;
    }
  }

  return {
    node: root,
    section,
    sync: render,
    setDisabled(on) {
      const next = !!on;
      if (next === disabled) return;
      disabled = next;
      root.classList.toggle("disabled", disabled);
      applyDisabled();
    },
  };
}
