// lib/dialog.js - modal dialogs on <dialog>: focus trap, Esc, a keyboard scope, and the confirm,
// prompt and alert helpers.
//
//   const d = openDialog({title: "Rename", body: node, actions: [
//     {label: "Cancel", value: null},
//     {label: "Rename", kind: "primary", run: async (d) => { …; return value; }},  // throw → error shown, stays open
//   ]});
//   const value = await d.result;          // the action's value, or dismissValue on Esc / close
//
// While a dialog is open the keyboard manager routes keys only to the dialog's scope
// (`keys` option); Mod+Enter runs the primary action. Focus returns to where it was.
import {el, focusables} from "./dom.js";
import {icon} from "./icons.js";

let keyboard = null;
export function useKeyboard(kb) { keyboard = kb; }

const stack = [];
export const openDialogs = () => stack.length;

export function openDialog({title, body = null, message = null, actions = [{label: "Close", value: null, kind: "primary"}], dismissValue = null, dismissable = true, size = "md", initialFocus = null, keys = [], cls = "", onOpen = null} = {}) {
  const previous = document.activeElement;
  const titleId = `dlg-title-${Math.random().toString(36).slice(2, 8)}`;
  const error = el("p.dialog-error.error", {role: "alert", hidden: true});
  const footer = el("div.dialog-footer");
  const closeBtn = el("button.icon-button.quiet.dialog-close", {type: "button", "aria-label": "Close"}, icon("x"));
  const bodyNode = el("div.dialog-body",
    el("div.dialog-title-row", el("h2", {id: titleId}, title || ""), dismissable ? closeBtn : null),
    message ? el("p.dialog-message", message) : null,
    typeof body === "string" ? el("p", body) : body,
    error);
  const node = el("dialog", {class: ["dialog", `size-${size}`, cls].filter(Boolean).join(" "), "aria-labelledby": titleId}, bodyNode, actions.length ? footer : null);

  let settle;
  const result = new Promise((resolve) => { settle = resolve; });
  let closed = false;
  let busy = false;
  const scope = keyboard?.pushDialog();

  const handle = {
    node, result, body: bodyNode,
    close(value = dismissValue) {
      if (closed) return;
      closed = true;
      scope?.pop();
      const i = stack.indexOf(handle);
      if (i >= 0) stack.splice(i, 1);
      node.close();
      node.remove();
      if (previous?.isConnected) previous.focus?.({preventScroll: true});
      settle(value);
    },
    setError(text) {
      error.textContent = text || "";
      error.hidden = !text;
    },
    setBusy(on) {
      busy = on;
      for (const b of footer.querySelectorAll("button")) b.disabled = on || b.dataset.disabled === "1";
      node.setAttribute("aria-busy", String(on));
    },
  };

  const buttons = actions.map((a) => {
    const b = el("button", {type: "button", class: a.kind || null, dataset: {disabled: a.disabled ? "1" : "0"}, disabled: !!a.disabled});
    if (a.glyph) b.append(icon(a.glyph));
    b.append(el("span", a.label));
    b.addEventListener("click", () => runAction(a));
    footer.append(b);
    return b;
  });
  const primary = actions.find((a) => a.kind === "primary" || a.kind === "destructive");

  async function runAction(a) {
    if (busy) return;
    if (!a.run) return handle.close(a.value);
    handle.setError("");
    handle.setBusy(true);
    try {
      const v = await a.run(handle);
      if (v !== undefined && !closed) handle.close(v);
      else if (!closed && a.closes !== false) handle.close(a.value);
    } catch (err) {
      handle.setError(err?.message || String(err));
    } finally {
      if (!closed) handle.setBusy(false);
    }
  }
  handle.buttons = buttons;
  handle.run = (label) => { const a = actions.find((x) => x.label === label); if (a) runAction(a); };

  closeBtn.addEventListener("click", () => handle.close());
  node.addEventListener("cancel", (e) => { e.preventDefault(); if (dismissable && !busy) handle.close(); });
  node.addEventListener("keydown", (e) => {
    if (e.key === "Escape") {
      e.preventDefault();
      e.stopPropagation();
      if (dismissable && !busy) handle.close();
      return;
    }
    if (e.key === "Tab") {
      // Keep the focus inside: wrap around at both ends.
      const list = focusables(node);
      if (!list.length) { e.preventDefault(); return; }
      const first = list[0];
      const last = list[list.length - 1];
      if (e.shiftKey && (document.activeElement === first || !node.contains(document.activeElement))) { e.preventDefault(); last.focus(); }
      else if (!e.shiftKey && (document.activeElement === last || !node.contains(document.activeElement))) { e.preventDefault(); first.focus(); }
    }
  });
  // Clicking the backdrop (the dialog element itself, outside the content) dismisses.
  node.addEventListener("click", (e) => {
    if (e.target !== node || !dismissable || busy) return;
    const r = node.getBoundingClientRect();
    if (e.clientX < r.left || e.clientX > r.right || e.clientY < r.top || e.clientY > r.bottom) handle.close();
  });

  if (scope) {
    if (primary) scope.register({keys: "Mod+Enter", label: `${primary.label}`, run: () => { runAction(primary); }});
    for (const k of keys) scope.register(k);
  }

  document.body.append(node);
  stack.push(handle);
  node.showModal();
  const target = typeof initialFocus === "string" ? node.querySelector(initialFocus) : initialFocus;
  (target || bodyNode.querySelector("input, select, textarea") || buttons.find((b, i) => actions[i] === primary) || buttons[0] || closeBtn)?.focus();
  onOpen?.(handle);
  return handle;
}

export function confirm({title = "Are you sure?", message = "", body = null, confirmLabel = "OK", cancelLabel = "Cancel", destructive = false} = {}) {
  return openDialog({
    title, message, body, size: "sm", dismissValue: false,
    actions: [
      {label: cancelLabel, value: false},
      {label: confirmLabel, value: true, kind: destructive ? "destructive" : "primary"},
    ],
  }).result;
}

export function alert({title = "Notice", message = "", body = null, label = "OK"} = {}) {
  return openDialog({title, message, body, size: "sm", actions: [{label, value: true, kind: "primary"}], dismissValue: true}).result.then(() => undefined);
}

// Resolves to the entered string, or null when cancelled. `validate(value)` may return an error
// text (or a Promise of one) to keep the dialog open; `submit(value)` may throw to show an error.
export function prompt({title = "Enter a value", message = "", label = "Value", value = "", placeholder = "", confirmLabel = "OK", cancelLabel = "Cancel", validate = null, submit = null, type = "text"} = {}) {
  const input = el("input", {type, placeholder, autocomplete: "off", spellcheck: "false"});
  input.value = value;
  const body = el("label.dialog-field", el("span.field-label", label), input);
  let dialog;
  const run = async () => {
    const v = input.value;
    const problem = validate ? await validate(v) : null;
    if (problem) throw new Error(problem);
    if (submit) await submit(v);
    return v;
  };
  dialog = openDialog({
    title, message, body, size: "sm", dismissValue: null, initialFocus: input,
    actions: [{label: cancelLabel, value: null}, {label: confirmLabel, kind: "primary", run}],
  });
  input.addEventListener("keydown", (e) => {
    if (e.key === "Enter" && !e.isComposing) { e.preventDefault(); dialog.run(confirmLabel); }
  });
  input.select();
  return dialog.result;
}
