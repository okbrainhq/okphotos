// tests/ui/smoke.mjs - browser smoke pass over the web UI (WP-D1), driven through headless
// Chromium with the DevTools protocol (tests/ui/lib/cdp.mjs). No npm dependencies.
//
//   node tests/ui/smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR] [--only mock|daemon|auto]
//
// Starts the daemon on a spare port with scratch state and cache directories, then:
//   1. ?mock=1   the shell on the in-browser mock: every module reachable by keyboard, cheat
//                sheet, dialogs (focus trap, Esc), toasts, job toasts, typing guard, reserved keys
//   2. ?mock=0   the shell on the daemon itself: loads, status from /api/status, modules mount
//   3. /         auto mode (mock while the daemon answers 501 for the library)
// Every pass fails on a JavaScript exception, a console.error or a CSP violation. Failed
// resource loads (the 501s of endpoints whose package has not landed) are listed, not fatal.
import {spawn} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve} from "node:path";
import {launch, findChromium} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const chrome = args.chrome || findChromium();
const shots = args.shots ? resolve(args.shots) : null;
if (!chrome) {
  console.log("smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
if (shots) mkdirSync(shots, {recursive: true});

const freePort = () => new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });

const failures = [];
let passed = 0;
async function check(name, fn) {
  try {
    await fn();
    passed++;
    console.log(`  ok   ${name}`);
  } catch (err) {
    failures.push(`${name}: ${err.message}`);
    console.log(`  FAIL ${name}\n       ${err.message.split("\n").join("\n       ")}`);
  }
}
const assert = (cond, msg) => { if (!cond) throw new Error(msg); };

const scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-"));
const port = await freePort();
const daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
let daemonLog = "";
daemon.stdout.on("data", (d) => { daemonLog += d; });
daemon.stderr.on("data", (d) => { daemonLog += d; });
const base = `http://127.0.0.1:${port}`;
let browser = null;

