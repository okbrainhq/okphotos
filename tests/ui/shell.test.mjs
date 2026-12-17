// tests/ui/shell.test.mjs - the pure logic of the shell under Node: keyboard registry, combo
// parsing and matching, store, formatting, hash routing, the api.js query builder, and the
// module registry and key reservations. Run: node --test tests/ui/
import {test} from "node:test";
import assert from "node:assert/strict";
import {readFileSync, existsSync} from "node:fs";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC = join(here, "..", "..", "internal", "server", "static");
const {createKeyboard, parseCombo, comboFromEvent, formatCombo, isTyping} = await import(join(STATIC, "lib", "keys.js"));
const {createStore, createEmitter} = await import(join(STATIC, "lib", "store.js"));
const fmt = await import(join(STATIC, "lib", "format.js"));
const {parseHash, formatHash} = await import(join(STATIC, "shell.js"));
const {query, put, get, setBackend, consumeRootsCap, clearRootsCap, ROOTS_CAP_HEADER} = await import(join(STATIC, "api.js"));
const {MODULES} = await import(join(STATIC, "modules", "index.js"));
const {RESERVED} = await import(join(STATIC, "keymap.js"));

// A KeyboardEvent-shaped object.
const key = (k, {code = null, ctrl = false, meta = false, alt = false, shift = false, target = null, repeat = false, caps = false} = {}) => ({
  key: k, code: code ?? (/^[a-z]$/i.test(k) ? `Key${k.toUpperCase()}` : /^\d$/.test(k) ? `Digit${k}` : k),
  ctrlKey: ctrl, metaKey: meta, altKey: alt, shiftKey: shift, repeat, target, isComposing: false,
  getModifierState: (m) => (m === "CapsLock" ? caps : false),
});
const input = (type = "text") => ({tagName: "INPUT", type, getAttribute: () => null, closest: () => null});
const button = () => ({tagName: "BUTTON", type: "button", getAttribute: () => null, closest: () => null});

test("parseCombo canonicalises modifiers, aliases and symbols", () => {
  assert.equal(parseCombo("Mod+Shift+C", false), "mod+shift+c");
  assert.equal(parseCombo("shift+mod+c", false), "mod+shift+c");
  assert.equal(parseCombo("Ctrl+Z", false), "mod+z"); // Ctrl is Mod off macOS
  assert.equal(parseCombo("Ctrl+Z", true), "ctrl+z"); // and the Control key on macOS
  assert.equal(parseCombo("Cmd+Alt+1", true), "mod+alt+1");
  assert.equal(parseCombo("?", false), "?");
  assert.equal(parseCombo("Shift+?", false), "?"); // Shift is implied by symbols
  assert.equal(parseCombo("\\", false), "\\");
  assert.equal(parseCombo("ArrowLeft", false), "left");
  assert.equal(parseCombo("Escape", false), "esc");
  assert.equal(parseCombo("Mod++", false), "mod+plus");
  assert.throws(() => parseCombo("", false));
  assert.throws(() => parseCombo("G+Shift", false));
});

test("comboFromEvent: letters, digits, symbols, Caps Lock, macOS and Linux", () => {
  assert.equal(comboFromEvent(key("g"), false), "g");
  assert.equal(comboFromEvent(key("G", {shift: true}), false), "shift+g");
  assert.equal(comboFromEvent(key("P", {caps: true}), false), "p", "Caps Lock is not Shift");
  assert.equal(comboFromEvent(key("?", {code: "Slash", shift: true}), false), "?");
  assert.equal(comboFromEvent(key("]", {code: "BracketRight"}), false), "]");
  assert.equal(comboFromEvent(key("!", {code: "Digit1", shift: true}), false), "shift+1");
  assert.equal(comboFromEvent(key("z", {ctrl: true}), false), "mod+z");
  assert.equal(comboFromEvent(key("z", {meta: true}), true), "mod+z");
  assert.equal(comboFromEvent(key("z", {ctrl: true}), true), "ctrl+z");
  assert.equal(comboFromEvent(key("z", {meta: true}), false), "z", "Meta is not Mod on Linux");
  assert.equal(comboFromEvent(key("¡", {code: "Digit1", alt: true, meta: true}), true), "mod+alt+1", "Option changes the character on macOS");
  assert.equal(comboFromEvent(key("ç", {code: "KeyC", alt: true}), true), "alt+c");
  assert.equal(comboFromEvent(key("с", {code: "KeyC"}), false), "c", "non-Latin layout uses the physical key");
  assert.equal(comboFromEvent(key("ArrowLeft"), false), "left");
  assert.equal(comboFromEvent(key("Shift", {shift: true}), false), null);
  assert.equal(comboFromEvent(key("1", {code: "Numpad1"}), false), "1");
});

