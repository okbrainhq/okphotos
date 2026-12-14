// lib/components.js - base components in the OKDisk look (styles: theme.css + components.css).
//
// Each factory returns a DOM node (sometimes with a few methods attached) and never touches
// global state, except the tooltip and context-menu singletons, which are installed once by the
// shell. Inventory:
//   button, iconButton, badge, kbd, emptyState, progressBar, tabs, segmented, slider, field,
//   textInput, select, checkbox, panelSection, sidebar (with resizer), splitPane, table,
//   tooltip (data-tip), contextMenu, spinner
import {el, append, on, uid, setText} from "./dom.js";
import {icon} from "./icons.js";

// ---- buttons ----------------------------------------------------------------------------

// kind: "", "primary", "destructive", "quiet". `keys` shows a shortcut hint in the tooltip.
export function button(label, onClick, {kind = "", glyph = null, title = null, keys = null, disabled = false, type = "button", cls = ""} = {}) {
  const node = el("button", {type, class: [kind, cls].filter(Boolean).join(" ") || null, disabled});
  if (glyph) node.append(icon(glyph));
  if (label) node.append(el("span", label));
  if (title || keys) setTip(node, title || label, keys);
  if (onClick) node.addEventListener("click", onClick);
  return node;
}

export function iconButton(glyph, label, onClick, {kind = "quiet", keys = null, pressed = null, cls = "", disabled = false, filled = false} = {}) {
  const node = el("button", {type: "button", class: ["icon-button", kind, cls].filter(Boolean).join(" "), "aria-label": label, disabled});
  node.append(icon(glyph, {filled}));
  if (pressed !== null) node.setAttribute("aria-pressed", String(!!pressed));
  setTip(node, label, keys);
  if (onClick) node.addEventListener("click", onClick);
  return node;
}

// tone: "", "good", "attention", "error", "info".
export function badge(text, tone = "", {title = null} = {}) {
  const node = el("span", {class: ["badge", tone].filter(Boolean).join(" ")}, text);
  if (title) setTip(node, title);
  return node;
}

export function kbd(text) {
  return el("kbd", text);
}

export function spinner(label = "Loading") {
  return el("span.spinner", {role: "status", "aria-label": label});
}

export function emptyState(glyph, title, description, ...actions) {
  return el("div.card.empty", el("span.tile", icon(glyph)), el("h2", title), description ? el("p", description) : null, actions.length ? el("div.actions", actions) : null);
}

// ---- progress -----------------------------------------------------------------------------

// A determinate or indeterminate bar. bar.set({done, total, tone}); total 0 → indeterminate.
export function progressBar({done = 0, total = 0, tone = "", label = "Progress"} = {}) {
  const fill = el("div.progress-fill");
  const node = el("div.progress", {role: "progressbar", "aria-label": label, "aria-valuemin": "0"}, fill);
  node.set = ({done: d = 0, total: t = 0, tone: tn = ""} = {}) => {
    const pct = t > 0 ? Math.max(0, Math.min(100, (d / t) * 100)) : null;
    fill.className = ["progress-fill", tn, pct === null ? "indeterminate" : ""].filter(Boolean).join(" ");
    fill.style.width = pct === null ? "" : `${pct}%`;
    if (pct === null) { node.removeAttribute("aria-valuenow"); node.removeAttribute("aria-valuemax"); }
    else { node.setAttribute("aria-valuemax", "100"); node.setAttribute("aria-valuenow", pct.toFixed(0)); }
  };
  node.set({done, total, tone});
  return node;
}

// ---- tabs and segmented controls ------------------------------------------------------------

