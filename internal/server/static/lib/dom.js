// lib/dom.js - tiny DOM helpers shared by the shell and every module. No framework.
//
//   el("button.primary", {type: "button", onclick: fn, dataset: {id: 3}}, "Save", iconNode)
//
// The tag string takes ".class" and "#id" suffixes. Attributes: `class`, `dataset`, `style` is
// refused (the CSP forbids inline styles; set properties through `node.style.x = …` instead,
// which the CSP allows), `on<event>` adds a listener, booleans set or remove the attribute,
// everything else is setAttribute. Children: nodes, strings (as text), arrays, null/false skipped.

export const $ = (selector, root = document) => root.querySelector(selector);
export const $$ = (selector, root = document) => [...root.querySelectorAll(selector)];

export function el(spec, attrs, ...children) {
  if (attrs == null || typeof attrs !== "object" || attrs instanceof Node || Array.isArray(attrs)) {
    if (attrs != null && attrs !== false) children.unshift(attrs);
    attrs = {};
  }
  const m = /^([a-z0-9-]+)?((?:[.#][\w-]+)*)$/i.exec(spec);
  if (!m) throw new Error(`el: bad spec ${spec}`);
  const node = document.createElement(m[1] || "div");
  for (const part of m[2].match(/[.#][\w-]+/g) || []) {
    if (part[0] === ".") node.classList.add(part.slice(1));
    else node.id = part.slice(1);
  }
  for (const [key, value] of Object.entries(attrs)) {
    if (value == null || value === false) continue;
    if (key === "class") node.className = [node.className, value].filter(Boolean).join(" ");
    else if (key === "dataset") Object.assign(node.dataset, value);
    else if (key === "style") throw new Error("el: inline style attributes are refused by the CSP");
    else if (key.startsWith("on") && typeof value === "function") node.addEventListener(key.slice(2), value);
    else if (key === "text") node.textContent = value;
    else if (value === true) node.setAttribute(key, "");
    else node.setAttribute(key, String(value));
  }
  append(node, children);
  return node;
}

export function append(node, children) {
  for (const child of children.flat(Infinity)) {
    if (child == null || child === false) continue;
    node.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
  return node;
}

// Replace every child of `node`.
export function render(node, ...children) {
  node.replaceChildren();
  return append(node, children);
}

// Listen and get a function that stops listening.
export function on(target, type, handler, options) {
  target.addEventListener(type, handler, options);
  return () => target.removeEventListener(type, handler, options);
}

// Set a text-only node's content (no-op when unchanged, to avoid layout work).
export function setText(node, value) {
  const text = String(value ?? "");
  if (node.textContent !== text) node.textContent = text;
}

// Unique ids for aria wiring.
let nextId = 0;
export const uid = (prefix = "ok") => `${prefix}-${++nextId}`;

// Focusable descendants, in tab order (used by the dialog focus trap and menus).
const FOCUSABLE = 'a[href], button:not([disabled]), input:not([disabled]):not([type=hidden]), select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"]), [contenteditable="true"]';
export function focusables(root) {
  return [...root.querySelectorAll(FOCUSABLE)].filter((n) => !n.closest("[hidden], [inert]") && n.getClientRects().length > 0);
}
