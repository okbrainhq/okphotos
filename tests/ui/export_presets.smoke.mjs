// tests/ui/export_presets.smoke.mjs - end-to-end browser verification of saved export presets,
// Lightroom-like naming with live preview, ask-for-destination-folder-every-time (no cache),
// and Library multi-selection > right-click > Export > preset > direct export without reopening
// the Export dialog, against the real daemon (?mock=0) on isolated scratch fixtures.
//
//   node tests/ui/export_presets.smoke.mjs --daemon build/okphotosd [--chrome PATH]
import {spawn, execFileSync} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync, readdirSync, existsSync, writeFileSync} from "node:fs";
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
if (!chrome) {
  console.log("export presets smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}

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

const freePort = () => new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });
const scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-export-presets-"));
const state = join(scratch, "state");
const cache = join(scratch, "cache");
const scratchHome = join(scratch, "home");
const askedDir = join(scratchHome, "asked-1");
const fixedDir = join(scratchHome, "fixed-out");
mkdirSync(askedDir, {recursive: true});

function findGo() {
  const list = [process.env.GO, ...String(process.env.PATH || "").split(":").map((d) => join(d, "go")),
    "/opt/homebrew/bin/go", "/usr/local/go/bin/go", "/usr/local/bin/go", join(homedir(), ".local/go/bin/go"), join(homedir(), ".local/bin/go")];
  return list.find((p) => p && existsSync(p)) || null;
}

const go = findGo();
if (!go) {
  console.log("export presets smoke: SKIPPED: no Go toolchain found to seed isolated library");
  rmSync(scratch, {recursive: true, force: true});
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
const seedBin = join(scratch, "seedlib");
const cgoEnv = {
  ...process.env,
  CGO_ENABLED: "1",
  CGO_CFLAGS: process.env.CGO_CFLAGS || `-g -O2 -I${join(repo, "core", "include")}`,
  CGO_LDFLAGS: process.env.CGO_LDFLAGS || `-L${join(repo, "build")}${process.platform === "darwin" ? " -framework Metal -framework Foundation" : ""}`,
};
execFileSync(go, ["build", "-o", seedBin, "./tests/ui/seedlib"], {cwd: repo, env: cgoEnv, stdio: ["ignore", "pipe", "pipe"]});
execFileSync(seedBin, ["-state", state, "-cache", cache, "-assets", "24", "-seed", "2"], {stdio: ["ignore", "pipe", "pipe"]});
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
}), "utf8");

const port = await freePort();
// Isolate HOME for the daemon so GET /api/fs/list defaults into scratchHome (never touches live user home).
const daemon = spawn(daemonPath, ["--state", state, "--cache", cache, "--port", String(port)], {
  env: {...process.env, HOME: scratchHome},
  stdio: ["ignore", "pipe", "pipe"],
});
let daemonLog = "";
daemon.stdout.on("data", (d) => { daemonLog += d; });
daemon.stderr.on("data", (d) => { daemonLog += d; });
const base = `http://127.0.0.1:${port}`;
let browser = null;
const killAll = () => { try { daemon.kill("SIGKILL"); } catch { /* gone */ } };
process.on("exit", killAll);

const listOut = (d) => (existsSync(d) ? readdirSync(d).sort() : []);

const HELPERS = `(() => {
  window.__ep = {
    L: () => globalThis.okphotosLibrary,
    dlg: () => document.querySelector('dialog.exp-dialog[open]'),
    folderDlg: () => document.querySelector('dialog.exp-folder-dialog[open]'),
    set(sel, value) {
      const n = document.querySelector('dialog.exp-dialog[open] ' + sel);
      if (!n) throw new Error('missing ' + sel);
      n.value = value;
      n.dispatchEvent(new Event('input', {bubbles: true}));
      n.dispatchEvent(new Event('change', {bubbles: true}));
      return true;
    },
    clickCell(id, opts = {}) {
      const L = globalThis.okphotosLibrary;
      const idx = L.source.indexOf(id);
      if (!L.grid.cellFor(id)) L.grid.scrollToIndex(idx);
      const c = L.grid.cellFor(id);
      c.querySelector('.lib-cell-img').dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true, ...opts}));
      return id;
    },
    rightClickCell(id) {
      const L = globalThis.okphotosLibrary;
      const idx = L.source.indexOf(id);
      if (!L.grid.cellFor(id)) L.grid.scrollToIndex(idx);
      const c = L.grid.cellFor(id);
      const r = c.getBoundingClientRect();
      c.dispatchEvent(new MouseEvent('contextmenu', {bubbles: true, cancelable: true, clientX: r.left + 20, clientY: r.top + 20}));
      return id;
    },
    async api(method, path, body) {
      const r = await fetch(path, {method, headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: body === undefined ? undefined : JSON.stringify(body)});
      return {status: r.status, data: await r.json()};
    },
  };
  return true;
})()`;