// items: [{id, label, glyph?, panel?: Node}], onChange(id). Arrow keys move between tabs
// (WAI-ARIA tabs pattern, automatic activation). Returns {node, list, select(id), value}.
export function tabs(items, {value = items[0]?.id, onChange = null, label = "Tabs", cls = ""} = {}) {
  const list = el("div.tabs", {role: "tablist", "aria-label": label});
  const panels = el("div.tab-panels");
  const node = el("div", {class: ["tabset", cls].filter(Boolean).join(" ")}, list, panels);
  const btns = new Map();
  for (const item of items) {
    const tabId = uid("tab");
    const panelId = uid("tabpanel");
    const b = el("button", {type: "button", role: "tab", id: tabId, "aria-controls": panelId, dataset: {tab: item.id}});
    if (item.glyph) b.append(icon(item.glyph));
    b.append(el("span", item.label));
    b.addEventListener("click", () => select(item.id, true));
    btns.set(item.id, b);
    list.append(b);
    const panel = el("div.tab-panel", {role: "tabpanel", id: panelId, "aria-labelledby": tabId, tabindex: "0"});
    if (item.panel) panel.append(item.panel);
    item._panel = panel;
    panels.append(panel);
  }
  list.addEventListener("keydown", (e) => {
    const ids = items.map((i) => i.id);
    const i = ids.indexOf(api.value);
    let next = null;
    if (e.key === "ArrowRight") next = ids[(i + 1) % ids.length];
    else if (e.key === "ArrowLeft") next = ids[(i - 1 + ids.length) % ids.length];
    else if (e.key === "Home") next = ids[0];
    else if (e.key === "End") next = ids[ids.length - 1];
    if (next) { e.preventDefault(); select(next, true); btns.get(next).focus(); }
  });
  const api = {node, list, value: null, panel: (id) => items.find((i) => i.id === id)?._panel, select};
  function select(id, user = false) {
    if (!btns.has(id)) return;
    api.value = id;
    for (const item of items) {
      const active = item.id === id;
      const b = btns.get(item.id);
      b.setAttribute("aria-selected", String(active));
      b.tabIndex = active ? 0 : -1;
      item._panel.hidden = !active;
    }
    if (user) onChange?.(id);
  }
  select(value);
  return api;
}

// A row of toggle buttons where exactly one is pressed. options: [{value, label, glyph?, title?}].
export function segmented(options, {value = options[0]?.value, onChange = null, label = "Options", iconsOnly = false} = {}) {
  const node = el("div.segmented", {role: "radiogroup", "aria-label": label});
  const btns = options.map((o) => {
    const b = el("button", {type: "button", role: "radio", dataset: {value: String(o.value)}});
    if (o.glyph) b.append(icon(o.glyph));
    if (!iconsOnly || !o.glyph) b.append(el("span", o.label));
    else b.setAttribute("aria-label", o.label);
    if (o.title || iconsOnly) setTip(b, o.title || o.label, o.keys);
    b.addEventListener("click", () => { set(o.value); onChange?.(o.value); });
    node.append(b);
    return b;
  });
  node.addEventListener("keydown", (e) => {
    if (e.key !== "ArrowRight" && e.key !== "ArrowLeft") return;
    e.preventDefault();
    const i = options.findIndex((o) => o.value === node.value);
    const j = (i + (e.key === "ArrowRight" ? 1 : -1) + options.length) % options.length;
    set(options[j].value);
    onChange?.(options[j].value);
    btns[j].focus();
  });
  node.dataset.nativeKeys = "left right";
  function set(v) {
    node.value = v;
    btns.forEach((b, i) => {
      const on_ = options[i].value === v;
      b.setAttribute("aria-checked", String(on_));
      b.tabIndex = on_ ? 0 : -1;
    });
  }
  node.set = set;
  set(value);
  return node;
}

// ---- form controls --------------------------------------------------------------------------

export function field(labelText, control, {hint = null} = {}) {
  const id = control.id || uid("field");
  control.id = id;
  const node = el("label", {for: id}, el("span.field-label", labelText), control);
  if (hint) node.append(el("small.field-hint", hint));
  return node;
}

