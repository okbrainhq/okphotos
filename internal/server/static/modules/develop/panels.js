// modules/develop/panels.js - the right-hand Develop panels, generated from the PARAMS table of
// schema.js (which mirrors docs/PARAMS.md): every row names its panel, section and control kind,
// and this file only knows how to build each kind. Panels: Basic, Tone Curve, HSL, Crop, Lens
// Corrections, Detail. Each panel has a reset button (back to the image defaults).
//
// The module owns the state; controls report changes through onParam(key, value, opts) and the
// module pushes state back with sync(params, caps). Dragged sliders are never touched by sync.
import {el, setText} from "../../lib/dom.js";
import {panelSection, segmented, select, checkbox, iconButton, button, tabs} from "../../lib/components.js";
import {GENERIC_DEFAULTS, CAMERA_BW, isOriginal, sameTreatment, PARAMS, PANELS, WB_MODES, WB_LABELS, HSL_BANDS, HSL_SWATCH, getPath, wbValues} from "./schema.js";
import {devSlider} from "./slider.js";
import {curveEditor} from "./curve-editor.js";
import {ASPECTS} from "./geometry.js";

const LENS_NOTE = {
  "lens.distortion": "This file carries no distortion data.",
  "lens.vignette": "This file carries no vignetting data.",
  "lens.ca": "This file carries no chromatic-aberration data.",
};

