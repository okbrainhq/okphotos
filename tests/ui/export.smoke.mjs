// tests/ui/export.smoke.mjs - browser pass over the Export dialog (WP-D6), headless Chromium
// through tests/ui/lib/cdp.mjs.
//
//   node tests/ui/export.smoke.mjs --daemon build/okphotosd [--chrome PATH] [--shots DIR] [--only mock|daemon]
//
// One daemon serves the UI for both passes. Before it starts, tests/ui/seedlib (a Go program) puts
// a small synthetic library into its STATE, so the daemon pass exports real files through C3's
// POST /api/export (assets develop as the synthetic chart before WP-A4, and from the synthetic
// DNG originals seedlib puts into the daemon's CACHE once the core builds real bases). Without a Go toolchain the
// daemon pass only checks that the dialog shows the daemon's answer (no library), and says so.
//
// Mock pass (?mock=1): the key and the toolbar buttons in Library and Develop; the form (photos
// as ids or as the view's filter with its count, the capability note, TIFF disabled while the core
// has no exporter); client validation and a server 400 shown under their fields with nothing (or
// the refused request only) sent; the keyboard folder chooser; an export of the selection with
// progress, result, copy and the request it sent; remembered settings; the filter scope (filter,
// not ids) with skipped files; cancel (asked first) with its partial result; re-attach when the
// dialog is reopened and after a reload; two exports at once; a TIFF not_implemented result and
// TIFF enabled once the core reports its exporter; Develop's open photo; the Activity list; no
// exceptions, console errors or CSP violations.
//
// Daemon pass (?mock=0): JPEG with long edge, quality and colour space end to end (files on
// disk, their size checked), skipped unsupported files, on_conflict skip into the same folder,
// the filter scope, a reload during a running export and re-attach, cancel, and TIFF following
// the core's capability report.
import {spawn, execFileSync} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync, readdirSync, readFileSync, writeFileSync, existsSync} from "node:fs";
import {createServer} from "node:net";
import {homedir, tmpdir} from "node:os";
import {join, resolve, dirname} from "node:path";
import {fileURLToPath} from "node:url";
import {launch, findChromium} from "./lib/cdp.mjs";

const here = dirname(fileURLToPath(import.meta.url));
const repo = resolve(here, "..", "..");
const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotosd");
const chrome = args.chrome || findChromium();
const shots = args.shots ? resolve(args.shots) : null;
if (!chrome) {
  console.log("export smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
if (shots) mkdirSync(shots, {recursive: true});

const MOD = process.platform === "darwin" ? "Meta" : "Control";
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const assert = (cond, msg) => { if (!cond) throw new Error(msg); };
const failures = [];
let passed = 0;
async function check(name, fn) {
  try {
    await fn();
    passed++;
    console.log(`  ok   ${name}`);
  } catch (err) {
    failures.push(`${name}: ${err.message}`);
    console.log(`  FAIL ${name}\n       ${String(err.message).split("\n").join("\n       ")}`);
  }
}
const note = (s) => console.log(`       ${s}`);

// ---- the daemon, with a seeded library ---------------------------------------------------------------
const freePort = () => new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });
// Scratch on disk (not tmpfs) under $UI_SCRATCH, else ~/data when it exists: real files are written there.
const scratchBase = process.env.UI_SCRATCH || (existsSync(join(homedir(), "data")) ? join(homedir(), "data") : tmpdir());
mkdirSync(scratchBase, {recursive: true});
const scratch = mkdtempSync(join(scratchBase, "okphotos-ui-export-"));
const state = join(scratch, "state");
const outDir = join(scratch, "out");

function findGo() {
  const list = [process.env.GO, ...String(process.env.PATH || "").split(":").map((d) => join(d, "go")),
    "/opt/homebrew/bin/go", "/usr/local/go/bin/go", "/usr/local/bin/go", join(homedir(), ".local/go/bin/go"), join(homedir(), ".local/bin/go")];
  return list.find((p) => p && existsSync(p)) || null;
}
let seeded = false;
let seedNote = "";
const go = findGo();
if (go) {
  try {
    const bin = join(scratch, "seedlib");
    const cgoEnv = {
      ...process.env,
      CGO_ENABLED: "1",
      CGO_CFLAGS: process.env.CGO_CFLAGS || `-g -O2 -I${join(repo, "core", "include")}`,
      CGO_LDFLAGS: process.env.CGO_LDFLAGS || `-L${join(repo, "build")}${process.platform === "darwin" ? " -framework Metal -framework Foundation" : ""}`,
    };
    execFileSync(go, ["build", "-o", bin, "./tests/ui/seedlib"], {cwd: repo, env: cgoEnv, stdio: ["ignore", "pipe", "pipe"]});
    seedNote = execFileSync(bin, ["-state", state, "-cache", join(scratch, "cache"), "-assets", "40", "-seed", "1"], {stdio: ["ignore", "pipe", "pipe"]}).toString().trim();
    // Default originals cap is 0 (on-demand); allow the isolated test daemon to keep seedlib's cached DNGs.
    writeFileSync(join(state, "config.json"), JSON.stringify({
      version: 1,
      roots: {working: null, picked: null, backup: null},
      settings: {
        apply: {policy: "manual", at: "02:00", idle_minutes: 15},
        auto_demote: false,
        verify: "hash",
        transfers_per_root: 2,
        watchdog_seconds: 30,
        cache: {
          originals_cap_bytes: 500000000,
          previews_cap_bytes: 1000000000,
          embedded_cap_bytes: 0,
          proxies_cap_bytes: 1000000000,
          inbox_min_free_bytes: 1073741824,
        },
        backup: {schedule: {mode: "daily", at: "03:00"}, retention: {daily: 7, weekly: 4, monthly: 12}},
        deep_verify: {mode: "off", at: "01:00", slice_minutes: 60},
      },
    }));
    seeded = true;
  } catch (err) {
    seedNote = `seeding failed: ${err.stderr?.toString() || err.message}`;
  }
} else {
  seedNote = "no Go toolchain found: the daemon pass runs without a library";
}