export function textInput({value = "", placeholder = "", type = "text", name = null, onInput = null, onChange = null, spellcheck = false, label = null} = {}) {
  const node = el("input", {type, placeholder, name, spellcheck: String(spellcheck), autocomplete: "off", "aria-label": label});
  node.value = value;
  if (onInput) node.addEventListener("input", () => onInput(node.value));
  if (onChange) node.addEventListener("change", () => onChange(node.value));
  return node;
}

// options: [{value, label}] or strings.
export function select(options, {value = null, onChange = null, label = null} = {}) {
  const node = el("select", {"aria-label": label});
  for (const o of options) {
    const opt = typeof o === "object" ? o : {value: o, label: o};
    node.append(el("option", {value: String(opt.value)}, opt.label));
  }
  if (value !== null) node.value = String(value);
  if (onChange) node.addEventListener("change", () => onChange(node.value));
  return node;
}

export function checkbox(labelText, {checked = false, onChange = null, title = null} = {}) {
  const input = el("input", {type: "checkbox"});
  input.checked = checked;
  if (onChange) input.addEventListener("change", () => onChange(input.checked));
  const node = el("label.check", input, el("span", labelText));
  if (title) setTip(node, title);
  node.input = input;
  return node;
}

// A Develop-style slider: label and value on one row, the range below. Double-click on the
// label or the track resets to `reset`. The value can be typed: click the number.
// slider.set(v) updates without firing; onInput(v) fires while dragging, onChange(v) on release.
export function slider({label, min, max, step = 1, value = 0, reset = 0, format = (v) => String(v), onInput = null, onChange = null, centered = min < 0 && max > 0} = {}) {
  const id = uid("slider");
  const range = el("input", {type: "range", id, min: String(min), max: String(max), step: String(step)});
  range.value = String(value);
  const out = el("output.slider-value", {for: id, tabindex: "-1"});
  const name = el("label.slider-label", {for: id}, label);
  const node = el("div.slider", {class: centered ? "centered" : null}, el("div.slider-head", name, out), range);
  const paint = () => {
    const v = Number(range.value);
    setText(out, format(v));
    const pct = ((v - min) / (max - min)) * 100;
    node.style.setProperty("--pct", `${pct}%`);
    node.style.setProperty("--zero", `${((0 - min) / (max - min)) * 100}%`);
  };
  range.addEventListener("input", () => { paint(); onInput?.(Number(range.value)); });
  range.addEventListener("change", () => onChange?.(Number(range.value)));
  const doReset = () => { range.value = String(reset); paint(); onInput?.(reset); onChange?.(reset); };
  name.addEventListener("dblclick", doReset);
  range.addEventListener("dblclick", doReset);
  out.addEventListener("click", async () => {
    const input = el("input.slider-edit", {type: "number", min: String(min), max: String(max), step: String(step), "aria-label": label});
    input.value = range.value;
    out.replaceWith(input);
    input.focus();
    input.select();
    const done = (commit) => {
      if (!input.isConnected) return;
      input.replaceWith(out);
      const v = Number(input.value);
      if (commit && Number.isFinite(v)) {
        range.value = String(Math.max(min, Math.min(max, v)));
        paint();
        onInput?.(Number(range.value));
        onChange?.(Number(range.value));
      }
      range.focus();
    };
    input.addEventListener("keydown", (e) => {
      if (e.key === "Enter") { e.preventDefault(); done(true); }
      if (e.key === "Escape") { e.preventDefault(); e.stopPropagation(); done(false); }
    });
    input.addEventListener("blur", () => done(true));
  });
  node.input = range;
  node.set = (v) => { range.value = String(v); paint(); };
  node.get = () => Number(range.value);
  paint();
  return node;
}

// ---- panels, sidebars, resizers, split panes --------------------------------------------------