const pressMod = (page, key, extra = []) => page.press(key, {mods: [MOD, ...extra]});

async function openExportDialog(page) {
  await page.eval("document.activeElement?.blur?.(); true");
  await pressMod(page, "E", ["Shift"]);
  await page.waitFor("!!window.__ep.dlg() && window.__ep.dlg().dataset.phase === 'form'", {what: "export form", timeout: 15000});
}
async function closeExportDialog(page) {
  await page.press("Escape");
  await page.waitFor("!window.__ep.dlg()", {what: "export closed", timeout: 10000});
}

async function waitJobsDone(page, expectedCount) {
  await page.waitFor(`window.__ep.api('GET', '/api/jobs?kind=export&limit=20').then((r) => r.data.jobs.length >= ${expectedCount} && r.data.jobs.every((j) => ['done','failed','cancelled'].includes(j.state)))`, {what: `>= ${expectedCount} export jobs done`, timeout: 60000});
  return page.q("window.__ep.api('GET', '/api/jobs?kind=export&limit=20').then((r) => r.data.jobs)");
}

try {
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* wait */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
    await sleep(100);
  }
  browser = await launch(chrome);
  console.log(`export presets smoke: real daemon (${base}/?mock=0)`);

  const page = await browser.newPage();
  await page.setViewport(1440, 900);
  await page.goto(`${base}/?mock=0#library/grid`);
  await page.waitFor("!!document.querySelector('.lib[data-ready]') && !!globalThis.okphotosLibrary", {what: "library ready", timeout: 30000});
  await page.eval(HELPERS);
  page.q = (expr) => page.eval(`(async () => { return ${expr}; })()`);

  // Pick 4 developable RAW photos from the seeded library.
  const rawIds = await page.q(`(() => {
    const L = window.__ep.L();
    return L.source.ids.filter((id) => L.source.get(id)?.develop?.ok).slice(0, 4);
  })()`);
  assert(rawIds.length === 4, `need 4 developable RAWs, got ${rawIds}`);

  await check("Export UI: create preset with naming tokens + preview + ask_dest, update it, and verify persistence across reload", async () => {
    await page.eval(`window.__ep.clickCell(${rawIds[0]}); true`);
    await openExportDialog(page);

    // Enable ask_dest -> dest input becomes disabled & cleared.
    await page.eval("window.__ep.dlg().querySelector('.exp-ask-dest input').click(); true");
    assert(await page.q("window.__ep.dlg().querySelector('.exp-dest').disabled === true"), "dest input disabled when ask_dest checked");

    // Build Lightroom-like naming template via token controls + custom text + sequence.
    await page.eval("window.__ep.set('.exp-naming-template', ''); true");
    await page.eval("[...window.__ep.dlg().querySelectorAll('.exp-token-btn')].find((b) => b.textContent.includes('Date')).click(); true");
    await page.eval("window.__ep.set('.exp-naming-template', window.__ep.dlg().querySelector('.exp-naming-template').value + '_'); true");
    await page.eval("[...window.__ep.dlg().querySelectorAll('.exp-token-btn')].find((b) => b.textContent.includes('Custom text')).click(); true");
    await page.eval("window.__ep.set('.exp-naming-template', window.__ep.dlg().querySelector('.exp-naming-template').value + '_'); true");
    await page.eval("[...window.__ep.dlg().querySelectorAll('.exp-token-btn')].find((b) => b.textContent.includes('Sequence')).click(); true");
    await page.eval("window.__ep.set('.exp-naming-custom', 'Kyoto'); window.__ep.set('.exp-naming-seq-start', '1'); window.__ep.set('.exp-naming-seq-pad', '3'); true");
    await page.eval("window.__ep.set('.exp-field[data-field=size] select', 'long_edge'); window.__ep.set('.exp-long-edge', '400'); window.__ep.set('.exp-quality', '82'); true");

    const preview1 = await page.q("window.__ep.dlg().querySelector('.exp-preview-names')?.textContent || ''");
    assert(/\d{4}-\d{2}-\d{2}_Kyoto_001\.jpg/.test(preview1), `unexpected naming preview: ${preview1}`);

    // Save new preset.
    await page.eval("window.__ep.dlg().querySelector('.exp-preset-save').click(); true");
    await page.waitFor("!!document.querySelector('dialog.size-sm[open] input')", {what: "preset name prompt"});
    await page.type("Web Ask");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog.size-sm[open]')", {what: "prompt closed"});
    await page.waitFor("window.__ep.dlg().querySelector('.exp-preset-select').selectedOptions[0]?.textContent.includes('Web Ask')", {what: "preset selected"});

    // Update the selected preset.
    await page.eval("window.__ep.set('.exp-naming-custom', 'Client'); window.__ep.set('.exp-quality', '75'); true");
    const preview2 = await page.q("window.__ep.dlg().querySelector('.exp-preview-names')?.textContent || ''");
    assert(/\d{4}-\d{2}-\d{2}_Client_001\.jpg/.test(preview2), `updated preview: ${preview2}`);
    await page.eval("window.__ep.dlg().querySelector('.exp-preset-update').click(); true");
    await page.waitFor("window.__ep.api('GET', '/api/export/presets').then((r) => r.data.presets.some((p) => p.name === 'Web Ask' && p.quality === 75 && p.naming.custom_text === 'Client'))", {what: "preset updated on backend"});

    // Save a second preset with fixed external folder (ask_dest = false).
    await page.eval("window.__ep.dlg().querySelector('.exp-ask-dest input').click(); true");
    await page.eval(`window.__ep.set('.exp-dest', ${JSON.stringify(fixedDir)}); window.__ep.set('.exp-naming-template', '{original}_{seq:2}'); window.__ep.set('.exp-naming-custom', ''); true`);
    await page.eval("window.__ep.dlg().querySelector('.exp-preset-save').click(); true");
    await page.waitFor("!!document.querySelector('dialog.size-sm[open] input')", {what: "second preset prompt"});
    await page.type("Fixed Folder");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog.size-sm[open]')", {what: "second prompt closed"});
    await closeExportDialog(page);

    // Reload page and confirm presets persisted on backend with no dest cached on ask_dest and no photo IDs.
    await page.eval("location.reload(); true");
    await page.waitFor("!!document.querySelector('.lib[data-ready]') && !!globalThis.okphotosLibrary", {what: "ready after reload", timeout: 30000});
    await page.eval(HELPERS);
    const saved = (await page.q("window.__ep.api('GET', '/api/export/presets')")).data.presets;
    assert(saved.length === 2, `expected 2 persisted presets, got ${JSON.stringify(saved)}`);
    const webAsk = saved.find((p) => p.name === "Web Ask");
    assert(webAsk && webAsk.ask_dest === true && webAsk.dest === "" && !("ids" in webAsk) && !("filter" in webAsk), `bad Web Ask: ${JSON.stringify(webAsk)}`);
  });

  await check("Library multi-selection > right-click > Export > ask preset > Cancel: no writes, no jobs, no export dialog", async () => {
    const sel = rawIds.slice(0, 3);
    await page.eval(`window.__ep.clickCell(${sel[0]}); window.__ep.clickCell(${sel[1]}, {${process.platform === "darwin" ? "metaKey" : "ctrlKey"}: true}); window.__ep.clickCell(${sel[2]}, {${process.platform === "darwin" ? "metaKey" : "ctrlKey"}: true}); true`);
    assert(await page.q("window.__ep.L().selection.size === 3"), "3 photos selected");

    // Right-click one of the selected photos: multi-selection must be preserved.
    await page.eval(`window.__ep.rightClickCell(${sel[1]}); true`);
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "photo context menu"});
    assert(await page.q("window.__ep.L().selection.size === 3"), "multi-selection preserved on right-click");

    // Open Export submenu and click 'Web Ask'.
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-preset-name=\"Web Ask\"]')", {what: "Web Ask in submenu"});
    await page.eval("document.querySelector('.context-submenu [data-export-preset-name=\"Web Ask\"]').click(); true");

    // Folder picker opens directly (NOT the Export dialog) at scratchHome.
    await page.waitFor("!!window.__ep.folderDlg() && window.__ep.folderDlg().querySelector('.exp-dirlist')?.dataset.path?.endsWith('home')", {what: "folder picker opened at default home"});
    assert(await page.q("!window.__ep.dlg()"), "Export dialog must not open");

    // Cancel folder picker -> zero jobs and zero files written.
    await page.press("Escape");
    await page.waitFor("!window.__ep.folderDlg()", {what: "folder picker closed"});
    await sleep(250);
    const jobs = (await page.q("window.__ep.api('GET', '/api/jobs?kind=export')")).data.jobs;
    assert(jobs.length === 0, `cancel started unexpected job: ${JSON.stringify(jobs)}`);
    assert(listOut(askedDir).length === 0, "cancel wrote unexpected files");
    assert(await page.q("!window.__ep.dlg()"), "Export dialog still closed");
  });

  await check("Library multi-selection > right-click > Export > ask preset > pick folder > direct export without reopening dialog & no dest cache", async () => {
    const sel = rawIds.slice(0, 3);
    await page.eval(`window.__ep.rightClickCell(${sel[0]}); true`);
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "photo context menu"});
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-preset-name=\"Web Ask\"]')", {what: "Web Ask in submenu"});
    await page.eval("document.querySelector('.context-submenu [data-export-preset-name=\"Web Ask\"]').click(); true");

    await page.waitFor("!!window.__ep.folderDlg() && !!window.__ep.folderDlg().querySelector('.exp-dir')", {what: "folder picker rows"});
    // Double-click 'asked-1' to enter it, then click 'Choose this folder'.
    await page.eval("const row = [...window.__ep.folderDlg().querySelectorAll('.exp-dir')].find((r) => r.textContent.includes('asked-1')); row.dispatchEvent(new MouseEvent('dblclick', {bubbles: true})); true");
    await page.waitFor("window.__ep.folderDlg().querySelector('.exp-dirlist')?.dataset.path?.endsWith('asked-1')", {what: "entered asked-1"});
    await page.eval("window.__ep.folderDlg().querySelector('button.primary').click(); true");
    await page.waitFor("!window.__ep.folderDlg()", {what: "folder picker closed"});
    assert(await page.q("!window.__ep.dlg()"), "Export dialog must NOT reopen after direct preset export");

    const jobs = await waitJobsDone(page, 1);
    const job = jobs[0];
    assert(job.state === "done" && job.result.exported === 3, `expected 3 exported, got ${JSON.stringify(job)}`);
    const files = listOut(askedDir);
    assert(files.length === 3, `expected 3 files on disk, got ${JSON.stringify(files)}`);
    assert(/^\d{4}-\d{2}-\d{2}_Client_001\.jpg$/.test(files[0]), `file 1: ${files[0]}`);
    assert(/^\d{4}-\d{2}-\d{2}_Client_002\.jpg$/.test(files[1]), `file 2: ${files[1]}`);
    assert(/^\d{4}-\d{2}-\d{2}_Client_003\.jpg$/.test(files[2]), `file 3: ${files[2]}`);

    // Destination was NOT cached in settings or on the preset, and next ask starts at home again.
    const savedSettings = await page.q("localStorage.getItem('okphotos.export.settings') || ''");
    assert(!savedSettings.includes("asked-1"), `ask destination leaked into settings: ${savedSettings}`);

    await page.eval(`window.__ep.rightClickCell(${sel[0]}); true`);
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "context menu 2"});
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-preset-name=\"Web Ask\"]')", {what: "Web Ask 2"});
    await page.eval("document.querySelector('.context-submenu [data-export-preset-name=\"Web Ask\"]').click(); true");
    await page.waitFor("!!window.__ep.folderDlg() && window.__ep.folderDlg().querySelector('.exp-dirlist')?.dataset.path?.endsWith('home')", {what: "second ask starts at home, not cached asked-1"});
    await page.press("Escape");
    await page.waitFor("!window.__ep.folderDlg()", {what: "second ask cancelled"});
    await sleep(200);
    assert((await page.q("window.__ep.api('GET', '/api/jobs?kind=export')")).data.jobs.length === 1, "second cancel created no job");
  });

  await check("Right-click unselected photo > Fixed Folder preset: exports only that photo directly with collision safety", async () => {
    const fourth = rawIds[3];
    await page.eval(`window.__ep.rightClickCell(${fourth}); true`);
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "context menu on unselected"});
    assert(await page.q(`window.__ep.L().selection.size === 1 && window.__ep.L().selection.has(${fourth})`), "right-click unselected photo selects only that photo");

    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-preset-name=\"Fixed Folder\"]')", {what: "Fixed Folder in submenu"});
    await page.eval("document.querySelector('.context-submenu [data-export-preset-name=\"Fixed Folder\"]').click(); true");

    // No folder picker, no Export dialog.
    await sleep(150);
    assert(await page.q("!window.__ep.folderDlg() && !window.__ep.dlg()"), "no folder picker or export dialog for fixed preset");
    await waitJobsDone(page, 2);
    const firstFiles = listOut(fixedDir);
    assert(firstFiles.length === 1 && /_01\.jpg$/.test(firstFiles[0]), `fixed export 1: ${JSON.stringify(firstFiles)}`);

    // Repeat fixed preset -> collision safety adds -2 suffix.
    await page.eval(`window.__ep.rightClickCell(${fourth}); true`);
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "context menu repeat"});
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-preset-name=\"Fixed Folder\"]')", {what: "Fixed Folder repeat"});
    await page.eval("document.querySelector('.context-submenu [data-export-preset-name=\"Fixed Folder\"]').click(); true");
    await waitJobsDone(page, 3);
    const secondFiles = listOut(fixedDir);
    assert(secondFiles.length === 2 && secondFiles.some((f) => /_01-2\.jpg$/.test(f)), `collision suffix: ${JSON.stringify(secondFiles)}`);
  });

  await check("Export UI: remove preset deletes it from UI and backend", async () => {
    // Reopening Export dialog after direct exports may show recent unseen result; click 'New export…' if so.
    await page.eval("document.activeElement?.blur?.(); true");
    await pressMod(page, "E", ["Shift"]);
    await page.waitFor("!!window.__ep.dlg() && window.__ep.dlg().dataset.phase !== 'loading'", {what: "export dialog open"});
    if (await page.q("window.__ep.dlg().dataset.phase !== 'form'")) {
      await page.eval("window.__ep.dlg().querySelector('.exp-new').click(); true");
      await page.waitFor("window.__ep.dlg().dataset.phase === 'form'", {what: "form view"});
    }
    const webId = await page.q("[...window.__ep.dlg().querySelectorAll('.exp-preset-select option')].find((o) => o.textContent.includes('Web Ask'))?.value");
    assert(webId, "Web Ask option present");
    await page.eval(`window.__ep.set('.exp-preset-select', ${JSON.stringify(webId)}); true`);
    await page.eval("window.__ep.dlg().querySelector('.exp-preset-delete').click(); true");
    await page.waitFor("!!document.querySelector('dialog.size-sm[open] button.destructive')", {what: "delete confirm"});
    await page.eval("document.querySelector('dialog.size-sm[open] button.destructive').click(); true");
    await page.waitFor("!document.querySelector('dialog.size-sm[open]')", {what: "delete confirm closed"});
    await page.waitFor("window.__ep.api('GET', '/api/export/presets').then((r) => !r.data.presets.some((p) => p.name === 'Web Ask'))", {what: "preset removed on backend"});
    await closeExportDialog(page);
  });

  await check("no page exceptions, console errors or CSP violations", async () => {
    const probs = [...page.problems.map((x) => `${x.kind}: ${x.text}`), ...(await page.eval("window.__csp || []")).map((c) => `csp: ${c}`)];
    assert(!probs.length, probs.join("\n"));
  });
} finally {
  if (browser) await browser.close().catch(() => {});
  killAll();
  rmSync(scratch, {recursive: true, force: true});
}

console.log(`export presets smoke: ${passed} passed, ${failures.length} failed`);
if (failures.length) process.exit(1);