// handlers: onParam(key, value, {final, t0, index, label}), defaults() → image defaults (full),
// onPanelReset(panelId, keys), onTreatment(source, label), crop: {toggle, done, cancel, rotate(dir), flip, aspect(id),
// portrait(), reset()}, onPickWB().
export function buildPanels(h) {
  const sliders = new Map();   // "key" or "key[i]" → slider
  const updaters = [];         // (params, caps, ctx) → void, for non-slider controls
  const sections = new Map();  // panel id → <details>
  let curve = null;
  const cropUI = {};

  const sliderFor = (row, index = null, label = row.label) => {
    const id = index === null ? row.key : `${row.key}[${index}]`;
    const s = devSlider(row, {
      index, label,
      reset: () => {
        const v = getPath(h.defaults(), row.key);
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
        updaters.push((p) => seg.set(getPath(p, r.key)));
        return el("div.dev-row", el("span.dev-row-label", r.label), seg);
      });
      case "wb-mode": return rows.map((r) => {
        const sel = select(WB_MODES.map((m) => ({value: m, label: WB_LABELS[m]})), {value: r.def, label: "White balance", onChange: (v) => h.onParam(r.key, v, {final: true, label: "White balance"})});
        sel.classList.add("compact");
        sel.dataset.param = r.key;
        const pick = iconButton("eyedropper", "White-balance picker: click a neutral point", () => h.onPickWB(), {keys: "W", cls: "small wb-pick-btn"});
        updaters.push((p) => { sel.value = getPath(p, r.key); });
        cropUI.wbPick = pick;
        return el("div.dev-row.wb-row", el("span.dev-row-label", r.label), sel, pick);
      });
      case "curve": {
        curve = curveEditor({rows, getCurve: (ch) => getPath(h.params(), `curve.${ch}`), onChange: (key, v, o) => h.onParam(key, v, {...o, label: "Tone curve"})});
        updaters.push(() => curve.sync());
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
        const cb = checkbox(r.label, {checked: r.def, onChange: (v) => h.onParam(r.key, v, {final: true, label: r.label})});
        cb.dataset.param = r.key;
        const note = el("small.lens-note.muted", {hidden: true}, LENS_NOTE[r.key]);
        updaters.push((p, caps) => {
          cb.input.checked = !!getPath(p, r.key);
          const name = r.key.split(".")[1];
          const has = !isOriginal(p) && !!caps?.lens?.[name];
          setText(note, isOriginal(p) ? "Already applied by the camera." : LENS_NOTE[r.key]);
          cb.input.disabled = !has;
          cb.classList.toggle("disabled", !has);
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
    Object.assign(cropUI, {toggle, done, cancel, aspect, orient, rotL, rotR, flip, size});
    return el("div.crop-block",
      el("div.dev-row.crop-actions", toggle, done, cancel, el("span.grow"), reset),
      el("div.dev-row", el("span.dev-row-label", "Aspect"), aspect, orient),
      el("div.dev-row", el("span.dev-row-label", "Rotate"), rotL, rotR, flip, el("span.grow"), size));
  }

  const body = el("div.dev-panels");
  for (const panel of PANELS) {
    const rows = PARAMS.filter((r) => r.panel === panel.id && r.control);
    const content = el("div.dev-panel-body");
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
      const original = button("Leica Original", () => h.onTreatment(h.defaults(), "Leica Original"), {
        cls: "small grow", title: "Edit the full-resolution JPEG inside the DNG. Reset to remove all edits.",
      });
      const camera = button("Camera B&W", () => h.onTreatment(CAMERA_BW, "Camera B&W"), {
        cls: "small grow", title: "Match the monochrome preview using Saturation and the RGB curve",
      });
      const colour = button("RAW colour", () => h.onTreatment(GENERIC_DEFAULTS, "RAW colour"), {
        cls: "small grow", title: "Return Saturation and the RGB curve to standard colour",
      });
      const treatments = el("div.dev-sources", {hidden: true}, original, el("div.dev-row", camera, colour));
      updaters.push((p) => {
        const defaults = h.defaults();
        original.hidden = !isOriginal(defaults);
        treatments.hidden = original.hidden && defaults.saturation !== -100;
        setText(prof, treatments.hidden ? `Profile: ${p.profile}` :
          isOriginal(p) ? "Source: embedded Leica JPEG" : "Source: DNG sensor data (RAW)");
        if (treatments.hidden) return;
        original.setAttribute("aria-pressed", String(isOriginal(p)));
        camera.setAttribute("aria-pressed", String(sameTreatment(p, CAMERA_BW)));
        colour.setAttribute("aria-pressed", String(sameTreatment(p, GENERIC_DEFAULTS)));
      });
      content.prepend(el("div.dev-subsection", el("p.dev-subtitle", "Profile"), treatments, prof));
    }
    const resetBtn = iconButton("refresh", `Reset ${panel.title}`, () => h.onPanelReset(panel.id, rows.map((r) => r.key), panel.title));
    resetBtn.dataset.panelReset = panel.id;
    const details = panelSection(panel.title, content, {open: panel.id !== "detail", actions: [resetBtn], id: `dev-panel-${panel.id}`});
    details.dataset.panel = panel.id;
    sections.set(panel.id, details);
    body.append(details);
  }

  return {
    node: body,
    sliders,
    sections,
    curve: () => curve,
    cropUI,
    // Push the state into every control (not into a slider being dragged).
    sync(p, caps, {asShot = null} = {}) {
      for (const [id, s] of sliders) {
        const m = /^(.*)\[(\d+)\]$/.exec(id);
        let v = m ? getPath(p, m[1])[Number(m[2])] : getPath(p, id);
        if (id === "wb.temp" || id === "wb.tint") v = wbValues(p.wb, asShot)[id === "wb.temp" ? "temp" : "tint"];
        s.set(v);
        if (id === "wb.temp" || id === "wb.tint") s.classList.toggle("derived", p.wb.mode !== "custom");
      }
      for (const fn of updaters) fn(p, caps);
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
      if (aspect) cropUI.aspect.value = aspect;
      cropUI.orient.setAttribute("aria-pressed", String(!!portrait));
      setText(cropUI.size, text || "");
    },
    setPicking(on) { cropUI.wbPick?.setAttribute("aria-pressed", String(!!on)); },
    setDisabled(on) {
      body.classList.toggle("disabled", !!on);
      for (const s of sliders.values()) s.setDisabled(on);
      // Re-enabling is followed by sync(), which disables what the photo does not support again.
      for (const n of body.querySelectorAll("button, select, input")) n.disabled = !!on;
      curve?.setDisabled(on);
    },
    destroy() { curve?.destroy(); },
  };
}