// A collapsible panel section (Lightroom's right-hand panels). Uses <details>, so it works
// with the keyboard for free.
export function panelSection(title, body, {open = true, actions = null, id = null} = {}) {
  const summary = el("summary", el("span.panel-title", title), actions ? el("span.panel-actions", actions) : null);
  const node = el("details.panel-section", {open, id}, summary, el("div.panel-body", body));
  if (actions) summary.querySelector(".panel-actions").addEventListener("click", (e) => e.stopPropagation());
  return node;
}

// Make `panel` resizable by a handle on one edge. side: "left"|"right" changes width,
// "top"|"bottom" height. The size persists in localStorage under `storageKey`.
// The handle is a focusable separator: arrows resize by 16 px, Home/End go to min/max.
export function resizer(panel, {side = "right", min = 160, max = 640, storageKey = null, onResize = null} = {}) {
  const horizontal = side === "left" || side === "right";
  const prop = horizontal ? "width" : "height";
  const handle = el("div.resizer", {role: "separator", tabindex: "0", "aria-orientation": horizontal ? "vertical" : "horizontal", "aria-label": "Resize panel", "aria-valuemin": String(min), "aria-valuemax": String(max), dataset: {side}});
  const apply = (px) => {
    const v = Math.round(Math.max(min, Math.min(max, px)));
    panel.style[prop] = `${v}px`;
    panel.style.flexBasis = `${v}px`;
    handle.setAttribute("aria-valuenow", String(v));
    onResize?.(v);
    return v;
  };
  const save = (v) => { if (storageKey) try { localStorage.setItem(storageKey, String(v)); } catch { /* private mode */ } };
  const saved = storageKey ? Number((() => { try { return localStorage.getItem(storageKey); } catch { return null; } })()) : 0;
  if (saved) apply(saved);
  handle.addEventListener("pointerdown", (e) => {
    if (e.button !== 0) return;
    e.preventDefault();
    handle.setPointerCapture(e.pointerId);
    const start = horizontal ? e.clientX : e.clientY;
    const startSize = panel.getBoundingClientRect()[prop];
    const sign = side === "right" || side === "bottom" ? 1 : -1;
    handle.classList.add("dragging");
    const move = (ev) => apply(startSize + sign * ((horizontal ? ev.clientX : ev.clientY) - start));
    const up = () => {
      handle.classList.remove("dragging");
      handle.removeEventListener("pointermove", move);
      handle.removeEventListener("pointerup", up);
      handle.removeEventListener("pointercancel", up);
      save(panel.getBoundingClientRect()[prop]);
    };
    handle.addEventListener("pointermove", move);
    handle.addEventListener("pointerup", up);
    handle.addEventListener("pointercancel", up);
  });
  handle.addEventListener("keydown", (e) => {
    const size = panel.getBoundingClientRect()[prop];
    const grow = side === "right" || side === "bottom" ? 1 : -1;
    let v = null;
    if (e.key === (horizontal ? "ArrowRight" : "ArrowDown")) v = size + 16 * grow;
    else if (e.key === (horizontal ? "ArrowLeft" : "ArrowUp")) v = size - 16 * grow;
    else if (e.key === "Home") v = min;
    else if (e.key === "End") v = max;
    if (v === null) return;
    e.preventDefault();
    save(apply(v));
  });
  handle.dataset.nativeKeys = "left right up down home end";
  return handle;
}

// A sidebar panel (left or right of a module's workspace) with a resizer on its inner edge.
export function sidebar(content, {side = "left", width = 260, min = 180, max = 520, storageKey = null, label = "Panel"} = {}) {
  const node = el("aside.side-panel", {"aria-label": label, dataset: {side}});
  node.style.width = `${width}px`;
  node.style.flexBasis = `${width}px`;
  const scroller = el("div.side-panel-scroll", content);
  const handle = resizer(node, {side: side === "left" ? "right" : "left", min, max, storageKey});
  if (side === "left") append(node, [scroller, handle]);
  else append(node, [handle, scroller]);
  node.scroller = scroller;
  return node;
}

