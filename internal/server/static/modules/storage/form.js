// modules/storage/form.js - small form helpers for Settings and Backup (WP-D5): a field with an
// inline error slot addressed by the API's dotted `param` (API.md 1.4, 10), and the mapping of a
// 400 bad_request (or root_invalid) onto that field.
import {el, uid} from "../../lib/dom.js";

// A labelled control with a hint and an error line. `param` is the API name ("apply.policy").
export function formField(label, control, {param = null, hint = null, cls = ""} = {}) {
  const id = control.id || uid("f");
  if (/^(INPUT|SELECT|TEXTAREA)$/.test(control.tagName)) control.id = id;
  const err = el("span.st-field-error", {role: "alert", id: uid("err")});
  const node = el("div.st-field", {class: cls || null, dataset: {param: param || ""}},
    /^(INPUT|SELECT|TEXTAREA)$/.test(control.tagName) ? el("label.field-label", {for: id}, label) : el("span.field-label", label),
    control, hint ? el("small.field-hint", hint) : null, err);
  node.control = control;
  node.setError = (text) => {
    err.textContent = text || "";
    node.classList.toggle("invalid", !!text);
    const target = /^(INPUT|SELECT|TEXTAREA)$/.test(control.tagName) ? control : control.querySelector("input, select, button");
    if (target) {
      if (text) { target.setAttribute("aria-invalid", "true"); target.setAttribute("aria-describedby", err.id); }
      else { target.removeAttribute("aria-invalid"); target.removeAttribute("aria-describedby"); }
    }
  };
  return node;
}

export function numberInput({value = "", min = null, max = null, step = "1", label = null, width = null} = {}) {
  const n = el("input", {type: "number", min: min ?? null, max: max ?? null, step, "aria-label": label, autocomplete: "off"});
  n.value = value == null ? "" : String(value);
  if (width) n.style.width = width;
  return n;
}
export function timeInput({value = "", label = null} = {}) {
  const t = el("input", {type: "time", "aria-label": label, step: "60"});
  t.value = value || "";
  return t;
}

// Shows `err` (an ApiError) on the field whose data-param matches its `param`. Returns true if a
// field took it. A param without an exact field goes to the closest parent ("cache" for
// "cache.originals_cap_bytes" is not a field, but "backup.schedule" may be).
export function showFieldError(root, err) {
  const param = err?.data?.param;
  if (!param) return false;
  let p = param;
  while (p) {
    const f = root.querySelector(`.st-field[data-param="${CSS.escape(p)}"]`);
    if (f) {
      f.setError(`${err.message}${p !== param ? ` (${param})` : ""}`);
      f.querySelector("input, select, button")?.focus();
      return true;
    }
    p = p.includes(".") ? p.slice(0, p.lastIndexOf(".")) : "";
  }
  return false;
}

export function clearFieldErrors(root) {
  for (const f of root.querySelectorAll(".st-field")) f.setError?.("");
}
