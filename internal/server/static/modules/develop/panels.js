// modules/develop/panels.js - the right-hand Develop panels, generated from the PARAMS table of
// schema.js (which mirrors docs/PARAMS.md): every row names its panel, section and control kind,
// and this file only knows how to build each kind. Panels: Basic, Tone Curve, HSL, Crop, Lens
// Corrections, Detail. Each panel has a reset button (back to the image defaults).
//
// The module owns the state; controls report changes through onParam(key, value, opts) and the
// module pushes state back with sync(params, caps). Dragged sliders are never touched by sync.
import {el, setText} from "../../lib/dom.js";
import {panelSection, segmented, select, checkbox, iconButton, button, tabs, setTip} from "../../lib/components.js";
import {GENERIC_DEFAULTS, CAMERA_BW, CAMERA_COLOR, isOriginal, sameTreatment, PARAMS, PANELS, WB_MODES, WB_LABELS, HSL_BANDS, HSL_SWATCH, getPath, wbValues, isLocalParamKey} from "./schema.js";
import {devSlider} from "./slider.js";
import {curveEditor} from "./curve-editor.js";
import {ASPECTS} from "./geometry.js";

const LENS_NOTE = {
  "lens.distortion": "This file carries no distortion data.",
  "lens.vignette": "This file carries no vignetting data.",
  "lens.ca": "This file carries no chromatic-aberration data.",
};
const GLOBAL_PANELS = new Set(["crop", "lens", "detail"]);

