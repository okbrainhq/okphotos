// modules/develop/slider.js - the Develop slider: D1's slider look (.slider, .slider-head,
// components.css) with what Develop needs on top of it:
//   - a drag state, so the module can render low-resolution frames while dragging and a full one
//     on release (onInput(v, {final: false, t0}) while dragging, {final: true} at the end);
//   - display scales: "mired" for colour temperature (the range runs in position units);
//   - double-click to reset (to the value `reset()` returns: the image default), click the number
//     to type a value, arrow keys nudge (Shift: ten times), Home/End go to the ends;
//   - no layout reads anywhere in the input path.
// The node carries data-param, data-index, data-min, data-max and data-default for tests.
import {el, setText, uid} from "../../lib/dom.js";
import {setTip} from "../../lib/components.js";
import {tempToPos, posToTemp, quantise, clampTo} from "./schema.js";

const POS_STEPS = 1000;

export function devSlider(row, {index = null, label = row.label, reset, onInput, tip = null, cls = ""} = {}) {
  const id = uid("dslider");
  const mired = row.scale === "mired";
  const range = el("input", {type: "range", id, "aria-label": label});
  if (mired) {
    range.min = "0"; range.max = String(POS_STEPS); range.step = "1";
  } else {
    range.min = String(row.min); range.max = String(row.max); range.step = String(row.step || "any");
  }
  const out = el("output.slider-value", {for: id, tabindex: "-1"});
  const name = el("label.slider-label", {for: id}, label);
  if (tip) setTip(name, tip);
  const centered = !mired && row.min < 0 && row.max > 0;
  const node = el("div.slider.dev-slider", {
    class: [centered ? "centered" : null, row.track ? `track-${row.track}` : null, cls || null].filter(Boolean).join(" ") || null,
    dataset: {param: row.key, min: String(row.min), max: String(row.max), default: String(Array.isArray(row.def) ? row.def[index ?? 0] : row.def), ...(index !== null ? {index: String(index)} : {})},
  }, el("div.slider-head", name, out), range);

  let value = Array.isArray(row.def) ? row.def[index ?? 0] : row.def;
  let dragging = false;
  let repeating = false;
  let disabled = false;
  let cancelEditFn = null;
  let endDragFn = null;

  const toPos = (v) => (mired ? Math.round(tempToPos(v) * POS_STEPS) : v);
  const fromPos = (p) => (mired ? quantise(row, posToTemp(p / POS_STEPS)) : quantise(row, p));
  const zero = centered ? ((0 - row.min) / (row.max - row.min)) * 100 : 0;
  node.style.setProperty("--zero", `${zero}%`);

  function paint() {
    setText(out, row.fmt ? row.fmt(value) : String(value));
    const pos = mired ? tempToPos(value) * 100 : ((value - row.min) / (row.max - row.min)) * 100;
    node.style.setProperty("--pct", `${Math.max(0, Math.min(100, pos))}%`);
  }

  function emit(v, final, t0 = null) {
    value = v;
    paint();
    onInput?.(v, {final, t0, index});
  }

  range.addEventListener("pointerdown", (e) => {
    if (e.button !== 0 || disabled) return;
    endDragFn?.(false);
    dragging = true;
    node.classList.add("dragging");
    const up = (commit = true) => {
      removeEventListener("pointerup", onUp, true);
      removeEventListener("pointercancel", onUp, true);
      if (endDragFn === up) endDragFn = null;
      if (!dragging) return;
      dragging = false;
      node.classList.remove("dragging");
      if (commit) emit(value, true);
    };
    const onUp = () => up(true);
    endDragFn = up;
    addEventListener("pointerup", onUp, true);
    addEventListener("pointercancel", onUp, true);
  });
  range.addEventListener("input", (e) => {
    const v = fromPos(Number(range.value));
    if (v === value && dragging) return;
    emit(v, !dragging, e.timeStamp);
  });
  // Arrow keys nudge by the row's nudge (not the drag step); Shift is ten nudges.
  range.addEventListener("keydown", (e) => {
    let v = null;
    const n = (row.nudge || row.step || 1) * (e.shiftKey ? 10 : 1);
    if (e.key === "ArrowRight" || e.key === "ArrowUp") v = value + n;
    else if (e.key === "ArrowLeft" || e.key === "ArrowDown") v = value - n;
    else if (e.key === "PageUp") v = value + n * 10;
    else if (e.key === "PageDown") v = value - n * 10;
    else if (e.key === "Home") v = row.min;
    else if (e.key === "End") v = row.max;
    else return;
    e.preventDefault();
    v = clampTo(row, Number(v.toFixed(6)));
    if (v === value) return;
    range.value = String(toPos(v));
    // A held key repeats: those steps are interactive (like a drag), the release is final.
    if (e.repeat) { repeating = true; emit(v, false, e.timeStamp); } else emit(v, true, e.timeStamp);
  });
  range.addEventListener("keyup", () => { if (repeating) { repeating = false; emit(value, true); } });
  range.addEventListener("blur", () => { if (repeating) { repeating = false; emit(value, true); } });
  const doReset = () => {
    if (disabled) return;
    const v = reset ? reset() : row.def;
    if (v == null) return;
    range.value = String(toPos(v));
    emit(v, true);
  };
  name.addEventListener("dblclick", doReset);
  range.addEventListener("dblclick", doReset);
  setTip(range, `${label}: double-click to reset, arrows to nudge`);

  out.addEventListener("click", () => {
    if (disabled) return;
    const input = el("input.slider-edit", {type: "number", min: String(row.min), max: String(row.max), step: "any", "aria-label": label});
    input.value = String(value);
    out.replaceWith(input);
    input.focus();
    input.select();
    let finished = false;
    const done = (commit, {restoreFocus = true} = {}) => {
      if (finished) return;
      finished = true;
      cancelEditFn = null;
      if (input.isConnected) input.replaceWith(out);
      const v = Number(input.value);
      if (commit && input.value.trim() !== "" && Number.isFinite(v)) {
        const c = clampTo(row, v);
        if (c !== value) {
          range.value = String(toPos(c));
          emit(c, true);
        }
      }
      if (restoreFocus) range.focus();
    };
    cancelEditFn = () => done(false, {restoreFocus: false});
    input.addEventListener("keydown", (e) => {
      if (e.key === "Enter") { e.preventDefault(); done(true); }
      if (e.key === "Escape") { e.preventDefault(); e.stopPropagation(); done(false); }
    });
    input.addEventListener("blur", () => done(true));
  });

  node.input = range;
  node.row = row;
  node.get = () => value;
  // Update without firing (undo, presets, another control). A dragged slider is left alone.
  node.set = (v) => {
    if (dragging || v === value) return;
    value = v;
    range.value = String(toPos(v));
    paint();
  };
  node.setDisabled = (on) => {
    const next = !!on;
    if (next === disabled) return;
    disabled = next;
    range.disabled = disabled;
    node.classList.toggle("disabled", disabled);
  };
  node.finishInteraction = ({commit = true} = {}) => {
    cancelEditFn?.();
    if (dragging) endDragFn?.(commit);
    if (repeating) {
      repeating = false;
      if (commit) emit(value, true);
    }
  };
  node.isDragging = () => dragging;
  range.value = String(toPos(value));
  paint();
  return node;
}
