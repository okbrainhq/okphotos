// lib/keys.js - the keyboard manager: one registry of shortcuts in scopes.
//
// Scopes, highest priority first:
//   dialog:<n>   the top-most open dialog. While one is open nothing else fires.
//   module:<id>  the mounted module (Library, Develop, …); then the module's own onKey hook.
//   global       module switching, the cheat sheet, …
//
// Combos are written "G", "Shift+G", "Mod+Shift+C", "Mod+Alt+1", "?", "[", "Left", "Esc".
// `Mod` is Cmd on macOS and Ctrl elsewhere; on macOS a literal "Ctrl" is the Control key.
// Letters are matched by the physical key when a modifier is held (so Alt/Option combos and
// non-Latin layouts work) and by the typed character otherwise. Caps Lock never turns a letter
// into Shift+letter (Lightroom uses Caps Lock for auto-advance; its state is in `capsLock`).
// For punctuation the typed character is the key and Shift is implied: "?" is Shift+/ on a US
// layout. Keys never fire while the focus is in a text field unless a binding opts in with
// `allowInInput`, and keys a focused control uses natively (Space on a button, arrows on a
// slider) are left to it.
//
// The core is pure and runs under Node (tests/ui); `attach()` wires it to a window.

const NAMED = {
  ArrowLeft: "left", ArrowRight: "right", ArrowUp: "up", ArrowDown: "down", Escape: "esc", Esc: "esc",
  Enter: "enter", Tab: "tab", Backspace: "backspace", Delete: "delete", Home: "home", End: "end",
  PageUp: "pageup", PageDown: "pagedown", " ": "space", Spacebar: "space", Insert: "insert",
};
const MODIFIER_KEYS = new Set(["Control", "Meta", "Alt", "Shift", "CapsLock", "OS", "AltGraph", "Fn", "Hyper", "Super", "NumLock", "ScrollLock"]);
const ALIASES = {
  cmd: "mod", command: "mod", meta: "mod", super: "mod", control: "ctrl", option: "alt", opt: "alt",
  escape: "esc", return: "enter", arrowleft: "left", arrowright: "right", arrowup: "up", arrowdown: "down",
  spacebar: "space", del: "delete", "+": "plus",
};
const MOD_ORDER = ["mod", "ctrl", "alt", "shift"];

export function detectMac(nav = globalThis.navigator) {
  const p = nav?.userAgentData?.platform || nav?.platform || nav?.userAgent || "";
  return /mac|iphone|ipad|ipod/i.test(p);
}

// "Mod+Shift+C" → "mod+shift+c" (canonical). On non-Mac "ctrl" and "mod" are the same key.
export function parseCombo(spec, isMac) {
  const raw = String(spec).trim();
  if (!raw) throw new Error("empty key combo");
  // A lone "+" or a combo ending in "++" names the plus key.
  const parts = raw === "+" ? ["+"] : raw.endsWith("++") ? [...raw.slice(0, -2).split("+"), "+"] : raw.split("+");
  const mods = new Set();
  let key = null;
  for (let i = 0; i < parts.length; i++) {
    const p = parts[i] === "+" ? "+" : parts[i].trim();
    if (!p) throw new Error(`bad key combo: ${spec}`);
    const lower = p.toLowerCase();
    const name = ALIASES[lower] || lower;
    if (MOD_ORDER.includes(name) && i < parts.length - 1) {
      mods.add(name === "ctrl" && !isMac ? "mod" : name);
      continue;
    }
    if (key !== null) throw new Error(`bad key combo: ${spec}`);
    key = name;
  }
  if (key === null) throw new Error(`bad key combo: ${spec}`);
  if (isSymbol(key)) mods.delete("shift"); // Shift is implied by the character
  return [...MOD_ORDER.filter((m) => mods.has(m)), key].join("+");
}

function isSymbol(key) {
  return key.length === 1 && !/[a-z0-9]/.test(key);
}

// A KeyboardEvent (or a plain object with the same members) → canonical combo, or null for a
// modifier-only press.
export function comboFromEvent(e, isMac) {
  if (!e || MODIFIER_KEYS.has(e.key) || e.isComposing || e.key === "Process" || e.key === "Dead") return null;
  const code = e.code || "";
  const modHeld = isMac ? e.metaKey : e.ctrlKey;
  const ctrlHeld = isMac && e.ctrlKey;
  let key;
  const keyLetter = typeof e.key === "string" && e.key.length === 1 && /[a-z]/i.test(e.key);
  if (/^Key[A-Z]$/.test(code) && (modHeld || ctrlHeld || e.altKey || !keyLetter)) {
    key = code.slice(3).toLowerCase();
  } else if (keyLetter) {
    key = e.key.toLowerCase();
  } else if (/^Digit\d$/.test(code)) {
    key = code.slice(5);
  } else if (/^Numpad\d$/.test(code) && /^\d$/.test(e.key)) {
    key = e.key;
  } else if (NAMED[e.key]) {
    key = NAMED[e.key];
  } else if (/^F\d{1,2}$/.test(e.key)) {
    key = e.key.toLowerCase();
  } else if (typeof e.key === "string" && e.key.length === 1) {
    key = e.key === "+" ? "plus" : e.key;
  } else {
    return null;
  }
  const mods = [];
  if (modHeld) mods.push("mod");
  if (ctrlHeld) mods.push("ctrl");
  if (e.altKey) mods.push("alt");
  if (e.shiftKey && !isSymbol(key)) mods.push("shift");
  return [...mods, key].join("+");
}