// handlers: params() → active target (Base or layer.adjustments), baseParams() → global Base,
// defaults() → active target defaults, baseDefaults() → Base image defaults,
// onParam(key, value, {final, t0, index, label}), onPanelReset(panelId, keys, title),
// onTreatment(source, label), onSelectBase(), crop: {toggle, done, cancel, rotate(dir), flip,
// aspect(id), portrait(), reset()}, onPickWB().
export function buildPanels(h) {
  const sliders = new Map();   // "key" or "key[i]" → slider
  const updaters = [];         // (ctx) → void, for non-slider controls
  const sections = new Map();  // panel id → <details>
  const panelMeta = new Map(); // panel id → {resetBtn, globalPill, lockBar, switchBtn, content, title}
  let curve = null;
  let globalDisabled = false;
  let activeLayerRef = null;
  let lastAsShot = null;
  let clearProfLock = null;
  const cropUI = {};

  const getBaseParams = () => (h.baseParams ? h.baseParams() : h.params());
  const getBaseDefaults = () => (h.baseDefaults ? h.baseDefaults() : h.defaults());

  const sliderFor = (row, index = null, label = row.label) => {
    const id = index === null ? row.key : `${row.key}[${index}]`;
    const local = isLocalParamKey(row.key);
    const s = devSlider(row, {
      index, label,
      reset: () => {
        if (local && activeLayerRef && (row.key === "wb.temp" || row.key === "wb.tint")) {
          if (activeLayerRef.adjustments.wb.mode === "as_shot") return null;
          const baseWB = wbValues(getBaseParams().wb, lastAsShot);
          return row.key === "wb.temp" ? baseWB.temp : baseWB.tint;
        }
        if (!activeLayerRef && (row.key === "wb.temp" || row.key === "wb.tint")) {
          const defWB = getBaseDefaults().wb;
          if (getBaseParams().wb.mode === defWB.mode && defWB.mode !== "custom") return null;
          const baseDefWB = wbValues(defWB, lastAsShot);
          return row.key === "wb.temp" ? baseDefWB.temp : baseDefWB.tint;
        }
        const v = getPath(local ? h.defaults() : getBaseDefaults(), row.key);
        return index === null ? v : v[index];
      },
      onInput: (v, o) => h.onParam(row.key, v, {...o, index, label: index === null ? row.label : `${label} ${row.label}`}),
    });
    sliders.set(id, s);
    return s;
  };

  function build(kind, rows) {
    switch (kind) {
      case "slider": return rows.map((r) => sliderFor(r));
      case "segmented": return rows.map((r) => {
        const seg = segmented(r.values.map((v) => ({value: v, label: v[0].toUpperCase() + v.slice(1)})), {value: r.def, label: r.label, onChange: (v) => h.onParam(r.key, v, {final: true, label: r.label})});
        seg.dataset.param = r.key;
        updaters.push(({localTarget}) => {
          const v = getPath(localTarget, r.key);
          if (seg.value !== v) seg.set(v);
        });
        return el("div.dev-row", el("span.dev-row-label", r.label), seg);
      });
      case "wb-mode": return rows.map((r) => {
        const sel = select(WB_MODES.map((m) => ({value: m, label: WB_LABELS[m]})), {value: r.def, label: "White balance", onChange: (v) => h.onParam(r.key, v, {final: true, label: "White balance"})});
        sel.classList.add("compact");
        sel.dataset.param = r.key;
        const asShotOpt = sel.querySelector('option[value="as_shot"]');
        const pick = iconButton("eyedropper", "White-balance picker: click a neutral point", () => h.onPickWB(), {keys: "W", cls: "small wb-pick-btn"});
        updaters.push(({localTarget, isLayer}) => {
          if (asShotOpt) setText(asShotOpt, isLayer ? "Inherit (Base)" : WB_LABELS.as_shot);
          const v = getPath(localTarget, r.key);
          if (sel.value !== v) sel.value = v;
          if (sel.disabled !== globalDisabled) sel.disabled = globalDisabled;
          if (pick.disabled !== globalDisabled) pick.disabled = globalDisabled;
        });
        cropUI.wbPick = pick;
        return el("div.dev-row.wb-row", el("span.dev-row-label", r.label), sel, pick);
      });
      case "curve": {
        curve = curveEditor({rows, getCurve: (ch) => getPath(h.params(), `curve.${ch}`), onChange: (key, v, o) => h.onParam(key, v, {...o, label: "Tone curve"})});
        updaters.push(() => { curve.setDisabled(globalDisabled); curve.sync(); });
        return [curve.node];
      }
      case "bands": {
        const items = rows.map((r) => ({
          id: r.key, label: r.label,
          panel: el("div.band-list", HSL_BANDS.map((band, i) => {
            const s = sliderFor(r, i, band[0].toUpperCase() + band.slice(1));
            s.classList.add("band-slider");
            s.style.setProperty("--swatch", HSL_SWATCH[i]);
            return s;
          })),
        }));
        const t = tabs(items, {label: "HSL", cls: "hsl-tabs"});
        return [t.node];
      }
      case "lens": return rows.map((r) => {
        const cb = checkbox(r.label, {checked: false, onChange: (v) => h.onParam(r.key, v, {final: true, label: r.label})});
        cb.dataset.param = r.key;
        const note = el("small.lens-note.muted", {hidden: true}, LENS_NOTE[r.key]);
        updaters.push(({baseParams, caps, isLayer}) => {
          const name = r.key.split(".")[1];
          const original = isOriginal(baseParams);
          const has = !original && !!caps?.lens?.[name];
          cb.input.checked = has && !!getPath(baseParams, r.key);
          setText(note, original ? "Already applied by the camera." : LENS_NOTE[r.key]);
          const locked = globalDisabled || isLayer || !has;
          cb.input.disabled = locked;
          cb.classList.toggle("disabled", locked);
          note.hidden = has;
        });
        return el("div.lens-row", cb, note);
      });
      case "crop": return [cropBlock()];
      default: return [];
    }
  }

  function cropBlock() {
    const toggle = button("Crop", () => h.crop.toggle(), {glyph: "crop", keys: "R", title: "Open the crop tool", cls: "small crop-toggle"});
    const done = button("Done", () => h.crop.done(), {kind: "primary", cls: "small crop-done", keys: "Enter", title: "Apply the crop"});
    const cancel = button("Cancel", () => h.crop.cancel(), {cls: "small crop-cancel", keys: "Esc", title: "Leave the crop unchanged"});
    done.hidden = true;
    cancel.hidden = true;
    const aspect = select(ASPECTS.map((a) => ({value: a.id, label: a.label})), {value: "free", label: "Aspect ratio", onChange: (v) => h.crop.aspect(v)});
    aspect.classList.add("compact", "crop-aspect");
    const orient = iconButton("swap", "Portrait or landscape", () => h.crop.portrait(), {cls: "small crop-orient"});
    const rotL = iconButton("rotate", "Rotate left (counter-clockwise)", () => h.crop.rotate(-1), {cls: "small crop-rotl"});
    const rotR = iconButton("rotate", "Rotate right (clockwise)", () => h.crop.rotate(1), {cls: "small crop-rotr mirror-x"});
    const flip = iconButton("flip", "Flip horizontally", () => h.crop.flip(), {cls: "small crop-flip"});
    const reset = button("Reset crop", () => h.crop.reset(), {cls: "small quiet crop-reset"});
    const size = el("span.crop-size.muted");
    Object.assign(cropUI, {toggle, done, cancel, aspect, orient, rotL, rotR, flip, reset, size});
    return el("div.crop-block",
      el("div.dev-row.crop-actions", toggle, done, cancel, el("span.grow"), reset),
      el("div.dev-row", el("span.dev-row-label", "Aspect"), aspect, orient),
      el("div.dev-row", el("span.dev-row-label", "Rotate"), rotL, rotR, flip, el("span.grow"), size));
  }

  const body = el("div.dev-panels");
  for (const panel of PANELS) {
    const rows = PARAMS.filter((r) => r.panel === panel.id && r.control);
    const content = el("div.dev-panel-body");
    const isGlobalPanel = GLOBAL_PANELS.has(panel.id);
    let lockBar = null;
    let switchBtn = null;
    if (isGlobalPanel) {
      switchBtn = button("Edit Base", () => h.onSelectBase?.(), {cls: "small quiet global-switch-btn", title: "Switch to global Base to edit this panel"});
      switchBtn.dataset.action = "switch-base";
      lockBar = el("div.global-lock-bar", {hidden: true, dataset: {globalLock: panel.id}},
        el("span.global-lock-text", "Global · Base only"), switchBtn);
      content.append(lockBar);
    }
    let section = null;
    let sectionNode = content;
    const done = new Set();
    for (const row of rows) {
      if (row.section !== section) {
        section = row.section;
        sectionNode = section ? el("div.dev-subsection", el("p.dev-subtitle", section)) : content;
        if (section) content.append(sectionNode);
      }
      // Kinds that build one control for several rows (curve, bands, crop) run once per panel.
      const many = ["curve", "bands", "crop"].includes(row.control);
      if (many && done.has(row.control)) continue;
      done.add(row.control);
      const sameKind = many ? rows.filter((r) => r.control === row.control) : [row];
      sectionNode.append(...build(row.control, sameKind));
    }
    if (panel.id === "basic") {
      const prof = el("span.profile-readout.muted");
      const original = button("Leica Original", () => h.onTreatment(getBaseDefaults(), "Leica Original"), {
        cls: "small grow", title: "Edit the full-resolution JPEG inside the DNG. Reset to remove all edits.",
      });
      const rawButtons = new Map();
      function rawButton(label, source, title) {
        const b = button(label, () => h.onTreatment(source, label), {cls: "small grow", title});
        rawButtons.set(b, source);
        return b;
      }
      const colour = rawButton("RAW colour", GENERIC_DEFAULTS, "Return to the standard RAW colour treatment");
      const cameraBW = rawButton("Camera B&W", CAMERA_BW, "Match the monochrome preview using Saturation and the RGB curve");
      const cameraColor = rawButton("Camera Color", CAMERA_COLOR, "Match Leica Q2 JPEG colours on RAW using the Leica Q2 Color profile and editable RGB curve");
      const treatments = el("div.dev-sources", {hidden: true},
        el("div.dev-row", original, colour), el("div.dev-row", cameraBW, cameraColor));
      const profPill = el("span.global-pill", {hidden: true}, "Global");
      const profSwitch = button("Edit Base", () => h.onSelectBase?.(), {cls: "small quiet global-switch-btn", title: "Switch to global Base to change Profile or Look"});
      profSwitch.dataset.action = "switch-base";
      const profLock = el("div.global-lock-bar", {hidden: true, dataset: {globalLock: "profile"}},
        el("span.global-lock-text", "Profile & Look apply to Base only"), profSwitch);
      const profSection = el("div.dev-subsection.dev-profile-sub",
        el("div.dev-row.dev-subtitle-row", el("p.dev-subtitle", "Profile"), profPill),
        profLock, treatments, prof);
      clearProfLock = () => {
        profSection.classList.remove("global-locked");
        profPill.hidden = true;
        profLock.hidden = true;
      };
      updaters.push(({baseParams, isLayer}) => {
        const defaults = getBaseDefaults();
        original.hidden = !isOriginal(defaults);
        treatments.hidden = original.hidden && defaults.saturation !== -100;
        const profText = treatments.hidden ? `Profile: ${baseParams.profile}` :
          isOriginal(baseParams) ? "Source: embedded Leica JPEG" : "Source: DNG sensor data (RAW)";
        setText(prof, profText);
        setTip(prof, profText);
        profSection.classList.toggle("global-locked", isLayer);
        profPill.hidden = !isLayer;
        profLock.hidden = !isLayer;
        profSwitch.disabled = globalDisabled;
        if (treatments.hidden) return;
        original.disabled = globalDisabled || isLayer;
        original.setAttribute("aria-pressed", String(isOriginal(baseParams)));
        for (const [b, source] of rawButtons) {
          b.disabled = original.disabled;
          b.setAttribute("aria-pressed", String(sameTreatment(baseParams, source)));
        }
      });
      content.prepend(profSection);
    }
    const resetBtn = iconButton("refresh", `Reset ${panel.title}`, () => h.onPanelReset(panel.id, rows.map((r) => r.key), panel.title));
    resetBtn.dataset.panelReset = panel.id;
    const globalPill = isGlobalPanel ? el("span.global-pill", {hidden: true}, "Global") : null;
    const details = panelSection(panel.title, content, {open: panel.id !== "detail", actions: [globalPill, resetBtn].filter(Boolean), id: `dev-panel-${panel.id}`});
    details.dataset.panel = panel.id;
    if (panel.id === "crop") details.tabIndex = -1;
    if (isGlobalPanel) details.dataset.globalOnly = "true";
    sections.set(panel.id, details);
    panelMeta.set(panel.id, {resetBtn, globalPill, lockBar, switchBtn, content, title: panel.title, isGlobalPanel});
    body.append(details);
  }

  return {
    node: body,
    sliders,
    sections,
    curve: () => curve,
    cropUI,
    // Push the state into every control (not into a slider being dragged).
    sync(baseParams, caps, {asShot = null, layer = null, baseWB = null} = {}) {
      activeLayerRef = layer;
      lastAsShot = asShot;
      const isLayer = !!layer;
      const localTarget = isLayer ? layer.adjustments : baseParams;
      const wbFallback = isLayer ? (baseWB || wbValues(baseParams.wb, asShot)) : asShot;
      body.classList.toggle("editing-layer", isLayer);

      for (const [id, s] of sliders) {
        const m = /^(.*)\[(\d+)\]$/.exec(id);
        const key = m ? m[1] : id;
        const local = isLocalParamKey(key);
        const src = local ? localTarget : baseParams;
        let v = m ? getPath(src, key)[Number(m[2])] : getPath(src, key);
        if (id === "wb.temp" || id === "wb.tint") v = wbValues(src.wb, wbFallback)[id === "wb.temp" ? "temp" : "tint"];
        s.set(v);
        if (id === "wb.temp" || id === "wb.tint") s.classList.toggle("derived", src.wb.mode !== "custom");
        s.setDisabled(globalDisabled || (!local && isLayer));
      }

      for (const meta of panelMeta.values()) {
        if (meta.isGlobalPanel) {
          const det = sections.get(meta.lockBar.dataset.globalLock);
          det?.classList.toggle("global-locked", isLayer);
          if (meta.globalPill) meta.globalPill.hidden = !isLayer;
          if (meta.lockBar) meta.lockBar.hidden = !isLayer;
          if (meta.switchBtn) meta.switchBtn.disabled = globalDisabled;
          meta.resetBtn.disabled = globalDisabled || isLayer;
          setTip(meta.resetBtn, isLayer ? `${meta.title} is global (switch to Base to reset)` : `Reset ${meta.title}`);
          for (const n of meta.content.querySelectorAll("button, select, input")) {
            if (n === meta.switchBtn) continue;
            if (n.closest(".lens-row")) continue; // lens updater sets per-capability + lock state
            n.disabled = globalDisabled || isLayer;
          }
        } else {
          meta.resetBtn.disabled = globalDisabled;
          const resetLabel = isLayer ? `Reset ${meta.title} on ${layer.name}` : `Reset ${meta.title}`;
          meta.resetBtn.setAttribute("aria-label", resetLabel);
          setTip(meta.resetBtn, resetLabel);
        }
      }

      for (const fn of updaters) fn({baseParams, localTarget, caps, isLayer, layer, asShot, wbFallback});
    },
    setCropActive(on, {canDone = true} = {}) {
      cropUI.toggle.hidden = on;
      cropUI.done.hidden = !on;
      cropUI.cancel.hidden = !on;
      cropUI.done.disabled = !canDone;
      sections.get("crop")?.classList.toggle("crop-active", on);
      if (on) sections.get("crop").open = true;
    },
    setCropInfo({aspect, portrait, text}) {
      if (aspect && cropUI.aspect.value !== aspect) cropUI.aspect.value = aspect;
      cropUI.orient.setAttribute("aria-pressed", String(!!portrait));
      setText(cropUI.size, text || "");
    },
    setPicking(on) { cropUI.wbPick?.setAttribute("aria-pressed", String(!!on)); },
    clearLayerLock() {
      activeLayerRef = null;
      body.classList.remove("editing-layer");
      clearProfLock?.();
      for (const meta of panelMeta.values()) {
        if (!meta.isGlobalPanel) continue;
        const det = sections.get(meta.lockBar.dataset.globalLock);
        det?.classList.remove("global-locked");
        if (meta.globalPill) meta.globalPill.hidden = true;
        if (meta.lockBar) meta.lockBar.hidden = true;
      }
    },
    finishInteraction(opts) {
      for (const s of sliders.values()) s.finishInteraction?.(opts);
      curve?.finishInteraction?.(opts);
    },
    setDisabled(on) {
      const next = !!on;
      if (next === globalDisabled) return;
      globalDisabled = next;
      body.classList.toggle("disabled", globalDisabled);
      for (const s of sliders.values()) s.setDisabled(globalDisabled);
      // Re-enabling is followed by sync(), which disables what the photo or layer lock forbids.
      for (const n of body.querySelectorAll("button, select, input")) n.disabled = globalDisabled;
      curve?.setDisabled(globalDisabled);
    },
    destroy() { curve?.destroy(); },
  };
}