test("formatCombo shows ⌘ glyphs on macOS and words elsewhere", () => {
  assert.equal(formatCombo("mod+shift+c", true), "⌘⇧C");
  assert.equal(formatCombo("mod+shift+c", false), "Ctrl+Shift+C");
  assert.equal(formatCombo("left", false), "←");
  assert.equal(formatCombo("?", false), "?");
});

test("isTyping covers text fields but not buttons, checkboxes or sliders", () => {
  assert.ok(isTyping(input()));
  assert.ok(isTyping(input("search")));
  assert.ok(isTyping({tagName: "TEXTAREA"}));
  assert.ok(isTyping({tagName: "DIV", isContentEditable: true}));
  assert.ok(!isTyping(input("checkbox")));
  assert.ok(!isTyping(input("range")));
  assert.ok(!isTyping(button()));
  assert.ok(!isTyping(null));
});

test("scopes: dialog > module > module onKey > global", () => {
  const kb = createKeyboard({isMac: false});
  const log = [];
  kb.register({keys: "G", label: "global g", run: () => log.push("global g")});
  kb.register({keys: "X", label: "global x", run: () => log.push("global x")});
  kb.register({scope: "module:library", keys: "G", label: "library g", run: () => log.push("library g")});
  kb.handle(key("g"));
  assert.deepEqual(log, ["global g"], "no module mounted: global");
  kb.setModule("library", (e, combo) => { if (combo === "x") { log.push("onKey x"); return true; } return false; });
  kb.handle(key("g"));
  kb.handle(key("x"));
  assert.deepEqual(log.slice(1), ["library g", "onKey x"]);
  const d = kb.pushDialog();
  d.register({keys: "Mod+Enter", label: "OK", run: () => log.push("dialog ok")});
  assert.equal(kb.handle(key("g")), false, "nothing reaches the module behind a dialog");
  kb.handle(key("Enter", {ctrl: true}));
  assert.equal(log.at(-1), "dialog ok");
  d.pop();
  kb.handle(key("g"));
  assert.equal(log.at(-1), "library g");
  assert.ok(!kb.list().some((b) => b.scope.startsWith("dialog:")), "dialog bindings are removed with the dialog");
});

test("keys do not fire while typing unless allowed; native control keys are left alone", () => {
  const kb = createKeyboard({isMac: false});
  let n = 0;
  let esc = 0;
  kb.register({keys: "D", label: "develop", run: () => n++});
  kb.register({keys: "Esc", label: "close", allowInInput: true, run: () => esc++});
  kb.register({keys: "Space", label: "play", run: () => n++});
  assert.equal(kb.handle(key("d", {target: input()})), false);
  assert.equal(n, 0);
  assert.equal(kb.handle(key("Escape", {target: input()})), true);
  assert.equal(esc, 1);
  assert.equal(kb.handle(key(" ", {code: "Space", target: button()})), false, "Space on a button is the button's");
  assert.equal(kb.handle(key(" ", {code: "Space"})), true);
  assert.equal(kb.handle(key("d", {target: input("checkbox")})), true);
});

test("conflicts are refused in one scope; reservations are replaced and come back", () => {
  const kb = createKeyboard({isMac: false});
  const reserved = [];
  const kb2 = createKeyboard({isMac: false, onReserved: (b) => reserved.push(b.label)});
  kb.register({keys: "G", label: "a", run: () => {}});
  assert.throws(() => kb.register({keys: ["Shift+G", "G"], label: "b", run: () => {}}), /already bound/);
  kb.register({scope: "module:x", keys: "G", label: "module g", run: () => {}}); // shadowing another scope is fine

  kb2.reserve("module:library", "P", "Flag as pick", {owner: "D2"});
  kb2.setModule("library");
  assert.equal(kb2.handle(key("p")), true);
  assert.deepEqual(reserved, ["Flag as pick"]);
  let picked = 0;
  const off = kb2.register({scope: "module:library", keys: "P", label: "Flag as pick", run: () => picked++});
  kb2.handle(key("p"));
  assert.equal(picked, 1);
  assert.equal(reserved.length, 1);
  assert.ok(kb2.list().find((b) => b.reserved && b.label === "Flag as pick").shadowed);
  off();
  kb2.handle(key("p"));
  assert.equal(reserved.length, 2, "the reservation is back after unregister");
});