// Two panes and a draggable divider. direction "row" (side by side) or "column" (stacked).
// `initial` is the first pane's share (0..1). The divider is keyboard-operable.
export function splitPane(first, second, {direction = "row", initial = 0.5, min = 0.1, storageKey = null, label = "Divider"} = {}) {
  const a = el("div.split-pane-part", first);
  const b = el("div.split-pane-part", second);
  const divider = el("div.split-divider", {role: "separator", tabindex: "0", "aria-label": label, "aria-orientation": direction === "row" ? "vertical" : "horizontal", "aria-valuemin": "0", "aria-valuemax": "100"});
  const node = el("div.split-pane", {dataset: {direction}}, a, divider, b);
  let share = initial;
  try { const s = storageKey && Number(localStorage.getItem(storageKey)); if (s > 0 && s < 1) share = s; } catch { /* ignore */ }
  const apply = (s) => {
    share = Math.max(min, Math.min(1 - min, s));
    a.style.flex = `${share} 1 0`;
    b.style.flex = `${1 - share} 1 0`;
    divider.setAttribute("aria-valuenow", String(Math.round(share * 100)));
  };
  const save = () => { try { if (storageKey) localStorage.setItem(storageKey, String(share)); } catch { /* ignore */ } };
  apply(share);
  divider.addEventListener("pointerdown", (e) => {
    if (e.button !== 0) return;
    e.preventDefault();
    divider.setPointerCapture(e.pointerId);
    const rect = node.getBoundingClientRect();
    const move = (ev) => apply(direction === "row" ? (ev.clientX - rect.left) / rect.width : (ev.clientY - rect.top) / rect.height);
    const up = () => { divider.removeEventListener("pointermove", move); divider.removeEventListener("pointerup", up); save(); };
    divider.addEventListener("pointermove", move);
    divider.addEventListener("pointerup", up);
  });
  divider.addEventListener("keydown", (e) => {
    const back = direction === "row" ? "ArrowLeft" : "ArrowUp";
    const fwd = direction === "row" ? "ArrowRight" : "ArrowDown";
    if (e.key === back) apply(share - 0.05);
    else if (e.key === fwd) apply(share + 0.05);
    else return;
    e.preventDefault();
    save();
  });
  divider.dataset.nativeKeys = "left right up down";
  node.setShare = apply;
  return node;
}

// ---- tables -----------------------------------------------------------------------------------

// columns: [{key, label, cls?, render?(row) → Node|string, align?}]. rows: array of objects.
export function table(columns, rows, {empty = "Nothing to show.", caption = null, dense = false, onRowClick = null} = {}) {
  const thead = el("thead", el("tr", columns.map((c) => el("th", {class: c.cls || null, scope: "col"}, c.label))));
  const tbody = el("tbody");
  const node = el("table.table", {class: dense ? "dense" : null}, caption ? el("caption", caption) : null, thead, tbody);
  node.setRows = (list) => {
    tbody.replaceChildren();
    if (!list.length) {
      tbody.append(el("tr.table-empty", el("td", {colspan: String(columns.length)}, empty)));
      return;
    }
    for (const row of list) {
      const tr = el("tr", columns.map((c) => {
        const v = c.render ? c.render(row) : row[c.key];
        return el("td", {class: [c.cls, c.align ? `align-${c.align}` : null].filter(Boolean).join(" ") || null}, v ?? "–");
      }));
      if (onRowClick) {
        tr.tabIndex = 0;
        tr.classList.add("clickable");
        tr.addEventListener("click", () => onRowClick(row));
        tr.addEventListener("keydown", (e) => { if (e.key === "Enter") onRowClick(row); });
      }
      tbody.append(tr);
    }
  };
  node.setRows(rows);
  return node;
}

// ---- tooltips ---------------------------------------------------------------------------------

