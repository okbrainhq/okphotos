// tests/ui/lib/cdp.mjs - a minimal Chrome DevTools Protocol driver for headless Chromium, with
// no dependencies (Node's built-in WebSocket and child_process). Enough for the smoke pass:
// open a page, evaluate, wait for conditions, press keys, click, screenshot, and collect console
// errors, exceptions and CSP violations.
import {spawn} from "node:child_process";
import {mkdtempSync, rmSync, existsSync, writeFileSync, readdirSync} from "node:fs";
import {tmpdir, homedir} from "node:os";
import {join} from "node:path";

export function findChromium() {
  const candidates = [
    process.env.CHROME,
    ...(() => {
      // Playwright's headless shell, if a Playwright browser was ever installed on this machine.
      const base = join(homedir(), ".cache", "ms-playwright");
      const out = [];
      try {
        for (const d of readdirSync(base)) {
          if (d.startsWith("chromium_headless_shell-")) out.push(join(base, d, "chrome-headless-shell-linux64", "chrome-headless-shell"), join(base, d, "chrome-headless-shell-mac-arm64", "chrome-headless-shell"), join(base, d, "chrome-headless-shell-mac-x64", "chrome-headless-shell"));
          if (d.startsWith("chromium-")) out.push(join(base, d, "chrome-linux", "chrome"));
        }
      } catch { /* none */ }
      return out;
    })(),
    "/usr/bin/chromium", "/usr/bin/chromium-browser", "/usr/bin/google-chrome", "/usr/bin/google-chrome-stable",
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome", "/Applications/Chromium.app/Contents/MacOS/Chromium",
  ].filter(Boolean);
  return candidates.find((p) => existsSync(p)) || null;
}

