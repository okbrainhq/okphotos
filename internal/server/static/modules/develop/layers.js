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
  let lastState = null;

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
    lastState = state;
    const {params, selectedLayer = -1, painting = false, brush = {erase: false, size: 0.1, feather: 0.5, overlay: true}, inspectMask = false} = state;
    const layers = layersOf(params);
    const stats = docStrokeStats(params);
    currentIndex = selectedLayer >= 0 && selectedLayer < layers.length ? selectedLayer : -1;

    const atMax = layers.length >= LAYER_LIMITS.maxLayers;
    addBtn.disabled = disabled || atMax;
    setTip(addBtn, atMax ? `Maximum of ${LAYER_LIMITS.maxLayers} layers reached` : "Add a brush layer and start painting", atMax ? null : "K");

    list.replaceChildren();
    // Display top-down (topmost layer first, Base at bottom) while preserving wire indices (0 = bottom).
    for (let i = layers.length - 1; i >= 0; i--) {
      const layer = layers[i];
      const active = i === currentIndex;
      const isPaintingThis = active && painting;
      const ls = layerStrokeStats(layer);

      const visBtn = iconButton(layer.visible ? "eye" : "eye-off", layer.visible ? `Hide ${layer.name}` : `Show ${layer.name}`, (e) => {
        e.stopPropagation();
        h.onToggleVisible(i);
      }, {cls: "small layer-vis-btn", pressed: !layer.visible ? false : null, disabled});
      visBtn.setAttribute("aria-pressed", String(!!layer.visible));
      visBtn.dataset.layerVisible = String(i);

      const metaText = !layer.visible ? "hidden" : ls.strokes === 0 ? "empty" : `${ls.strokes}`;
      const selectBtn = el("button.dev-item.layer-select", {
        type: "button",
        disabled,
        class: [!layer.visible ? "is-hidden-layer" : null, isPaintingThis ? "is-painting" : null].filter(Boolean).join(" ") || null,
        "aria-current": active ? "true" : null,
        dataset: {layerSelect: String(i)},
      }, el("span.dev-item-label", layer.name), el("span.dev-item-meta", metaText));
      setTip(selectBtn, `${layer.name} · ${ls.strokes} ${ls.strokes === 1 ? "stroke" : "strokes"}${layer.visible ? "" : " · hidden"}. Double-click to rename.`);
      selectBtn.addEventListener("click", () => h.onSelect(i));
      selectBtn.addEventListener("dblclick", (e) => { e.stopPropagation(); h.onRename(i); });
      selectBtn.addEventListener("contextmenu", (e) => { e.preventDefault(); openLayerMenu(i, layer, e); });

      const paintBtn = iconButton("brush", isPaintingThis ? `Finish painting ${layer.name}` : `Edit mask of ${layer.name}`, (e) => {
        e.stopPropagation();
        if (isPaintingThis) h.onFinishBrush();
        else h.onStartBrush(i);
      }, {cls: "small layer-row-btn", pressed: isPaintingThis, disabled});
      paintBtn.dataset.layerPaint = String(i);

      const moreBtn = iconButton("more", `More for ${layer.name}`, (e) => {
        e.stopPropagation();
        openLayerMenu(i, layer, e.currentTarget);
      }, {cls: "small layer-row-btn layer-more-btn", disabled});
      moreBtn.dataset.layerMenu = String(i);

      const li = el("li.layer-row", {dataset: {layerIndex: String(i)}, class: active ? "is-selected" : null}, visBtn, selectBtn, paintBtn, moreBtn);
      list.append(li);
    }

    // Implicit Base (global) always sits at the bottom of the stack.
    const baseSelected = currentIndex < 0;
    const baseBtn = el("button.dev-item.layer-select.layer-base", {
      type: "button",
      disabled,
      "aria-current": baseSelected ? "true" : null,
      dataset: {layerSelect: "-1"},
    }, icon("layers"), el("span.dev-item-label", "Base"), el("span.dev-item-meta", "Global"));
    setTip(baseBtn, "Global Base adjustments (Profile, WB, Tone, Presence, Curves, HSL, Crop, Lens, Detail)");
    baseBtn.addEventListener("click", () => h.onSelect(-1));
    list.append(el("li.layer-row.layer-row-base", {dataset: {layerIndex: "-1"}, class: baseSelected ? "is-selected" : null}, baseBtn));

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
      disabled = !!on;
      root.classList.toggle("disabled", disabled);
      if (lastState) render(lastState);
      else addBtn.disabled = disabled;
    },
  };
}