// Any element with data-tip="text" (and optionally data-keys="G") gets a tooltip on hover and
// on keyboard focus, after a short delay. One tooltip element for the whole page.
export function setTip(node, text, keys = null) {
  if (!text) return node;
  node.dataset.tip = text;
  if (keys) node.dataset.keys = Array.isArray(keys) ? keys.join(" / ") : keys;
  if (!node.hasAttribute("aria-label") && !node.textContent.trim()) node.setAttribute("aria-label", text);
  return node;
}

export function installTooltips(root = document.body) {
  const tip = el("div.tooltip", {role: "tooltip", hidden: true});
  root.append(tip);
  let timer = 0;
  let current = null;
  const hide = () => { clearTimeout(timer); timer = 0; tip.hidden = true; current = null; };
  const show = (target) => {
    current = target;
    tip.replaceChildren(el("span", target.dataset.tip));
    if (target.dataset.keys) tip.append(...target.dataset.keys.split(" / ").map((k) => kbd(k)));
    tip.hidden = false;
    const r = target.getBoundingClientRect();
    const t = tip.getBoundingClientRect();
    let top = r.bottom + 6;
    if (top + t.height > innerHeight - 4) top = r.top - t.height - 6;
    let left = Math.min(Math.max(4, r.left + r.width / 2 - t.width / 2), innerWidth - t.width - 4);
    tip.style.top = `${Math.round(top)}px`;
    tip.style.left = `${Math.round(left)}px`;
  };
  const schedule = (target, delay) => {
    clearTimeout(timer);
    timer = setTimeout(() => { if (target.isConnected) show(target); }, delay);
  };
  const stops = [
    on(root, "pointerover", (e) => {
      const t = e.target.closest?.("[data-tip]");
      if (t === current) return;
      if (!t) return hide();
      schedule(t, 450);
    }),
    on(root, "pointerleave", hide),
    on(root, "focusin", (e) => {
      const t = e.target.closest?.("[data-tip]");
      if (t && e.target.matches(":focus-visible")) schedule(t, 600); else hide();
    }),
    on(root, "focusout", hide),
    on(root, "pointerdown", hide),
    on(root, "keydown", (e) => { if (e.key === "Escape" && !tip.hidden) hide(); }, true),
    on(window, "scroll", hide, true),
  ];
  return () => { stops.forEach((s) => s()); tip.remove(); };
}

// ---- context menu ------------------------------------------------------------------------------