export async function launch(executable, {width = 1440, height = 900} = {}) {
  const profile = mkdtempSync(join(tmpdir(), "okphotos-ui-chrome-"));
  const proc = spawn(executable, [
    "--headless", "--no-sandbox", "--disable-gpu", "--no-first-run", "--no-default-browser-check",
    "--disable-extensions", "--disable-background-networking", "--disable-sync", "--mute-audio",
    `--window-size=${width},${height}`, "--remote-debugging-port=0", `--user-data-dir=${profile}`, "about:blank",
  ], {stdio: ["ignore", "ignore", "pipe"]});
  const wsUrl = await new Promise((resolve, reject) => {
    let buf = "";
    const t = setTimeout(() => reject(new Error(`Chromium did not start: ${buf.slice(-500)}`)), 15000);
    proc.stderr.on("data", (d) => {
      buf += d;
      const m = /DevTools listening on (ws:\/\/\S+)/.exec(buf);
      if (m) { clearTimeout(t); resolve(m[1]); }
    });
    proc.on("exit", (code) => { clearTimeout(t); reject(new Error(`Chromium exited (${code}): ${buf.slice(-500)}`)); });
  });
  const ws = new WebSocket(wsUrl);
  await new Promise((resolve, reject) => { ws.onopen = resolve; ws.onerror = () => reject(new Error("CDP connect failed")); });
  let nextId = 1;
  const pending = new Map();
  const listeners = new Set();
  ws.onmessage = (ev) => {
    const msg = JSON.parse(ev.data);
    if (msg.id && pending.has(msg.id)) {
      const {resolve, reject} = pending.get(msg.id);
      pending.delete(msg.id);
      if (msg.error) reject(new Error(`${msg.error.message} ${msg.error.data || ""}`)); else resolve(msg.result);
    } else if (msg.method) {
      for (const fn of listeners) fn(msg);
    }
  };
  const send = (method, params = {}, sessionId = undefined) => new Promise((resolve, reject) => {
    const id = nextId++;
    pending.set(id, {resolve, reject});
    ws.send(JSON.stringify({id, method, params, sessionId}));
  });

  // Every page gets a browser context of its own (like an incognito window): its own
  // localStorage, sessionStorage, cookies and cache. A pass on the mock and a pass on the daemon
  // are served from the same origin, so with one shared profile the daemon page would read what
  // the mock page saved (Import's session, Export's job list, Develop's clipboard). Pass
  // {shared: true} for a page that must see the default context's storage.
  const contexts = [];
  async function newPage({shared = false} = {}) {
    let browserContextId;
    if (!shared) {
      ({browserContextId} = await send("Target.createBrowserContext", {disposeOnDetach: false}));
      contexts.push(browserContextId);
    }
    const {targetId} = await send("Target.createTarget", {url: "about:blank", ...(browserContextId ? {browserContextId} : {})});
    const {sessionId} = await send("Target.attachToTarget", {targetId, flatten: true});
    const s = (method, params) => send(method, params, sessionId);
    const problems = []; // {kind, text}
    const network = [];  // failed resource loads (expected for 501 endpoints)
    listeners.add((msg) => {
      if (msg.sessionId !== sessionId) return;
      if (msg.method === "Runtime.exceptionThrown") {
        const d = msg.params.exceptionDetails;
        problems.push({kind: "exception", text: `${d.text} ${d.exception?.description || ""} @${d.url || ""}:${d.lineNumber}`});
      } else if (msg.method === "Runtime.consoleAPICalled" && (msg.params.type === "error" || msg.params.type === "assert")) {
        problems.push({kind: "console.error", text: msg.params.args.map((a) => a.value ?? a.description ?? "").join(" ")});
      } else if (msg.method === "Log.entryAdded") {
        const e = msg.params.entry;
        if (e.source === "network") network.push(e.text);
        else if (e.level === "error" || e.source === "security") problems.push({kind: `log:${e.source}`, text: e.text});
      }
    });
    await s("Page.enable");
    await s("Runtime.enable");
    await s("Log.enable");
    // Injected by the driver (CDP scripts are not subject to the page's CSP): count violations.
    await s("Page.addScriptToEvaluateOnNewDocument", {source: "window.__csp=[];document.addEventListener('securitypolicyviolation',e=>window.__csp.push(e.violatedDirective+' '+e.blockedURI));"});

    const page = {
      problems, network,
      send: s, // raw CDP command on this page's session (Input.dispatchMouseEvent, …)
      // Every CDP event of this page's session (after enabling its domain with send()).
      onEvent(fn) { const l = (msg) => { if (msg.sessionId === sessionId) fn(msg); }; listeners.add(l); return () => listeners.delete(l); },
      async goto(url) {
        const loaded = new Promise((resolve) => {
          const fn = (msg) => { if (msg.sessionId === sessionId && msg.method === "Page.loadEventFired") { listeners.delete(fn); resolve(); } };
          listeners.add(fn);
        });
        await s("Page.navigate", {url});
        await loaded;
      },
      async eval(expression) {
        const r = await s("Runtime.evaluate", {expression, awaitPromise: true, returnByValue: true});
        if (r.exceptionDetails) throw new Error(`eval failed: ${r.exceptionDetails.exception?.description || r.exceptionDetails.text}\n  in: ${expression.slice(0, 200)}`);
        return r.result.value;
      },
      async waitFor(expression, {timeout = 8000, what = expression} = {}) {
        const end = Date.now() + timeout;
        let last;
        while (Date.now() < end) {
          try { last = await page.eval(expression); if (last) return last; } catch (err) { last = err.message; }
          await new Promise((r) => setTimeout(r, 50));
        }
        throw new Error(`timed out waiting for: ${what} (last: ${JSON.stringify(last)})`);
      },
      // key: a KeyboardEvent.key; mods: subset of ["Alt", "Control", "Meta", "Shift"].
      async press(key, {code = null, mods = []} = {}) {
        const modifiers = (mods.includes("Alt") ? 1 : 0) | (mods.includes("Control") ? 2 : 0) | (mods.includes("Meta") ? 4 : 0) | (mods.includes("Shift") ? 8 : 0);
        const c = code || keyCode(key);
        const vk = virtualKey(key, c);
        const text = key.length === 1 && !(modifiers & 7) ? key : undefined;
        // CDP bypasses AppKit, which normally supplies the editing command for Cmd+A.
        const commands = process.platform === "darwin" && modifiers === 4 && c === "KeyA" ? ["selectAll"] : undefined;
        await s("Input.dispatchKeyEvent", {commands, type: text ? "keyDown" : "rawKeyDown", key, code: c, windowsVirtualKeyCode: vk, nativeVirtualKeyCode: vk, modifiers, text, unmodifiedText: text});
        await s("Input.dispatchKeyEvent", {type: "keyUp", key, code: c, windowsVirtualKeyCode: vk, nativeVirtualKeyCode: vk, modifiers});
      },
      async type(text) { for (const ch of text) await page.press(ch); },
      async click(selector) {
        const ok = await page.eval(`(() => { const n = document.querySelector(${JSON.stringify(selector)}); if (!n) return false; n.scrollIntoView({block: "center"}); n.click(); return true; })()`);
        if (!ok) throw new Error(`click: no element ${selector}`);
      },
      async screenshot(path) {
        const {data} = await s("Page.captureScreenshot", {format: "png"});
        writeFileSync(path, Buffer.from(data, "base64"));
      },
      async setViewport(width, height) {
        await s("Emulation.setDeviceMetricsOverride", {width, height, deviceScaleFactor: 1, mobile: false});
      },
      // Closes the page (and its browser context): its EventSource and timers go with it.
      async close() {
        await send("Target.closeTarget", {targetId}).catch(() => {});
        if (browserContextId) await send("Target.disposeBrowserContext", {browserContextId}).catch(() => {});
      },
    };
    return page;
  }

  async function close() {
    try { ws.close(); } catch { /* ignore */ }
    proc.kill("SIGKILL");
    await new Promise((r) => proc.once("exit", r).once("error", r));
    // Chrome helpers on macOS can finish writing after the browser exits.
    rmSync(profile, {recursive: true, force: true, maxRetries: 5});
  }
  return {newPage, close};
}

function keyCode(key) {
  if (/^[a-z]$/i.test(key)) return `Key${key.toUpperCase()}`;
  if (/^\d$/.test(key)) return `Digit${key}`;
  const map = {"?": "Slash", "/": "Slash", "[": "BracketLeft", "]": "BracketRight", "\\": "Backslash", " ": "Space", ",": "Comma", ".": "Period", "-": "Minus", "=": "Equal"};
  return map[key] || key; // Escape, Enter, Tab, ArrowLeft…
}

function virtualKey(key, code) {
  if (/^Key[A-Z]$/.test(code)) return code.charCodeAt(3);
  if (/^Digit\d$/.test(code)) return code.charCodeAt(5);
  const map = {Escape: 27, Enter: 13, Tab: 9, Backspace: 8, ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40, Space: 32, Slash: 191, BracketLeft: 219, BracketRight: 221, Backslash: 220, Home: 36, End: 35};
  return map[code] || 0;
}