test("run() returning false passes the key on; repeat:false swallows auto-repeat", () => {
  const kb = createKeyboard({isMac: false});
  const log = [];
  kb.setModule("m");
  kb.register({scope: "module:m", keys: "Left", label: "m", run: () => { log.push("m"); return false; }});
  kb.register({keys: "Left", label: "g", repeat: false, run: () => log.push("g")});
  kb.handle(key("ArrowLeft"));
  kb.handle(key("ArrowLeft", {repeat: true}));
  assert.deepEqual(log, ["m", "g", "m"]);
});

test("every Lightroom key of PLAN 9 is reserved for its module and parses", () => {
  const kb = createKeyboard({isMac: false});
  for (const [id, spec] of Object.entries(RESERVED)) {
    for (const [keys, label, group] of spec.keys) kb.reserve(`module:${id}`, keys, label, {group, owner: spec.owner});
  }
  const combos = (scope) => new Set(kb.list().filter((b) => b.scope === scope).flatMap((b) => b.combos));
  const lib = combos("module:library");
  for (const k of ["g", "e", "c", "n", "p", "x", "u", "0", "1", "2", "3", "4", "5", "[", "]", "6", "7", "8", "9", "\\", "mod+l", "mod+f", "mod+z", "left", "right", "up", "down"]) assert.ok(lib.has(k), `library lacks ${k}`);
  const dev = combos("module:develop");
  for (const k of ["\\", "r", "w", "j", "mod+shift+c", "mod+shift+v", "mod+z"]) assert.ok(dev.has(k), `develop lacks ${k}`);
});

test("module registry: six modules, each with a file", () => {
  assert.deepEqual(MODULES.map((m) => m.id), ["library", "develop", "import", "storage", "backup", "settings"]);
  for (const m of MODULES) {
    assert.ok(existsSync(join(STATIC, "modules", `${m.id}.js`)), `modules/${m.id}.js missing`);
    assert.ok(m.title && m.glyph && m.owner && typeof m.load === "function");
  }
});

test("store: set, update, subscribe, select", () => {
  const s = createStore({a: 1, b: {x: 1}});
  const seen = [];
  const selected = [];
  const off = s.subscribe((st, prev) => seen.push([prev.a, st.a]));
  s.select((st) => st.b, (b) => selected.push(b.x));
  s.set({a: 2});
  s.set({a: 2}); // no change, no notification
  s.update((st) => ({a: st.a + 1}));
  s.set({b: {x: 2}});
  off();
  s.set({a: 10});
  assert.deepEqual(seen, [[1, 2], [2, 3], [3, 3]]);
  assert.deepEqual(selected, [2]);
  assert.ok(Object.isFrozen(s.get()));
  const em = createEmitter();
  const got = [];
  const stop = em.on("job", (p) => got.push(p));
  em.on("*", (t) => got.push(`*${t}`));
  em.emit("job", 1);
  stop();
  em.emit("job", 2);
  assert.deepEqual(got, [1, "*job", "*job"]);
});

test("format helpers", () => {
  assert.equal(fmt.bytes(999), "999 B");
  assert.equal(fmt.bytes(85012480), "85.0 MB");
  assert.equal(fmt.bytes(2100000000000), "2.10 TB");
  assert.equal(fmt.count(33634), "33,634");
  assert.equal(fmt.plural(1, "photo"), "1 photo");
  assert.equal(fmt.plural(2, "photo"), "2 photos");
  assert.equal(fmt.jobTitle({kind: "storage_apply"}), "Apply storage plan");
  assert.equal(fmt.jobProgressText({progress: {done: 120, total: 850, unit: "files", message: "LQ2_00001.DNG"}}), "120 / 850 files · LQ2_00001.DNG");
  assert.equal(fmt.ago("2026-12-10T07:40:00Z", Date.parse("2026-12-10T07:40:10Z")), "just now");
  assert.equal(fmt.ago("2026-12-10T07:30:00Z", Date.parse("2026-12-10T07:40:00Z")), "10 min ago");
});