const port = await freePort();
const daemon = spawn(daemonPath, ["--state", state, "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
let daemonLog = "";
daemon.stdout.on("data", (d) => { daemonLog += d; });
daemon.stderr.on("data", (d) => { daemonLog += d; });
const base = `http://127.0.0.1:${port}`;
let browser = null;
const killAll = () => { try { daemon.kill("SIGKILL"); } catch { /* gone */ } };
process.on("exit", killAll);

// Installed after load: records the requests the UI sends through api.js (mock or daemon), stubs
// the clipboard, and offers small helpers.
const HELPERS = `(async () => {
  const API = await import('/static/api.js');
  window.__req = [];
  const mock = globalThis.okphotosMock;
  const real = mock ? mock.fetch : ((u, i) => fetch(u, i));
  API.setBackend({mode: mock ? 'mock' : 'real', EventSource: mock ? mock.EventSource : EventSource, imageURL: mock ? mock.imageURL : ((p) => p), fetch: (u, init = {}) => {
    let body = null;
    try { body = init.body ? JSON.parse(init.body) : null; } catch { body = init.body; }
    window.__req.push({method: init.method || 'GET', path: String(u), body, t: performance.now()});
    return real(u, init);
  }});
  window.__copied = null;
  try { Object.defineProperty(navigator, 'clipboard', {configurable: true, value: {writeText: async (t) => { window.__copied = t; }}}); } catch {}
  window.__x = {
    L: () => globalThis.okphotosLibrary,
    exports: () => window.__req.filter((r) => r.method === 'POST' && r.path === '/api/export'),
    dlg: () => document.querySelector('dialog.exp-dialog[open]'),
    phase: () => document.querySelector('dialog.exp-dialog[open]')?.dataset.phase || null,
    field: (k) => document.querySelector('dialog.exp-dialog[open] .exp-field[data-field=' + k + ']'),
    fieldError: (k) => { const f = window.__x.field(k); const e = f && f.querySelector('.exp-field-error'); return e && !e.hidden ? e.textContent : ''; },
    set(sel, value) { const n = document.querySelector('dialog.exp-dialog[open] ' + sel); n.value = value; n.dispatchEvent(new Event('input', {bubbles: true})); n.dispatchEvent(new Event('change', {bubbles: true})); return true; },
    clickCell(i, opts = {}) { const L = globalThis.okphotosLibrary; if (!L.grid.cellFor(L.source.ids[i])) L.grid.scrollToIndex(i); const c = L.grid.cellFor(L.source.ids[i]); c.querySelector('.lib-cell-img').dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true, ...opts})); return L.source.ids[i]; },
    async api(method, path, body) { const f = mock ? mock.fetch : fetch; const r = await f(path, {method, headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: body === undefined ? undefined : JSON.stringify(body)}); return {status: r.status, data: await r.json()}; },
    remember(id, dest, count) { const k = 'okphotos.export.jobs'; const l = JSON.parse(localStorage.getItem(k) || '[]'); l.unshift({id, dest, format: 'jpeg', count, at: new Date().toISOString(), seen: false}); localStorage.setItem(k, JSON.stringify(l)); return true; },
  };
  return true;
})()`;

async function openPage(suffix, ready = "!!document.querySelector('.lib[data-ready]') && !!globalThis.okphotosLibrary") {
  const page = await browser.newPage();
  await page.setViewport(1440, 900);
  await page.goto(`${base}/${suffix}`);
  await page.waitFor(ready, {timeout: 30000, what: `${suffix} ready`});
  await page.eval(HELPERS);
  page.q = (expr) => page.eval(`(async () => { return ${expr}; })()`);
  return page;
}
async function reinstall(page, ready) {
  await page.waitFor(ready, {timeout: 30000, what: "ready after reload"});
  await page.eval(HELPERS);
}
const pressMod = (page, key, extra = []) => page.press(key, {mods: [MOD, ...extra]});
async function openDialog(page) {
  // A check that failed may have left its dialog open; the next one starts from a closed one.
  if (await page.q("!!window.__x.dlg()")) await closeDialog(page);
  await page.eval("document.activeElement?.blur?.(); true");
  // Which keys reached the page (once seen at load 50 after a reload: no dialog, cause unknown).
  await page.eval("if (!window.__keysSeen) { window.__keysSeen = []; addEventListener('keydown', (e) => window.__keysSeen.push(`${e.ctrlKey ? 'C-' : ''}${e.metaKey ? 'M-' : ''}${e.shiftKey ? 'S-' : ''}${e.key}${e.defaultPrevented ? '!' : ''}`), {capture: true}); } true");
  await pressMod(page, "E", ["Shift"]);
  // Generous: after a reload the dialog asks the daemon about the remembered jobs while that
  // daemon renders full-size exports on a shared machine.
  try {
    try {
      await page.waitFor("!!window.__x.dlg()", {what: "export dialog element", timeout: 10000});
    } catch {
      // No dialog at all: the key is pressed once more (it focuses an open dialog, so a second
      // press cannot close or duplicate one); the keys the page saw are in the note.
      note(`no export dialog 10 s after the key; keys the page saw: ${await page.q("JSON.stringify(window.__keysSeen.slice(-6))")}; pressing again`);
      await pressMod(page, "E", ["Shift"]);
    }
    await page.waitFor("!!window.__x.dlg() && window.__x.phase() !== 'loading'", {what: "export dialog", timeout: 30000});
  } catch (err) {
    const why = await page.q("JSON.stringify({keys: window.__keysSeen?.slice(-6), hash: location.hash, phase: document.querySelector('dialog.exp-dialog')?.dataset.phase ?? null, open: [...document.querySelectorAll('dialog[open]')].map((d) => d.className), active: document.activeElement?.tagName + '.' + document.activeElement?.className, focus: document.hasFocus(), ready: !!document.querySelector('.lib[data-ready]')})").catch((e) => e.message);
    throw new Error(`${err.message}; ${why}`);
  }
  return page.q("window.__x.phase()");
}
async function closeDialog(page) {
  await page.press("Escape");
  await page.waitFor("!window.__x.dlg()", {what: "dialog closed"});
}
async function problems(page) {
  return [...page.problems.map((x) => `${x.kind}: ${x.text}`), ...(await page.eval("window.__csp || []")).map((c) => `csp: ${c}`)];
}
// JPEG pixel size from the SOF marker.
function jpegSize(buf) {
  let i = 2;
  while (i < buf.length) {
    if (buf[i] !== 0xff) { i++; continue; }
    const m = buf[i + 1];
    if (m >= 0xc0 && m <= 0xcf && m !== 0xc4 && m !== 0xc8 && m !== 0xcc) return {h: buf.readUInt16BE(i + 5), w: buf.readUInt16BE(i + 7)};
    i += 2 + buf.readUInt16BE(i + 2);
  }
  return null;
}

try {
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
    await sleep(100);
  }
  browser = await launch(chrome);

  // ---- pass 1: the mock ------------------------------------------------------------------------------
  if (!args.only || args.only === "mock") {
    console.log(`export smoke: mock pass (${base}/?mock=1)`);
    const page = await openPage("?mock=1&mock_assets=3000&mock_speed=4#library/grid");
    const lib = (expr) => page.q(`(() => { const L = window.__x.L(); return ${expr}; })()`);

    await check("Mod+Shift+E is registered in Library and Develop and listed in the cheat sheet; Library's toolbar has an Export button", async () => {
      const list = await page.q("globalThis.okphotos.keyboard.list().filter((b) => b.combos.includes('mod+shift+e')).map((b) => b.scope + ':' + b.label)");
      assert(list.some((s) => s.startsWith("module:library:Export")), `library binding: ${list}`);
      assert(await page.q("!!document.querySelector('.lib-toolbar .lib-export')"), "toolbar button");
      await page.press("?");
      await page.waitFor("!!document.querySelector('.cheat-dialog[open]')", {what: "cheat sheet"});
      const text = await page.q("document.querySelector('.cheat-dialog[open]').textContent");
      assert(/Export the selection/.test(text), "cheat sheet lists the export key");
      await page.press("Escape");
      await page.waitFor("!document.querySelector('dialog[open]')", {what: "cheat sheet closed"});
    });

    let selected = [];
    let filterCount = 0;
    await check("Library: the dialog offers the selection and the view's filter with its count; the capability note; TIFF not available", async () => {
      await page.eval("window.__x.clickCell(0); true");
      await page.eval("window.__x.clickCell(4, {shiftKey: true}); true");
      selected = await lib("[...L.selection.ids]");
      assert(selected.length === 5, `selected ${selected}`);
      filterCount = await lib("L.source.count");
      const phase = await openDialog(page);
      assert(phase === "form", `phase ${phase}`);
      const radios = await page.q("[...window.__x.dlg().querySelectorAll('.exp-scope label')].map((l) => [l.textContent, l.querySelector('input').checked, l.querySelector('input').disabled])");
      assert(radios.length === 2 && /5 selected photos/.test(radios[0][0]) && radios[0][1] && !radios[1][1], `radios ${JSON.stringify(radios)}`);
      assert(radios[1][0].includes(filterCount.toLocaleString("en-US")), `filter count ${radios[1][0]} vs ${filterCount}`);
      assert(/Export 5 photos/.test(await page.q("window.__x.dlg().querySelector('h2').textContent")), "title");
      const fmt = await page.q("[...window.__x.dlg().querySelectorAll('.exp-field[data-field=format] option')].map((o) => [o.value, o.disabled, o.textContent])");
      assert(JSON.stringify(fmt.map((o) => o[1])) === "[false,true,true]" && /not available yet/.test(fmt[1][2]), `formats ${JSON.stringify(fmt)}`);
      assert(await page.q("window.__x.dlg().querySelector('.exp-caps')?.dataset.exporter === 'false'"), "capability note");
      assert(await page.q("document.activeElement === window.__x.dlg().querySelector('.exp-dest')"), "focus starts in the destination");
      if (shots) await page.screenshot(join(shots, "export-form.png"));
    });

    await check("validation: empty destination, quality 0 and long edge 8 are shown under their fields; nothing is sent", async () => {
      await page.eval("window.__x.set('.exp-dest', ''); window.__x.set('.exp-quality', '0'); window.__x.set('.exp-field[data-field=size] select', 'long_edge'); window.__x.set('.exp-long-edge', '8'); true");
      const before = await page.q("window.__x.exports().length");
      await pressMod(page, "Enter");
      await page.waitFor("!!window.__x.fieldError('dest') && !!window.__x.fieldError('quality') && !!window.__x.fieldError('long_edge')", {what: "field errors"});
      assert(await page.q("window.__x.exports().length") === before, "no request sent");
      assert(await page.q("window.__x.field('dest').querySelector('input').getAttribute('aria-invalid') === 'true'"), "aria-invalid");
      assert(await page.q("document.activeElement === window.__x.dlg().querySelector('.exp-dest')"), "focus on the first invalid field");
    });

    await check("a server error lands on the field named by the error (fs_denied on dest)", async () => {
      await page.eval("window.__x.set('.exp-dest', '/root/out'); window.__x.set('.exp-quality', '80'); window.__x.set('.exp-long-edge', '2000'); true");
      await pressMod(page, "Enter");
      await page.waitFor("/cannot be created/.test(window.__x.fieldError('dest'))", {what: "dest error"});
      const sent = await page.q("window.__x.exports().at(-1)");
      assert(sent.body.dest === "/root/out", `request ${JSON.stringify(sent)}`);
      assert(await page.q("window.__x.phase() === 'form'"), "still the form");
    });

    await check("folder chooser: open with Mod+O, browse with the keyboard, choose with Mod+Enter", async () => {
      await page.eval("window.__x.set('.exp-dest', '/home/mock/Pictures/does-not-exist-yet'); true");
      await pressMod(page, "O");
      await page.waitFor("document.querySelector('.exp-folder-dialog[open] .exp-dirlist')?.dataset.path === '/home/mock/Pictures'", {what: "chooser at the nearest existing parent"});
      // Up to /home/mock, then into the first folder there.
      await page.press("ArrowLeft");
      await page.waitFor("document.querySelector('.exp-dirlist').dataset.path === '/home/mock'", {what: "went up"});
      const first = await page.q("document.querySelector('.exp-dirlist .exp-dir[data-index=\"1\"]').dataset.path");
      await page.press("ArrowDown");
      await page.press("Enter");
      await page.waitFor(`document.querySelector('.exp-dirlist').dataset.path === ${JSON.stringify(first)}`, {what: `opened ${first}`});
      await pressMod(page, "Enter");
      await page.waitFor("!document.querySelector('.exp-folder-dialog[open]')", {what: "chooser closed"});
      const v = await page.q("window.__x.dlg().querySelector('.exp-dest').value");
      assert(v === first, `dest ${v} vs ${first}`);
      note(`chose ${first}`);
    });

    let jobA = null;
    const destA = "/home/mock/Pictures/export-a";
    await check("export the selection: the request, progress (done/total, current file), the result with counts, folder and copy", async () => {
      await page.eval(`window.__x.set('.exp-dest', ${JSON.stringify(destA)}); window.__x.set('.exp-field[data-field=subsampling] select', '444'); window.__x.set('.exp-field[data-field=sharpen] select', 'print'); true`);
      await page.eval("okphotosMock.control.state.develop.exportDelay = 400; true");
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'progress'", {what: "progress"});
      const sent = (await page.q("window.__x.exports().at(-1)")).body;
      const want = {ids: selected, dest: destA, format: "jpeg", gpu: false, quality: 80, subsampling: "444", long_edge: 2000, colorspace: "srgb", sharpen: "print", metadata: "all", on_conflict: "suffix"};
      assert(JSON.stringify(sent) === JSON.stringify(want), `request ${JSON.stringify(sent)}`);
      await page.waitFor("/\\d+ \\/ 5 photos · \\S+/.test(document.querySelector('.exp-progress-text')?.textContent || '')", {what: "progress text with the current file"});
      jobA = await page.q("document.querySelector('.exp-progress').dataset.job");
      note(`progress: ${await page.q("document.querySelector('.exp-progress-text').textContent")}`);
      if (shots) await page.screenshot(join(shots, "export-progress.png"));
      await page.waitFor("window.__x.phase() === 'result'", {what: "result", timeout: 20000});
      const server = (await page.q(`window.__x.api('GET', '/api/jobs/${jobA}')`)).data.job.result;
      const ui = await page.q("(() => { const r = document.querySelector('.exp-result'); return {state: r.dataset.state, exported: +r.dataset.exported, skipped: +r.dataset.skipped, failed: +r.dataset.failed, dest: r.querySelector('.exp-dest-out .exp-path').textContent}; })()");
      assert(ui.state === "done" && ui.exported === server.exported && ui.skipped === server.skipped.length && ui.failed === server.failed.length && ui.dest === destA, `ui ${JSON.stringify(ui)} vs ${JSON.stringify(server)}`);
      await page.eval("document.querySelector('.exp-copy').click(); true");
      await page.waitFor(`window.__copied === ${JSON.stringify(destA)}`, {what: "copied"});
      note(`result: ${await page.q("document.querySelector('.exp-result-title').textContent")}`);
      if (shots) await page.screenshot(join(shots, "export-result.png"));
      await closeDialog(page);
    });

    await check("the last settings are remembered: reopening shows the form with them", async () => {
      const phase = await openDialog(page);
      assert(phase === "form", `phase ${phase} (the result was already seen)`);
      const v = await page.q("(() => { const d = window.__x.dlg(); return [d.querySelector('.exp-dest').value, d.querySelector('.exp-quality').value, d.querySelector('.exp-field[data-field=subsampling] select').value, d.querySelector('.exp-field[data-field=size] select').value, d.querySelector('.exp-long-edge').value, d.querySelector('.exp-field[data-field=sharpen] select').value]; })()");
      assert(JSON.stringify(v) === JSON.stringify([destA, "80", "444", "long_edge", "2000", "print"]), `remembered ${JSON.stringify(v)}`);
      await closeDialog(page);
    });

    await check("filter scope: sends the view's filter (not ids) and its count; skipped files are listed with their reason", async () => {
      // A filter that matches a few JPEGs too (they are skipped as unsupported_file).
      await page.eval("location.hash = '#library/grid?rating=eq:5'; true");
      await page.waitFor("window.__x.L()?.state.filter.rating && document.querySelector('.lib').dataset.ready", {what: "filtered"});
      await page.waitFor("window.__x.L().source.query && window.__x.L().source.query.includes('rating=eq:5')", {what: "filter applied"});
      const count = await lib("L.source.count");
      const query = await lib("L.source.query");
      await page.eval("okphotosMock.control.state.develop.exportDelay = 5; true");
      await openDialog(page);
      // Keyboard: arrow from the first radio to the second.
      await page.eval("window.__x.dlg().querySelector('.exp-scope input[value=ids]').focus(); true");
      await page.press("ArrowDown");
      assert(await page.q("window.__x.dlg().querySelector('.exp-scope input[value=filter]').checked"), "filter radio selected by keyboard");
      assert(new RegExp(`Export ${count.toLocaleString("en-US")} photos`).test(await page.q("window.__x.dlg().querySelector('h2').textContent")), "title follows the scope");
      await page.eval("window.__x.set('.exp-dest', '/home/mock/Pictures/export-f'); true");
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'result'", {what: "result", timeout: 30000});
      const sent = (await page.q("window.__x.exports().at(-1)")).body;
      assert(!("ids" in sent) && sent.filter === String(query).replace(/^\?/, ""), `request ${JSON.stringify(sent)} vs query ${query}`);
      const r = await page.q("(() => { const r = document.querySelector('.exp-result'); return {exported: +r.dataset.exported, skipped: +r.dataset.skipped, groups: [...r.querySelectorAll('.exp-issue')].map((g) => g.dataset.kind + ':' + g.dataset.code), names: [...r.querySelectorAll('.exp-issue-name')].map((n) => n.textContent)}; })()");
      assert(r.exported + r.skipped === count, `${JSON.stringify(r)} vs ${count}`);
      assert(r.skipped > 0 && r.groups.includes("skipped:unsupported_file"), `skipped ${JSON.stringify(r)}`);
      await page.waitFor("[...document.querySelectorAll('.exp-issue-name')].every((n) => !/^Photo \\d+$/.test(n.textContent))", {what: "names of skipped photos"});
      note(`filter ${sent.filter}: ${r.exported} exported, ${r.skipped} skipped`);
      await closeDialog(page);
      // "#library/grid" alone would come back to the filtered state of this session: name a sort.
      await page.eval("location.hash = '#library/grid?sort=captured_at:asc'; true");
      await page.waitFor("!window.__x.L().state.filter.rating && !String(window.__x.L().source.query).includes('rating')", {what: "filter cleared"});
    });

    let jobLong = null;
    await check("cancel asks first; a cancelled export shows its partial result", async () => {
      await page.eval("okphotosMock.control.state.develop.exportDelay = 120; true");
      await openDialog(page);
      await page.eval("window.__x.dlg().querySelector('.exp-scope input[value=filter]').click(); window.__x.set('.exp-dest', '/home/mock/Pictures/export-c'); true");
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'progress' && +document.querySelector('.exp-progress').dataset.done >= 3", {what: "running", timeout: 20000});
      jobLong = await page.q("document.querySelector('.exp-progress').dataset.job");
      await page.eval("document.querySelector('.exp-cancel').click(); true");
      await page.waitFor("!!document.querySelector('dialog.size-sm[open]')", {what: "confirmation"});
      assert(/Cancel the export/.test(await page.q("document.querySelector('dialog.size-sm[open]').textContent")), "asks first");
      // Not yet: Esc keeps exporting.
      await page.press("Escape");
      await page.waitFor("!document.querySelector('dialog.size-sm[open]')", {what: "confirmation dismissed"});
      assert(await page.q(`window.__x.api('GET', '/api/jobs/${jobLong}').then((r) => r.data.job.state === 'running')`), "still running after Esc");
      await page.eval("document.querySelector('.exp-cancel').click(); true");
      await page.waitFor("!!document.querySelector('dialog.size-sm[open]')", {what: "confirmation again"});
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'result'", {what: "cancelled result", timeout: 20000});
      const r = await page.q("(() => { const r = document.querySelector('.exp-result'); return {state: r.dataset.state, exported: +r.dataset.exported, title: r.querySelector('.exp-result-title').textContent}; })()");
      assert(r.state === "cancelled" && r.exported > 0 && /Cancelled: \d+ of \d[\d,]* exported/.test(r.title), `cancelled ${JSON.stringify(r)}`);
      note(r.title);
      await closeDialog(page);
    });

    await check("re-attach: closing during a run and reopening shows that run again (a toast follows it meanwhile)", async () => {
      await openDialog(page);
      await page.eval("window.__x.dlg().querySelector('.exp-scope input[value=filter]').click(); window.__x.set('.exp-dest', '/home/mock/Pictures/export-r'); true");
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'progress'", {what: "progress"});
      const id = await page.q("document.querySelector('.exp-progress').dataset.job");
      await closeDialog(page);
      await page.waitFor(`!!document.querySelector('.toast-job')`, {what: "job toast"});
      const phase = await openDialog(page);
      assert(phase === "progress" && await page.q(`document.querySelector('.exp-progress').dataset.job === ${JSON.stringify(id)}`), `re-attached to ${id}: ${phase}`);
      jobLong = id;
    });

    await check("two exports at once: New export from the progress view; the other one is listed at the top", async () => {
      await page.eval("document.querySelector('.exp-new').click(); true");
      await page.waitFor("window.__x.phase() === 'form' && !document.querySelector('.exp-strip').hidden", {what: "form with the running export listed"});
      await page.eval("window.__x.dlg().querySelector('.exp-scope input[value=ids]').click(); window.__x.set('.exp-dest', '/home/mock/Pictures/export-b'); true");
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'progress' || window.__x.phase() === 'result'", {what: "second export"});
      const second = await page.q("document.querySelector('[data-job]').dataset.job");
      assert(second !== jobLong, "a new job");
      await page.waitFor("!document.querySelector('.exp-strip').hidden && document.querySelector('.exp-strip').dataset.count === '1'", {what: "the first one listed"});
      const running = await page.q("window.__x.api('GET', '/api/jobs?kind=export&state=running,queued').then((r) => r.data.jobs.map((j) => j.id))");
      note(`running exports: ${running.join(", ")}`);
      // Back to the first one through the strip, then cancel it (asked first).
      await page.eval("document.querySelector('.exp-strip-job').click(); true");
      await page.waitFor(`document.querySelector('.exp-progress')?.dataset.job === ${JSON.stringify(jobLong)}`, {what: "switched to the first"});
      await page.eval("document.querySelector('.exp-cancel').click(); true");
      await page.waitFor("!!document.querySelector('dialog.size-sm[open]')", {what: "confirmation"});
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'result'", {what: "first cancelled", timeout: 20000});
      await closeDialog(page);
    });

    await check("after a reload the dialog re-attaches to this browser's running export", async () => {
      // A reload rebuilds the in-browser mock, so the job is started again after it (as the
      // daemon would still have it) and remembered as this browser's.
      await page.eval("location.reload(); true");
      await reinstall(page, "!!document.querySelector('.lib[data-ready]') && !!globalThis.okphotosLibrary && !!globalThis.okphotosMock");
      await page.eval("okphotosMock.control.state.develop.exportDelay = 200; true");
      const id = (await page.q("window.__x.api('POST', '/api/export', {filter: '', dest: '/home/mock/Pictures/export-reload'})")).data.job_id;
      await page.eval(`window.__x.remember(${JSON.stringify(id)}, '/home/mock/Pictures/export-reload', 3000)`);
      try {
        const phase = await openDialog(page);
        assert(phase === "progress" && await page.q(`document.querySelector('.exp-progress').dataset.job === ${JSON.stringify(id)}`), `re-attached: ${phase}`);
        const head = await page.q("document.querySelector('.exp-progress-head').textContent");
        assert(/3,000 photos as JPEG to \/home\/mock\/Pictures\/export-reload/.test(head), `the remembered destination: ${head}`);
      } finally {
        await page.eval(`window.__x.api('POST', '/api/jobs/${id}/cancel', {})`);
      }
      await page.waitFor("window.__x.phase() === 'result'", {what: "ended", timeout: 20000});
      await closeDialog(page);
    });

    await check("TIFF: a not_implemented failure is shown with its error; TIFF is offered once the core reports its exporter", async () => {
      await page.eval("okphotosMock.control.state.develop.exportDelay = 5; true");
      const ids = await lib("L.source.ids.slice(0, 40).filter((id) => L.source.get(id)?.develop?.ok).slice(0, 2)");
      const id = (await page.q(`window.__x.api('POST', '/api/export', {ids: ${JSON.stringify(ids)}, dest: '/home/mock/Pictures/tiff', format: 'tiff16'})`)).data.job_id;
      await page.eval(`window.__x.remember(${JSON.stringify(id)}, '/home/mock/Pictures/tiff', 2)`);
      await page.waitFor(`window.__x.api('GET', '/api/jobs/${id}').then((r) => r.data.job.state === 'done')`, {what: "tiff job ends"});
      const phase = await openDialog(page);
      assert(phase === "result", `phase ${phase}`);
      const r = await page.q("(() => { const r = document.querySelector('.exp-result'); return {failed: +r.dataset.failed, groups: [...r.querySelectorAll('.exp-issue')].map((g) => g.dataset.kind + ':' + g.dataset.code), text: r.textContent}; })()");
      assert(r.failed === 2 && r.groups.join() === "failed:not_implemented" && /not available in this build/.test(r.text), `tiff result ${JSON.stringify(r)}`);
      if (shots) await page.screenshot(join(shots, "export-tiff-failed.png"));
      await closeDialog(page);
      await page.eval("okphotosMock.control.setCoreCaps(['synthetic', 'params', 'container', 'decode', 'profiles', 'base', 'render', 'simd', 'geometry', 'jpeg', 'export']); window.__x.clickCell(0); true");
      await openDialog(page);
      const fmt = await page.q("[...window.__x.dlg().querySelectorAll('.exp-field[data-field=format] option')].map((o) => o.disabled)");
      assert(JSON.stringify(fmt) === "[false,false,false]", `formats ${fmt}`);
      assert(await page.q("!window.__x.dlg().querySelector('.exp-caps')"), "no capability note");
      await page.eval("window.__x.set('.exp-field[data-field=format] select', 'tiff8'); window.__x.set('.exp-dest', '/home/mock/Pictures/tiff-ok'); true");
      assert(await page.q("document.querySelector('.exp-jpeg').hidden"), "JPEG options hidden for TIFF");
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'result'", {what: "tiff result", timeout: 20000});
      const sent = (await page.q("window.__x.exports().at(-1)")).body;
      assert(sent.format === "tiff8" && !("quality" in sent) && !("subsampling" in sent), `request ${JSON.stringify(sent)}`);
      assert(await page.q("+document.querySelector('.exp-result').dataset.failed === 0 && +document.querySelector('.exp-result').dataset.exported > 0"), "TIFF exported");
      await closeDialog(page);
      await page.eval("okphotosMock.control.setCoreCaps(['synthetic', 'params']); true");
    });

    await check("Develop: Mod+Shift+E and the toolbar button export the open photo", async () => {
      const id = await lib("L.source.ids.slice(0, 60).find((x) => L.source.get(x)?.develop?.ok)");
      await page.eval(`location.hash = '#develop?id=${id}'; true`);
      await page.waitFor(`globalThis.okDevelop?.state?.id === ${id} && globalThis.okDevelop.state.mode === 'edit'`, {what: "develop open", timeout: 20000});
      assert(await page.q("!!document.querySelector('.dev-toolbar .dev-export')"), "toolbar button");
      const list = await page.q("globalThis.okphotos.keyboard.list().filter((b) => b.combos.includes('mod+shift+e')).map((b) => b.scope)");
      assert(list.includes("module:develop"), `develop binding ${list}`);
      await page.eval("document.activeElement?.blur?.(); true");
      await pressMod(page, "E", ["Shift"]);
      await page.waitFor("window.__x.phase() === 'form'", {what: "form"});
      const name = await page.q(`window.__x.api('GET', '/api/assets/${id}').then((r) => r.data.asset.name)`);
      assert((await page.q("window.__x.dlg().querySelector('.exp-scope-one').textContent")) === `This photo: ${name}`, "the open photo");
      await page.eval("window.__x.set('.exp-dest', '/home/mock/Pictures/develop'); true");
      await pressMod(page, "Enter");
      await page.waitFor("window.__x.phase() === 'result'", {what: "result", timeout: 20000});
      const sent = (await page.q("window.__x.exports().at(-1)")).body;
      assert(JSON.stringify(sent.ids) === JSON.stringify([id]), `ids ${JSON.stringify(sent.ids)}`);
      await closeDialog(page);
      await page.eval("document.querySelector('.dev-export').click(); true");
      await page.waitFor("window.__x.phase() === 'form'", {what: "form from the button"});
      await closeDialog(page);
    });

    await check("Activity lists the exports as \"Export\" with photos counted and the result", async () => {
      await page.eval("location.hash = '#settings/activity'; true");
      await page.waitFor("document.querySelectorAll('.activity-job').length > 0", {what: "activity", timeout: 15000});
      const rows = await page.q("[...document.querySelectorAll('.activity-job')].filter((r) => r.querySelector('strong').textContent === 'Export').map((r) => [r.dataset.state, r.querySelector('.st-job-line').textContent])");
      assert(rows.length >= 3, `rows ${JSON.stringify(rows)}`);
      assert(rows.some(([s, t]) => s === "done" && /\d+ \/ \d+ assets/.test(t)), `done rows read ${JSON.stringify(rows.slice(0, 3))}`);
      note(`activity: ${rows.slice(0, 2).map((r) => r.join(" · ")).join(" | ")}`);
    });

    await check("mock pass: no exceptions, console errors or CSP violations", async () => {
      const p = await problems(page);
      assert(!p.length, p.join("\n"));
    });
  }

  // ---- pass 2: the daemon -----------------------------------------------------------------------------
  if (!args.only || args.only === "daemon") {
    console.log(`export smoke: daemon pass (${base}/?mock=0) · ${seedNote}`);
    const page = await openPage("?mock=0#library/grid", seeded ? undefined : "!!document.querySelector('.lib') || !!document.querySelector('.module')");
    const lib = (expr) => page.q(`(() => { const L = window.__x.L(); return ${expr}; })()`);
    const listOut = (d) => (existsSync(d) ? readdirSync(d).sort() : []);

    if (!seeded) {
      await check("daemon without a library: the dialog shows the daemon's answer (end-to-end export NOT verified)", async () => {
        note(seedNote);
        assert(await page.q("!!globalThis.okphotos"), "shell");
      });
    } else {
      const status = (await page.q("window.__x.api('GET', '/api/status')")).data;
      const caps = status.core.caps;
      const exporter = caps.includes("export");
      note(`core caps: ${caps.join(", ")} (stub ${status.core.stub})`);

      await check("the form follows the daemon's capability report (TIFF and the note)", async () => {
        await page.eval("window.__x.clickCell(0); window.__x.clickCell(2, {shiftKey: true}); true");
        const phase = await openDialog(page);
        assert(phase === "form", `phase ${phase}`);
        const fmt = await page.q("[...window.__x.dlg().querySelectorAll('.exp-field[data-field=format] option')].map((o) => o.disabled)");
        assert(JSON.stringify(fmt) === JSON.stringify([false, !exporter, !exporter]), `formats ${fmt} with exporter ${exporter}`);
        assert(await page.q(`!!window.__x.dlg().querySelector('.exp-caps') === ${!exporter}`), "note matches");
      });

      await check("JPEG GPU toggle follows the driver, hides for TIFF and can force CPU", async () => {
        const available = (await page.q("window.__x.api('GET', '/api/export/gpu')")).data.available;
        const input = "window.__x.dlg().querySelector('.exp-gpu input')";
        assert(await page.q(`${input}.disabled === ${!available}`), "GPU availability");
        if (exporter) {
          await page.eval("window.__x.set('.exp-field[data-field=format] select', 'tiff8'); true");
          assert(await page.q("window.__x.dlg().querySelector('.exp-gpu').hidden"), "TIFF hides GPU");
          await page.eval("window.__x.set('.exp-field[data-field=format] select', 'jpeg'); true");
        }
        if (available) {
          await page.eval(`if (!${input}.checked) ${input}.click(); ${input}.click(); true`);
          note("GPU available: switched to CPU");
        }
        assert(await page.q(`!${input}.checked`), "CPU only");
      });

      const dest = join(outDir, "a");
      let first = null;
      await check("JPEG end to end: long edge 800, quality 70, sRGB; files on disk at that size; unsupported files skipped", async () => {
        await page.eval(`window.__x.set('.exp-dest', ${JSON.stringify(dest)}); window.__x.set('.exp-field[data-field=format] select', 'jpeg'); window.__x.set('.exp-quality', '70'); window.__x.set('.exp-field[data-field=size] select', 'long_edge'); window.__x.set('.exp-long-edge', '800'); window.__x.set('.exp-field[data-field=on_conflict] select', 'suffix'); true`);
        await pressMod(page, "Enter");
        await page.waitFor("window.__x.phase() === 'result'", {what: "result", timeout: 60000});
        const sent = (await page.q("window.__x.exports().at(-1)")).body;
        const ids = await lib("[...L.selection.ids]");
        assert(JSON.stringify(sent.ids) === JSON.stringify(ids) && sent.quality === 70 && sent.long_edge === 800 && sent.colorspace === "srgb" && sent.format === "jpeg", `request ${JSON.stringify(sent)}`);
        first = await page.q("document.querySelector('.exp-result').dataset.job");
        const job = (await page.q(`window.__x.api('GET', '/api/jobs/${first}')`)).data;
        const r = job.job.result;
        assert(sent.gpu === false && !r.gpu_requested && r.gpu_accelerated === 0, "CPU-only request and result");
        assert(await page.q("document.querySelector('.exp-performance').textContent.includes('CPU-only')"), "actual CPU usage");
        const files = listOut(dest);
        assert(JSON.stringify(files) === JSON.stringify([...r.files].sort()) && r.exported === files.length && r.exported > 0, `on disk ${files} vs ${JSON.stringify(r)}`);
        for (const f of files) {
          const size = jpegSize(readFileSync(join(dest, f)));
          assert(size && Math.max(size.w, size.h) === 800, `${f}: ${JSON.stringify(size)}`);
        }
        const ui = await page.q("(() => { const r = document.querySelector('.exp-result'); return {exported: +r.dataset.exported, skipped: +r.dataset.skipped, groups: [...r.querySelectorAll('.exp-issue')].map((g) => g.dataset.code)}; })()");
        assert(ui.exported === r.exported && ui.skipped === r.skipped.length, `ui ${JSON.stringify(ui)}`);
        if (r.skipped.length) assert(ui.groups.includes("unsupported_file"), "unsupported files listed");
        const warn = job.log.find((l) => l.level === "warn");
        note(`${r.exported} written (${files.join(", ")}), ${r.skipped.length} skipped${warn ? `; log: ${warn.msg}` : ""}`);
        if (shots) await page.screenshot(join(shots, "export-daemon-result.png"));
        await closeDialog(page);
      });

      await check("on_conflict skip into the same folder, for everything the view shows (filter scope)", async () => {
        const count = await lib("L.source.count");
        const before = listOut(dest);
        await openDialog(page);
        await page.eval("window.__x.dlg().querySelector('.exp-scope input[value=filter]').click(); window.__x.set('.exp-field[data-field=on_conflict] select', 'skip'); true");
        await pressMod(page, "Enter");
        await page.waitFor("window.__x.phase() === 'result'", {what: "result", timeout: 120000});
        const sent = (await page.q("window.__x.exports().at(-1)")).body;
        assert("filter" in sent && !("ids" in sent), `request ${JSON.stringify(sent)}`);
        const id = await page.q("document.querySelector('.exp-result').dataset.job");
        const r = (await page.q(`window.__x.api('GET', '/api/jobs/${id}')`)).data.job.result;
        const exists = r.skipped.filter((s) => s.reason === "dest_exists").length;
        assert(exists === before.length, `dest_exists ${exists} vs ${before.length} files there before`);
        assert(r.exported + r.skipped.length + r.failed.length === count, `${JSON.stringify({e: r.exported, s: r.skipped.length, f: r.failed.length})} vs ${count}`);
        assert(listOut(dest).length === before.length + r.exported, "new files only");
        assert(await page.q("[...document.querySelectorAll('.exp-issue')].map((g) => g.dataset.code).includes('dest_exists')"), "dest_exists listed");
        note(`filter "${sent.filter}": ${r.exported} exported, ${r.skipped.length} skipped (${exists} dest_exists)`);
        await closeDialog(page);
      });

      await check("a reload during a running export: the dialog re-attaches; cancel (asked first) leaves a partial result", async () => {
        await openDialog(page);
        await page.eval(`window.__x.dlg().querySelector('.exp-scope input[value=filter]').click(); window.__x.set('.exp-dest', ${JSON.stringify(join(outDir, "full"))}); window.__x.set('.exp-field[data-field=size] select', 'full'); window.__x.set('.exp-quality', '95'); true`);
        await pressMod(page, "Enter");
        await page.waitFor("window.__x.phase() === 'progress'", {what: "progress"});
        const id = await page.q("document.querySelector('.exp-progress').dataset.job");
        await page.eval("location.reload(); true");
        await reinstall(page, "!!document.querySelector('.lib[data-ready]') && !!globalThis.okphotosLibrary");
        const phase = await openDialog(page);
        // The job may end between the reload and the dialog opening (a loaded machine, or a
        // faster exporter): then the result is right, and it is the result of this job.
        const state_ = (await page.q(`window.__x.api('GET', '/api/jobs/${id}')`)).data.job.state;
        if (phase === "progress" || state_ === "running" || state_ === "queued") {
          assert(phase === "progress" && await page.q(`document.querySelector('.exp-progress').dataset.job === ${JSON.stringify(id)}`), `re-attached: ${phase}`);
          // Let a few files be written first (full-size renders of the synthetic chart).
          await page.waitFor("+document.querySelector('.exp-progress')?.dataset.done >= 3 || window.__x.phase() === 'result'", {what: "some progress", timeout: 90000});
          if (await page.q("window.__x.phase() === 'progress'")) {
            await page.eval("document.querySelector('.exp-cancel')?.click(); true");
            await page.waitFor("!!document.querySelector('dialog.size-sm[open]') || window.__x.phase() === 'result'", {what: "confirmation"});
            if (await page.q("!!document.querySelector('dialog.size-sm[open]')")) await pressMod(page, "Enter");
            await page.waitFor("window.__x.phase() === 'result'", {what: "ended", timeout: 60000});
          }
          const r = await page.q("(() => { const r = document.querySelector('.exp-result'); return {state: r.dataset.state, exported: +r.dataset.exported}; })()");
          assert(r.state === "cancelled" || r.state === "done", `ended ${JSON.stringify(r)}`);
          assert(listOut(join(outDir, "full")).filter((f) => !f.startsWith(".")).length === r.exported, "files written match the partial result");
          assert(listOut(join(outDir, "full")).every((f) => !f.startsWith(".okp-export-")), "no temporary file left");
          note(`${r.state} with ${r.exported} written`);
        } else {
          assert(phase === "result" && await page.q(`document.querySelector('.exp-result').dataset.job === ${JSON.stringify(id)}`), `the export ended (${state_}) before the dialog opened; phase ${phase}`);
          note("the export ended before the page came back: the result was shown instead (re-attach to a running job not exercised)");
        }
        await closeDialog(page);
      });

      await check("TIFF follows the capability report: without the exporter the daemon's not_implemented is shown", async () => {
        const ids = await lib("L.source.ids.slice(0, 1)");
        const id = (await page.q(`window.__x.api('POST', '/api/export', {ids: ${JSON.stringify(ids)}, dest: ${JSON.stringify(join(outDir, "tiff"))}, format: 'tiff8'})`)).data.job_id;
        await page.eval(`window.__x.remember(${JSON.stringify(id)}, ${JSON.stringify(join(outDir, "tiff"))}, 1)`);
        await page.waitFor(`window.__x.api('GET', '/api/jobs/${id}').then((r) => ['done', 'failed', 'cancelled'].includes(r.data.job.state))`, {what: "tiff job", timeout: 60000});
        const phase = await openDialog(page);
        assert(phase === "result", `phase ${phase}`);
        const r = await page.q("(() => { const r = document.querySelector('.exp-result'); return {exported: +r.dataset.exported, failed: +r.dataset.failed, codes: [...r.querySelectorAll('.exp-issue')].map((g) => g.dataset.code)}; })()");
        if (exporter) assert(r.exported === 1, `tiff with the exporter: ${JSON.stringify(r)}`);
        else assert(r.failed === 1 && r.codes.includes("not_implemented"), `tiff without the exporter: ${JSON.stringify(r)}`);
        note(`tiff: ${JSON.stringify(r)}`);
        await closeDialog(page);
      });

      await check("Activity on the daemon lists the exports", async () => {
        await page.eval("location.hash = '#settings/activity'; true");
        await page.waitFor("[...document.querySelectorAll('.activity-job strong')].filter((n) => n.textContent === 'Export').length >= 4", {what: "export rows", timeout: 15000});
      });
    }

    await check("daemon pass: no exceptions, console errors or CSP violations", async () => {
      const p = await problems(page);
      assert(!p.length, p.join("\n"));
    });
  }
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.stack || err.message}`);
} finally {
  if (browser) await browser.close().catch(() => {});
  daemon.kill("SIGTERM");
  await new Promise((r) => { const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000); daemon.once("exit", () => { clearTimeout(t); r(); }); });
  rmSync(scratch, {recursive: true, force: true});
}
console.log(`export smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