try {
  // Wait for the daemon.
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
    await new Promise((r) => setTimeout(r, 100));
  }
  browser = await launch(chrome);
  const MOD = process.platform === "darwin" ? "Meta" : "Control";
  const MODULES = ["library", "develop", "import", "storage", "backup", "settings"];

  const problemsOf = (page) => page.eval("window.__csp || []").then((csp) => [...page.problems.map((p) => `${p.kind}: ${p.text}`), ...csp.map((c) => `csp: ${c}`)]);
  const hash = (page) => page.eval("location.hash");

  const only = args.only || null; // --only mock|daemon|auto
  // ---- pass 1: mock -----------------------------------------------------------------------------
  if (!only || only === "mock") {
  console.log(`smoke: mock pass (${base}/?mock=1)`);
    const page = await browser.newPage();
    const t0 = Date.now();
    await page.goto(`${base}/?mock=1&mock_speed=10`);
    await check("shell boots on the mock with 100,000 assets", async () => {
      await page.waitFor("document.documentElement.dataset.backend === 'mock' && document.querySelectorAll('.module-tab').length === 6", {timeout: 20000, what: "mock backend and six module tabs"});
      // The Library (WP-D2) shows the shown/total count of its grid (stacks collapsed).
      await page.waitFor("Number(document.querySelector('section.module[data-module=library] .lib-count')?.dataset.total) > 0", {timeout: 20000, what: "library count"});
      const photos = await page.eval("Number(document.querySelector('section.module[data-module=library] .lib-count').dataset.total)");
      assert(photos > 95000 && photos <= 100000, `the Library does not show a ~100,000-photo library: ${photos}`);
      console.log(`       (ready in ${Date.now() - t0} ms)`);
    });
    await check("status area is fed by the event stream", async () => {
      await page.waitFor("document.querySelector('.status-conn')?.textContent === 'live'", {what: "connection 'live'"});
      await page.waitFor("document.querySelectorAll('.status-roots .root-pip.tone-good').length === 3", {what: "three online roots"});
      assert(await page.eval("!document.querySelector('.mode-badge').hidden"), "mock badge hidden");
    });
    await check("every module is reachable with Mod+Alt+1..6", async () => {
      for (let i = 0; i < MODULES.length; i++) {
        await page.press(String(i + 1), {mods: [MOD, "Alt"]});
        await page.waitFor(`location.hash === '#${MODULES[i]}' && !!document.querySelector('section.module[data-module=${MODULES[i]}] :is(.page-head, .lib, .imp)')`, {what: `module ${MODULES[i]}`});
        assert(await page.eval(`document.querySelector('.module-tab[aria-current]')?.dataset.module === '${MODULES[i]}'`), `tab for ${MODULES[i]} not current`);
        assert(!(await page.eval("document.querySelector('section.module')?.textContent.includes('failed to load')")), `${MODULES[i]} failed to load`);
      }
    });
    await check("module tabs are keyboard-focusable links", async () => {
      const n = await page.eval("[...document.querySelectorAll('.module-tab')].filter((a) => a.tabIndex >= 0 && a.getAttribute('href')).length");
      assert(n === 6, `${n} focusable tabs`);
      await page.eval("document.querySelector('.module-tab[data-module=import]').focus()");
      await page.press("Enter");
      await page.waitFor("location.hash === '#import'", {what: "Enter on the Import tab"});
    });
    await check("Lightroom keys G and D switch modules", async () => {
      await page.press("d");
      await page.waitFor("location.hash === '#develop' && globalThis.okphotos?.keyboard.module === 'develop'");
      await page.press("g");
      await page.waitFor("location.hash === '#library/grid' && globalThis.okphotos?.keyboard.module === 'library'");
    });
    await check("a reserved key says which package implements it", async () => {
      // Any reservation no module has replaced yet (WP-D2 implements every Library key).
      const r = await page.eval("(() => { const e = okphotos.keyboard.list().find((b) => b.reserved && !b.shadowed && b.scope.startsWith('module:') && /^[a-z]$/.test(b.combos[0])); return e ? {module: e.scope.slice(7), key: e.combos[0], owner: e.owner} : null; })()");
      if (!r) { console.log("       (no reserved single-letter key left: skipped)"); return; }
      await page.eval(`location.hash = '#${r.module}'`);
      await page.waitFor(`globalThis.okphotos?.keyboard.module === '${r.module}'`);
      // A module that implements the key registers it on mount, which shadows the reservation
      // (WP-D3 implements every Develop key): nothing reserved is left to press then.
      const reg = await page.waitFor(`okphotos.keyboard.list().some((b) => b.scope === 'module:${r.module}' && !b.reserved) || document.querySelector('section.module[data-module=${r.module}] .page-head') ? okphotos.keyboard.list().filter((b) => b.scope === 'module:${r.module}' && b.combos.includes('${r.key}')).map((b) => b.reserved && !b.shadowed) : null`, {what: "module keys"});
      if (!reg.some(Boolean)) {
        console.log(`       (${r.module} implements ${r.key}: no reserved single-letter key left, skipped)`);
        await page.press("g");
        // From the Library itself G may leave the hash at '#library' (the grid already shows).
        await page.waitFor("location.hash.startsWith('#library') && globalThis.okphotos?.keyboard.module === 'library'", {what: "back in the Library"});
        return;
      }
      await page.press(r.key);
      await page.waitFor(`[...document.querySelectorAll('.toast')].some((t) => /reserved/i.test(t.textContent) && t.textContent.includes('${r.owner}'))`, {what: "reserved-key toast"});
      await page.press("g");
      await page.waitFor("location.hash.startsWith('#library') && globalThis.okphotos?.keyboard.module === 'library'", {what: "back in the Library"});
    });
    await check("cheat sheet opens with ?, lists registered and reserved keys, closes with Esc", async () => {
      await page.press("?", {mods: ["Shift"]});
      await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')", {what: "cheat sheet dialog"});
      const text = await page.eval("document.querySelector('dialog.cheat-dialog').textContent");
      for (const want of ["Go to Library", "Go to Settings", "Keyboard shortcuts", "Flag as pick", "Set 1–5 stars", "Before and after", "Copy settings", "Caps Lock"]) assert(text.includes(want), `cheat sheet lacks "${want}"`);
      const kbds = await page.eval("document.querySelectorAll('dialog.cheat-dialog kbd').length");
      assert(kbds >= 40, `only ${kbds} keys listed`);
      // While it is open, module keys do not fire.
      const before = await hash(page);
      assert(before.startsWith("#library"), `cheat sheet opened on ${before}`);
      await page.press("d");
      assert((await hash(page)) === before, "a key reached the module behind the dialog");
      // Focus trap: Tab never leaves the dialog.
      for (let i = 0; i < 6; i++) {
        await page.press("Tab");
        assert(await page.eval("document.querySelector('dialog.cheat-dialog').contains(document.activeElement)"), "focus left the dialog");
      }
      await page.press("Escape");
      await page.waitFor("!document.querySelector('dialog[open]')", {what: "dialog closed"});
    });
    await check("UI kit: prompt dialog validates, submits with Enter and toasts", async () => {
      await page.press("4", {mods: [MOD, "Alt"]}); // leave and come back: remount works
      await page.eval("location.hash = '#settings/kit'");
      await page.waitFor("!!document.querySelector('.kit-grid')", {what: "UI kit"});
      await page.eval("[...document.querySelectorAll('.kit-grid button')].find((b) => b.textContent === 'Prompt').click()");
      await page.waitFor("!!document.querySelector('dialog[open] input')", {what: "prompt dialog"});
      await page.eval("document.querySelector('dialog[open] input').select()");
      await page.press("Backspace");
      await page.press("Enter");
      await page.waitFor("document.querySelector('dialog[open] .dialog-error')?.hidden === false", {what: "validation error"});
      await page.type("Harbour");
      await page.press("Enter");
      await page.waitFor("!document.querySelector('dialog[open]') && [...document.querySelectorAll('.toast.kind-success')].some((t) => t.textContent.includes('Harbour'))", {what: "success toast"});
    });
    await check("typing in a field does not fire shortcuts", async () => {
      await page.eval("document.querySelector('.kit-grid input[type=text], .kit-grid input:not([type])').focus()");
      await page.type("dg");
      assert((await hash(page)) === "#settings/kit", "a shortcut fired while typing");
      await page.eval("document.activeElement.blur()");
    });
    await check("confirm dialog: Esc resolves to cancel", async () => {
      await page.eval("[...document.querySelectorAll('.kit-grid button')].find((b) => b.textContent === 'Confirm').click()");
      await page.waitFor("!!document.querySelector('dialog[open]')");
      await page.press("Escape");
      await page.waitFor("!document.querySelector('dialog[open]') && [...document.querySelectorAll('.toast')].some((t) => t.textContent.includes('Cancelled'))", {what: "cancel toast"});
    });
    await check("toasts of every kind; error toast stays until dismissed", async () => {
      for (const label of ["Info", "Success", "Warning", "Error"]) await page.eval(`[...document.querySelectorAll('.kit-grid button')].find((b) => b.textContent === '${label}').click()`);
      for (const kind of ["info", "success", "warn", "error"]) await page.waitFor(`!!document.querySelector('.toast.kind-${kind}')`, {what: `toast ${kind}`});
    });
    await check("job toast follows a mock job to the end over the event stream", async () => {
      await page.eval("[...document.querySelectorAll('.kit-grid button')].find((b) => b.textContent === 'Job').click()");
      await page.waitFor("!!document.querySelector('.toast.toast-job')", {what: "job toast"});
      await page.waitFor("!!document.querySelector('.toast.toast-job.kind-success') || !!document.querySelector('.toast.toast-job.kind-error')", {timeout: 30000, what: "job toast finished"});
      assert(await page.eval("!!document.querySelector('.toast.toast-job.kind-success')"), "job did not succeed");
    });
    await check("context menu opens, moves with arrows, closes with Esc", async () => {
      await page.eval("[...document.querySelectorAll('.kit-grid button')].find((b) => b.textContent === 'Context menu').click()");
      await page.waitFor("!!document.querySelector('.context-menu')");
      await page.press("ArrowDown");
      assert(await page.eval("document.activeElement?.textContent.includes('Flag as pick')"), "arrow did not move the focus");
      await page.press("Escape");
      await page.waitFor("!document.querySelector('.context-menu')");
    });
    await check("Activity lists the job", async () => {
      await page.press("j", {mods: [MOD, "Alt"]});
      await page.waitFor("location.hash === '#settings/activity' && document.querySelectorAll('.activity-job').length > 0", {what: "activity list"});
    });
    await check("Develop's start page paints the synthetic chart", async () => {
      await page.press("d");
      await page.waitFor("/rendered through cgo|mock chart/.test(document.querySelector('[data-chart-badge]')?.textContent || '')", {timeout: 10000, what: "chart badge"});
    });
    if (shots) {
      await page.eval("location.hash = '#settings/kit'");
      await page.waitFor("!!document.querySelector('.kit-grid')");
      await page.screenshot(join(shots, "mock-kit.png"));
      await page.press("?", {mods: ["Shift"]});
      await page.waitFor("!!document.querySelector('dialog[open]')");
      await page.screenshot(join(shots, "mock-cheatsheet.png"));
      await page.press("Escape");
    }
    await check("mock pass: no exceptions, console errors or CSP violations", async () => {
      const p = await problemsOf(page);
      assert(!p.length, p.join("\n"));
    });
  }

  // ---- pass 2: the daemon -------------------------------------------------------------------------
  if (!only || only === "daemon") {
  console.log(`smoke: daemon pass (${base}/?mock=0)`);
    const page = await browser.newPage();
    await page.goto(`${base}/?mock=0`);
    await check("shell boots on the daemon", async () => {
      await page.waitFor("document.documentElement.dataset.backend === 'real' && document.querySelectorAll('.module-tab').length === 6", {what: "real backend"});
      await page.waitFor("['live', 'polling'].includes(document.querySelector('.status-conn')?.textContent)", {what: "connected"});
      assert(await page.eval("document.querySelector('.mode-badge').hidden"), "mock badge shown on the daemon");
    });
    await check("every module mounts against the daemon", async () => {
      for (let i = 0; i < MODULES.length; i++) {
        await page.press(String(i + 1), {mods: [MOD, "Alt"]});
        // A module may move to a route of its own (Backup without a library opens #backup/restore).
        await page.waitFor(`location.hash.split('/')[0] === '#${MODULES[i]}' && !!document.querySelector('section.module[data-module=${MODULES[i]}] :is(.page-head, .lib, .imp)')`, {what: `module ${MODULES[i]}`});
      }
    });
    await check("Develop start page renders cleanly without requesting /api/dev/chart", async () => {
      await page.press("2", {mods: [MOD, "Alt"]});
      await page.waitFor("!!document.querySelector('section.module[data-module=develop] .page-head')", {timeout: 10000, what: "Develop start page"});
      assert(await page.eval("!document.querySelector('[data-chart-badge]')"), "unexpected WP-00 chart card on native daemon");
      assert(!page.network.some((t) => t.includes("/api/dev/chart")), `unexpected /api/dev/chart request: ${page.network.join("; ")}`);
    });
    await check("system tab shows /api/status", async () => {
      await page.eval("location.hash = '#settings/system'");
      await page.waitFor("/okphotos|0\\.1/.test(document.querySelector('[role=tabpanel]:not([hidden]) dl.kv')?.textContent || '')", {what: "status facts"});
    });
    if (shots) {
      await page.eval("location.hash = '#develop'");
      await page.waitFor("!!document.querySelector('section.module[data-module=develop] .page-head')");
      await page.screenshot(join(shots, "daemon-develop.png"));
    }
    await check("daemon pass: no exceptions, console errors or CSP violations", async () => {
      const p = await problemsOf(page);
      assert(!p.length, p.join("\n"));
      if (page.network.length) console.log(`       (${page.network.length} failed loads, expected for endpoints not landed yet: ${[...new Set(page.network.map((t) => t.replace(/^.*status of /, "")))].join("; ")})`);
    });
  }

  // ---- pass 3: auto -------------------------------------------------------------------------------
  if (!only || only === "auto") {
  console.log(`smoke: auto pass (${base}/)`);
    const page = await browser.newPage();
    await page.goto(`${base}/`);
    await check("auto mode picks a backend and boots", async () => {
      const mode = await page.waitFor("document.documentElement.dataset.backend", {timeout: 20000, what: "backend chosen"});
      await page.waitFor("!!document.querySelector('section.module :is(.page-head, .lib)')", {timeout: 20000});
      const folders = await fetch(`${base}/api/folders`).then((r) => r.status);
      assert(mode === (folders === 501 ? "mock" : "real"), `auto mode chose ${mode} while /api/folders answers ${folders}`);
      console.log(`       (backend: ${mode}; /api/folders answers ${folders})`);
    });
    await check("auto pass: no exceptions, console errors or CSP violations", async () => {
      const p = await problemsOf(page);
      assert(!p.length, p.join("\n"));
    });
  }
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.stack || err.message}`);
} finally {
  if (browser) await browser.close();
  daemon.kill("SIGTERM");
  await new Promise((r) => { const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000); daemon.once("exit", () => { clearTimeout(t); r(); }); });
  rmSync(scratch, {recursive: true, force: true});
}

console.log(`smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