test("hash routing", () => {
  assert.deepEqual({...parseHash("#library/loupe?id=4211"), params: undefined}, {module: "library", path: "loupe", params: undefined});
  assert.equal(parseHash("#library/loupe?id=4211").params.get("id"), "4211");
  assert.equal(parseHash("").module, "");
  assert.equal(parseHash("#/settings/activity").path, "activity");
  assert.equal(formatHash({module: "develop", params: {id: 3}}), "#develop?id=3");
  assert.equal(formatHash({module: "settings", path: "kit"}), "#settings/kit");
});

test("api.query builds filter query strings with list escapes", () => {
  assert.equal(query({folder: 3, flag: ["pick", "none"], q: "", rating: null}), "?folder=3&flag=pick%2Cnone");
  assert.equal(query({camera: ["A,B", "C\\D"]}), "?camera=A%5C%2CB%2CC%5C%5CD");
  assert.equal(query({recursive: true}), "?recursive=1");
  assert.equal(query({}), "");
});

test("api.js roots capability fragment is stripped immediately and scoped to PUT /api/storage/roots", async () => {
  const tok = "a".repeat(64);
  const replaced = [];
  const hist = {replaceState: (_s, _t, url) => replaced.push(url)};
  // Normal hash routes are untouched.
  assert.equal(consumeRootsCap({hash: "#settings/activity", pathname: "/", search: ""}, hist), false);
  assert.equal(replaced.length, 0);
  // Malformed capability fragments are ignored.
  assert.equal(consumeRootsCap({hash: "#okphotos-cap=not-hex", pathname: "/", search: ""}, hist), false);
  assert.equal(replaced.length, 0);
  // Valid 64-hex capability is captured and stripped immediately.
  assert.equal(consumeRootsCap({hash: `#okphotos-cap=${tok}`, pathname: "/", search: "?mock=0"}, hist), true);
  assert.deepEqual(replaced, ["/?mock=0"]);
  const seen = [];
  const prevFetch = globalThis.fetch;
  globalThis.fetch = async (url, init) => {
    seen.push({url, method: init.method, mode: init.mode, redirect: init.redirect, headers: {...init.headers}});
    return {ok: true, status: 200, json: async () => ({ok: true})};
  };
  setBackend({mode: "real", fetch: (...args) => globalThis.fetch(...args), EventSource: globalThis.EventSource, imageURL: (p) => p});
  try {
    // Not sent on GET or other endpoints, or off-origin URLs, or PUT without {rootsCap: true}.
    await get("/api/storage/roots");
    await put("/api/settings", {}, {rootsCap: true});
    await put("https://example.org/api/storage/roots", {}, {rootsCap: true});
    await put("/api/storage/roots", {});
    // Sent ONLY on same-origin PUT /api/storage/roots with {rootsCap: true}, with same-origin mode and redirect error.
    await put("/api/storage/roots", {working: "/a"}, {rootsCap: true});
    assert.equal(seen[0].headers[ROOTS_CAP_HEADER], undefined);
    assert.equal(seen[1].headers[ROOTS_CAP_HEADER], undefined);
    assert.equal(seen[2].headers[ROOTS_CAP_HEADER], undefined);
    assert.equal(seen[3].headers[ROOTS_CAP_HEADER], undefined);
    assert.equal(seen[4].headers[ROOTS_CAP_HEADER], tok);
    assert.equal(seen[4].mode, "same-origin");
    assert.equal(seen[4].redirect, "error");
  } finally {
    clearRootsCap();
    globalThis.fetch = prevFetch;
  }
});

test("index.html stays CSP-clean and keeps the WP-00 hooks", () => {
  const page = readFileSync(join(STATIC, "index.html"), "utf8");
  assert.ok(!/<script(\s[^>]*)?>\s*[^<\s]/i.test(page), "inline script");
  assert.ok(!/<style|\sstyle=|\son[a-z]+=/i.test(page), "inline style or handler");
  for (const want of ['href="./static/theme.css"', 'type="module" src="./static/app.js"', 'id="chart"']) assert.ok(page.includes(want), want);
  // No module file uses eval-like APIs or inline styles through innerHTML.
  for (const f of ["app.js", "api.js", "shell.js", "keymap.js", "lib/dom.js", "lib/components.js", "lib/dialog.js", "lib/toast.js", "lib/keys.js", "lib/events.js"]) {
    const src = readFileSync(join(STATIC, f), "utf8");
    assert.ok(!/\beval\(|new Function\(|setTimeout\(\s*["'`]|innerHTML\s*=|setAttribute\(\s*["']style/.test(src), `${f} uses a CSP-unsafe construct`);
  }
});