const MAC_GLYPHS = {mod: "⌘", ctrl: "⌃", alt: "⌥", shift: "⇧"};
const KEY_LABELS = {
  left: "←", right: "→", up: "↑", down: "↓", esc: "Esc", enter: "Enter", tab: "Tab", space: "Space",
  backspace: "Backspace", delete: "Delete", home: "Home", end: "End", pageup: "PgUp", pagedown: "PgDn", plus: "+",
};

// Canonical combo → the label people read: "⌘⇧C" on macOS, "Ctrl+Shift+C" elsewhere.
export function formatCombo(combo, isMac) {
  const parts = combo.split("+");
  const key = parts.pop();
  const keyLabel = KEY_LABELS[key] || (/^f\d+$/.test(key) ? key.toUpperCase() : key.length === 1 ? key.toUpperCase() : key);
  if (isMac) return parts.map((m) => MAC_GLYPHS[m]).join("") + keyLabel;
  return [...parts.map((m) => ({mod: "Ctrl", alt: "Alt", shift: "Shift", ctrl: "Ctrl"})[m]), keyLabel].join("+");
}

const TEXT_INPUTS = new Set(["text", "search", "email", "url", "tel", "password", "number", "date", "datetime-local", "month", "time", "week", ""]);
const TEXT_ROLES = new Set(["textbox", "searchbox", "combobox", "spinbutton"]);

// Is the focus somewhere text is typed?
export function isTyping(target) {
  if (!target || typeof target !== "object") return false;
  if (typeof target.isContentEditable === "boolean") {
    if (target.isContentEditable) return true;
  } else if (target.parentElement?.isContentEditable) {
    return true;
  }
  const tag = (target.tagName || "").toUpperCase();
  if (tag === "TEXTAREA" || tag === "SELECT") return true;
  if (tag === "INPUT") return TEXT_INPUTS.has(String(target.type || "").toLowerCase());
  const role = String(target.getAttribute?.("role") || "").toLowerCase();
  if (TEXT_ROLES.has(role)) return true;
  return false;
}

// Keys a focused control handles itself.
export function nativeKey(target, combo) {
  if (!target || typeof target !== "object") return false;
  const tag = (target.tagName || "").toUpperCase();
  const type = String(target.type || "").toLowerCase();
  const role = target.getAttribute?.("role") || "";
  const arrows = ["left", "right", "up", "down", "home", "end", "pageup", "pagedown"];
  if (tag === "INPUT" && type === "range") return arrows.includes(combo);
  if (role === "slider" || role === "tab" || role === "menuitem" || role === "option" || role === "treeitem" || role === "separator") {
    if (arrows.includes(combo) || combo === "enter" || combo === "space") return true;
  }
  if ((tag === "BUTTON" || tag === "SUMMARY" || (tag === "A" && target.href) || (tag === "INPUT" && ["checkbox", "radio", "button", "submit", "reset", "file", "color"].includes(type)))
    && (combo === "enter" || combo === "space")) return true;
  if (tag === "INPUT" && type === "radio" && arrows.includes(combo)) return true;
  // An element (or an ancestor) may claim more keys: data-native-keys="left right space".
  const claim = target.closest?.("[data-native-keys]")?.dataset?.nativeKeys;
  return !!claim && claim.split(/\s+/).includes(combo);
}

let nextBindingId = 1;