// Opens a menu at a mouse event's position or below an anchor element. items:
// [{label, glyph?, keys?, run(), disabled?, danger?, checked?, dataset?, submenu?} | "-" (separator)].
// `submenu` may be an array of items or a function returning items (or a Promise of items).
// Arrow keys, Home/End, Enter/Space, Esc, and typing the first letter work. Returns a close fn.
let openMenu = null;
export function closeContextMenu() {
  openMenu?.close();
}
export function contextMenu(at, items, {label = "Menu", onClose = null} = {}) {
  openMenu?.close();
  const menu = el("div.context-menu", {role: "menu", "aria-label": label, tabindex: "-1"});
  const entries = [];
  let activeSub = null; // {menu, trigger, seq}
  let subSeq = 0;

  function closeSub(focusTrigger = false) {
    if (!activeSub) return;
    const prevTrigger = activeSub.trigger;
    activeSub.menu.remove();
    prevTrigger.setAttribute("aria-expanded", "false");
    activeSub = null;
    if (focusTrigger && prevTrigger.isConnected) prevTrigger.focus();
  }

  function positionSub(subMenu, trigger) {
    const tr = trigger.getBoundingClientRect();
    const sr = subMenu.getBoundingClientRect();
    let x = tr.right - 2;
    if (x + sr.width > innerWidth - 4) x = Math.max(4, tr.left - sr.width + 2);
    let y = tr.top - 4;
    if (y + sr.height > innerHeight - 4) y = Math.max(4, innerHeight - sr.height - 4);
    subMenu.style.left = `${Math.max(4, Math.round(x))}px`;
    subMenu.style.top = `${Math.max(4, Math.round(y))}px`;
  }

  function buildSubEntries(subMenu, subItems, trigger) {
    subMenu.replaceChildren();
    const subEntries = [];
    for (const item of subItems) {
      if (item === "-" || item?.separator) { subMenu.append(el("div.menu-separator", {role: "separator"})); continue; }
      const b = el("button", {type: "button", role: item.checked == null ? "menuitem" : "menuitemcheckbox", class: item.danger ? "danger" : null, disabled: !!item.disabled, tabindex: "-1", dataset: item.dataset || null});
      if (item.checked != null) b.setAttribute("aria-checked", String(!!item.checked));
      b.append(el("span.menu-icon", item.glyph ? icon(item.glyph) : item.checked ? icon("check") : null), el("span.menu-label", item.label), item.keys ? el("span.menu-keys", item.keys) : null);
      b.addEventListener("click", () => { close(); item.run?.(); });
      subEntries.push(b);
      subMenu.append(b);
    }
    subMenu._entries = subEntries;
    positionSub(subMenu, trigger);
    return subEntries;
  }

  function openSub(item, trigger, {focusFirst = false} = {}) {
    if (activeSub?.trigger === trigger) {
      if (focusFirst) {
        const first = (activeSub.menu._entries || []).find((b) => !b.disabled);
        first?.focus();
      }
      return;
    }
    closeSub(false);
    const seq = ++subSeq;
    const subMenu = el("div.context-menu.context-submenu", {role: "menu", "aria-label": item.label, tabindex: "-1"});
    trigger.setAttribute("aria-expanded", "true");
    document.body.append(subMenu);
    activeSub = {menu: subMenu, trigger, seq};
    subMenu.addEventListener("keydown", (e) => {
      const list = (subMenu._entries || []).filter((b) => !b.disabled);
      const i = list.indexOf(document.activeElement);
      const focusSub = (idx) => { if (list.length) list[(idx + list.length) % list.length].focus(); };
      if (e.key === "ArrowDown") focusSub(i + 1);
      else if (e.key === "ArrowUp") focusSub(i - 1);
      else if (e.key === "Home") focusSub(0);
      else if (e.key === "End") focusSub(-1);
      else if (e.key === "ArrowLeft" || e.key === "Escape") closeSub(true);
      else if (e.key === "Tab") close();
      else if (e.key.length === 1 && /\S/.test(e.key)) {
        const k = e.key.toLowerCase();
        const j = list.findIndex((b, n) => n > i && b.textContent.trim().toLowerCase().startsWith(k));
        const hit = j >= 0 ? j : list.findIndex((b) => b.textContent.trim().toLowerCase().startsWith(k));
        if (hit >= 0) focusSub(hit);
      } else return;
      e.preventDefault();
      e.stopPropagation();
    });

    const raw = typeof item.submenu === "function" ? item.submenu() : item.submenu;
    if (raw && typeof raw.then === "function") {
      buildSubEntries(subMenu, [{label: "Loading…", disabled: true}], trigger);
      raw.then((resolved) => {
        if (!menu.isConnected || activeSub?.seq !== seq) return;
        const list = buildSubEntries(subMenu, Array.isArray(resolved) ? resolved : [], trigger);
        if (focusFirst) list.find((b) => !b.disabled)?.focus();
      }).catch(() => {
        if (!menu.isConnected || activeSub?.seq !== seq) return;
        buildSubEntries(subMenu, [{label: "Unavailable", disabled: true}], trigger);
      });
    } else {
      const list = buildSubEntries(subMenu, Array.isArray(raw) ? raw : [], trigger);
      if (focusFirst) list.find((b) => !b.disabled)?.focus();
    }
  }

  for (const item of items) {
    if (item === "-" || item?.separator) { menu.append(el("div.menu-separator", {role: "separator"})); continue; }
    const hasSub = item.submenu != null;
    const cls = [item.danger ? "danger" : null, hasSub ? "has-submenu" : null].filter(Boolean).join(" ") || null;
    const b = el("button", {type: "button", role: item.checked == null ? "menuitem" : "menuitemcheckbox", class: cls, disabled: !!item.disabled, tabindex: "-1", dataset: item.dataset || null});
    if (item.checked != null) b.setAttribute("aria-checked", String(!!item.checked));
    if (hasSub) {
      b.setAttribute("aria-haspopup", "menu");
      b.setAttribute("aria-expanded", "false");
    }
    b.append(
      el("span.menu-icon", item.glyph ? icon(item.glyph) : item.checked ? icon("check") : null),
      el("span.menu-label", item.label),
      hasSub ? el("span.menu-chevron", icon("chevron")) : (item.keys ? el("span.menu-keys", item.keys) : null),
    );
    if (hasSub) {
      b._submenuItem = item;
      b.addEventListener("pointerenter", () => { if (!b.disabled) openSub(item, b, {focusFirst: false}); });
      b.addEventListener("click", (e) => { e.stopPropagation(); if (!b.disabled) openSub(item, b, {focusFirst: true}); });
    } else {
      b.addEventListener("pointerenter", () => closeSub(false));
      b.addEventListener("click", () => { close(); item.run?.(); });
    }
    entries.push(b);
    menu.append(b);
  }
  const previous = document.activeElement;
  document.body.append(menu);
  const r = menu.getBoundingClientRect();
  let x;
  let y;
  if (at instanceof Element) {
    const a = at.getBoundingClientRect();
    x = a.left;
    y = a.bottom + 2;
  } else {
    x = at.clientX;
    y = at.clientY;
  }
  if (x + r.width > innerWidth - 4) x = innerWidth - r.width - 4;
  if (y + r.height > innerHeight - 4) y = Math.max(4, y - r.height);
  menu.style.left = `${Math.max(4, Math.round(x))}px`;
  menu.style.top = `${Math.max(4, Math.round(y))}px`;
  const enabled = () => entries.filter((b) => !b.disabled);
  const focusAt = (i) => { const list = enabled(); if (list.length) list[(i + list.length) % list.length].focus(); };
  focusAt(0);
  menu.addEventListener("keydown", (e) => {
    const list = enabled();
    const i = list.indexOf(document.activeElement);
    const cur = list[i];
    if (e.key === "ArrowDown") { closeSub(false); focusAt(i + 1); }
    else if (e.key === "ArrowUp") { closeSub(false); focusAt(i - 1); }
    else if (e.key === "Home") { closeSub(false); focusAt(0); }
    else if (e.key === "End") { closeSub(false); focusAt(-1); }
    else if (e.key === "ArrowRight" && cur?._submenuItem) openSub(cur._submenuItem, cur, {focusFirst: true});
    else if (e.key === "Escape" || e.key === "Tab") close();
    else if (e.key.length === 1 && /\S/.test(e.key)) {
      const k = e.key.toLowerCase();
      const j = list.findIndex((b, n) => n > i && b.textContent.trim().toLowerCase().startsWith(k));
      const hit = j >= 0 ? j : list.findIndex((b) => b.textContent.trim().toLowerCase().startsWith(k));
      if (hit >= 0) { closeSub(false); focusAt(hit); }
    } else return;
    e.preventDefault();
    e.stopPropagation();
  });
  const outside = (e) => { if (!menu.contains(e.target) && !activeSub?.menu?.contains(e.target)) close(); };
  setTimeout(() => document.addEventListener("pointerdown", outside, true), 0);
  const stopBlur = on(window, "blur", () => close());
  function close() {
    if (!menu.isConnected) return;
    closeSub(false);
    document.removeEventListener("pointerdown", outside, true);
    stopBlur();
    menu.remove();
    if (openMenu?.menu === menu) openMenu = null;
    if (previous?.isConnected && menu.contains(document.activeElement) === false) previous.focus?.({preventScroll: true});
    onClose?.();
  }
  openMenu = {menu, close};
  return close;
}