export function createKeyboard({isMac = detectMac(), onReserved = null} = {}) {
  const bindings = []; // {id, scope, combos[], label, group, run, allowInInput, repeat, when, reserved, owner, order}
  const dialogScopes = []; // stack of dialog scope names
  let moduleId = null;
  let moduleHandler = null; // (event, combo) => boolean
  const state = {capsLock: false};

  function norm(keys) {
    return (Array.isArray(keys) ? keys : [keys]).map((k) => parseCombo(k, isMac));
  }

  function register({scope = "global", keys, label, group = null, run, allowInInput = false, repeat = true, when = null, hidden = false}) {
    if (typeof run !== "function") throw new Error("register: run must be a function");
    if (!label) throw new Error("register: label is required (it goes into the cheat sheet)");
    const combos = norm(keys);
    for (const b of bindings) {
      if (b.scope !== scope || b.reserved) continue;
      const clash = b.combos.find((c) => combos.includes(c));
      if (clash) throw new Error(`key ${formatCombo(clash, isMac)} is already bound in ${scope} (${b.label})`);
    }
    const binding = {id: nextBindingId++, scope, combos, label, group, run, allowInInput, repeat, when, hidden, reserved: false, owner: null};
    bindings.push(binding);
    return () => {
      const i = bindings.indexOf(binding);
      if (i >= 0) bindings.splice(i, 1);
    };
  }

  // Claim keys for a module that does not implement them yet. They show in the cheat sheet as
  // reserved; a later register() in the same scope takes precedence while it is registered.
  function reserve(scope, keys, label, {group = null, owner = null} = {}) {
    const binding = {id: nextBindingId++, scope, combos: norm(keys), label, group, run: null, allowInInput: false, repeat: true, when: null, hidden: false, reserved: true, owner};
    bindings.push(binding);
    return () => {
      const i = bindings.indexOf(binding);
      if (i >= 0) bindings.splice(i, 1);
    };
  }

  function setModule(id, handler = null) {
    moduleId = id;
    moduleHandler = handler;
  }

  let dialogSeq = 0;
  function pushDialog() {
    const scope = `dialog:${++dialogSeq}`;
    dialogScopes.push(scope);
    return {
      scope,
      register: (spec) => register({...spec, scope, allowInInput: spec.allowInInput ?? true}),
      pop() {
        const i = dialogScopes.indexOf(scope);
        if (i >= 0) dialogScopes.splice(i, 1);
        for (let j = bindings.length - 1; j >= 0; j--) if (bindings[j].scope === scope) bindings.splice(j, 1);
      },
    };
  }

  function find(scope, combo) {
    // Real bindings first, then reservations.
    let reserved = null;
    for (const b of bindings) {
      if (b.scope !== scope || !b.combos.includes(combo)) continue;
      if (b.when && !b.when()) continue;
      if (!b.reserved) return b;
      reserved ||= b;
    }
    return reserved;
  }

  // Returns true when the event was handled (the caller then calls preventDefault).
  function handle(e) {
    if (typeof e.getModifierState === "function") state.capsLock = e.getModifierState("CapsLock");
    const combo = comboFromEvent(e, isMac);
    if (!combo) return false;
    const active = typeof document !== "undefined" ? document.activeElement : null;
    const typing = isTyping(e.target) || isTyping(active);
    const nativeDialog = !dialogScopes.length && typeof document !== "undefined"
      && !!document.querySelector?.("dialog[open], [role='dialog']:not([hidden]), [aria-modal='true']:not([hidden])");
    if (nativeDialog) return false;
    const scopes = dialogScopes.length ? [dialogScopes[dialogScopes.length - 1]] : [moduleId && `module:${moduleId}`, "global"].filter(Boolean);
    for (const scope of scopes) {
      if (scope === "global" && moduleHandler && !dialogScopes.length && !typing) {
        // The mounted module's own hook runs after its registered keys, before global ones.
        try {
          if (moduleHandler(e, combo) === true) return true;
        } catch (err) { console.error("module onKey failed", err); }
      }
      const b = find(scope, combo);
      if (!b) continue;
      if (typing && !b.allowInInput) return false;
      if (!typing && nativeKey(e.target, combo)) return false;
      if (b.reserved) {
        onReserved?.(b, combo);
        return true;
      }
      if (e.repeat && !b.repeat) return true;
      const result = b.run(e, combo);
      if (result === false) continue;
      return true;
    }
    return false;
  }

  // Everything the cheat sheet shows, in registration order.
  function list() {
    return bindings.filter((b) => !b.hidden).map((b) => ({
      scope: b.scope, combos: b.combos, keys: b.combos.map((c) => formatCombo(c, isMac)), label: b.label,
      group: b.group, reserved: b.reserved, owner: b.owner,
      // A reservation is shadowed when a real binding in the same scope has the same combo.
      shadowed: b.reserved && bindings.some((o) => !o.reserved && o.scope === b.scope && o.combos.some((c) => b.combos.includes(c))),
    }));
  }

  function attach(target = globalThis.window) {
    const onKeyDown = (e) => {
      if (e.defaultPrevented) return;
      if (handle(e)) {
        e.preventDefault();
        e.stopPropagation();
      }
    };
    target.addEventListener("keydown", onKeyDown);
    return () => target.removeEventListener("keydown", onKeyDown);
  }

  return {
    isMac, state, register, reserve, setModule, pushDialog, handle, list, attach,
    format: (combo) => formatCombo(parseCombo(combo, isMac), isMac),
    parse: (combo) => parseCombo(combo, isMac),
    get module() { return moduleId; },
    get dialogOpen() { return dialogScopes.length > 0; },
  };
}
