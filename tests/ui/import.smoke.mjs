// tests/ui/import.smoke.mjs - browser pass over the Import module (WP-D4), headless Chromium
// through the DevTools protocol (tests/ui/lib/cdp.mjs), against the in-browser mock (?mock=1),
// plus a mount check against the daemon (?mock=0), whose import endpoints belong to WP-C4.
//
//   node tests/ui/import.smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR]
//   node tests/ui/import.smoke.mjs --base http://127.0.0.1:PORT   (a server of the static UI; no daemon pass)
//
// Covers: the whole flow from a typed path and from a shortcut to the Library grid with real key
// presses only; a scan with duplicates, damaged files and collisions (counts, badges, filters,
// damaged-file report); deselect per file, per folder, all and none, checked against the job
// result; progress, the back-pressure pause and its reason, cancel with confirmation, a failed
// import, a reload during an import; add in place; a 10,000-file scan result scrolled with a
// bounded DOM (measured); the cheat sheet; and no exceptions, console errors or CSP violations.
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
  console.log("import smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
if (shots) mkdirSync(shots, {recursive: true});

const BUDGET = {longFrameMs: 50, cells: 160};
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
const note = (s) => console.log(`       ${s}`);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const MOD = process.platform === "darwin" ? "Meta" : "Control";

let daemon = null;
let scratch = null;
let base = args.base || null;
let daemonLog = "";
if (!base) {
  scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-imp-"));
  const port = await freePort();
  daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
  daemon.stdout.on("data", (d) => { daemonLog += d; });
  daemon.stderr.on("data", (d) => { daemonLog += d; });
  base = `http://127.0.0.1:${port}`;
}
let browser = null;

// In-page helpers, installed after each load.
const HELPERS = `(() => {
  const I = () => globalThis.okphotosImport;
  window.__imp = {
    I,
    ready: () => !!I() && !!document.querySelector('.imp')?.dataset.ready,
    focus: () => { const a = document.activeElement; return a ? (a.className || a.tagName).toString() : ''; },
    totals: () => I().sel.totals(),
    view: () => I().grid.count,
    cells: () => [...document.querySelectorAll('.imp-cell:not([hidden])')].map((c) => ({status: c.dataset.status, rel: c.dataset.rel, badge: c.querySelector('.imp-badge').hidden ? '' : c.querySelector('.imp-badge').textContent, name: c.querySelector('.imp-name').textContent, selected: c.getAttribute('aria-selected')})),
    async api(method, path, body) {
      const r = await okphotosMock.fetch(path, {method, headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: body ? JSON.stringify(body) : undefined});
      return r.json();
    },
    importer: () => okphotosMock.control.state.importer,
    async scroll(frames, step) {
      const g = document.querySelector('.imp-grid');
      const times = [];
      const cells = [];
      let long = 0, longMax = 0, obs = null;
      try { obs = new PerformanceObserver((l) => { for (const e of l.getEntries()) { long++; longMax = Math.max(longMax, e.duration); } }); obs.observe({type: 'longtask'}); } catch { obs = null; }
      let last = performance.now();
      for (let i = 0; i < frames; i++) {
        await new Promise((r) => requestAnimationFrame(r));
        const now = performance.now();
        times.push(now - last);
        last = now;
        g.scrollTop = typeof step === 'function' ? step(i, g) : g.scrollTop + step;
        cells.push(g.querySelectorAll('.imp-cell').length);
      }
      await new Promise((r) => setTimeout(r, 60));
      obs?.disconnect();
      times.shift();
      const sorted = [...times].sort((a, b) => a - b);
      return {frames: times.length, max: sorted.at(-1), p95: sorted[Math.floor(sorted.length * 0.95)], median: sorted[Math.floor(sorted.length / 2)], long, longMax, cellsMax: Math.max(...cells), height: g.scrollHeight};
    },
  };
  return true;
})()`;

async function openImport(page, url) {
  await page.goto(url);
  await page.waitFor("document.documentElement.dataset.backend === 'mock' && !!globalThis.okphotosImport && !!document.querySelector('.imp')?.dataset.ready", {timeout: 30000, what: "import ready"});
  await page.eval(HELPERS);
}
const ctrl = (page, key, extra = []) => page.press(key, {mods: [MOD, ...extra]});
const shiftDigit = (page, n) => page.press("!@#$%"[n - 1], {code: `Digit${n}`, mods: ["Shift"]});

try {
  if (daemon) {
    const end = Date.now() + 15000;
    for (;;) {
      try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
      if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
      await sleep(100);
    }
  }
  browser = await launch(chrome);
  const page = await browser.newPage();
  await page.setViewport(1440, 900);
  const problemsOf = async (p) => [...p.problems.map((x) => `${x.kind}: ${x.text}`), ...(await p.eval("window.__csp || []")).map((c) => `csp: ${c}`)];
  const imp = (expr) => page.eval(`(async () => { const T = window.__imp, I = T.I(); return ${expr}; })()`);
  const waitImp = (expr, opts = {}) => page.waitFor(`(() => { const T = window.__imp, I = T && T.I(); return !!I && (${expr}); })()`, {what: expr, ...opts});

  const URL1 = `${base}/?mock=1&mock_assets=3000&mock_speed=1#import`;
  console.log(`import smoke: mock pass (${URL1})`);
  await openImport(page, URL1);

  await check("mounted drives and cards disappear and reappear while Import stays open", async () => {
    // Temporarily hide both removable volumes from the mock endpoint, not the UI.
    try {
      await imp(`(() => {
        const home = I.src.shortcuts.find(s => s.kind === 'home');
        T.importer().sources = () => ({sources: [home]});
        I.src.shortcutList.querySelector('[data-kind=home]').focus();
      })()`);
      await waitImp("I.src.shortcutList.querySelectorAll('.imp-shortcut').length === 1", {timeout: 3000, what: "unmounted shortcuts removed"});
      assert(await imp("document.activeElement.dataset.kind === 'home'"), "Home keeps focus after removal");
    } finally {
      await imp("delete T.importer().sources");
    }
    await waitImp("I.src.shortcutList.querySelector('[data-kind=card] kbd')?.textContent === '1' && I.src.shortcutList.querySelector('[data-kind=drive] kbd')?.textContent === '2'", {timeout: 3000, what: "card and drive mounted with shortcut keys"});
    assert(await imp("document.activeElement.dataset.kind === 'home' && !I.src.chosen && !I.src.input.value"), "mounting preserves focus and does not choose a source");
    await imp("I.src.list.focus()");
  });

  let destFolderId = null;
  await check("keyboard only: typed path → destination → scan → deselect → import → Library grid", async () => {
    assert(/imp-dirlist/.test(await imp("T.focus()")), `the folder list has the focus at start (${await imp("T.focus()")})`);
    await page.press("s");
    assert(/imp-path/.test(await imp("T.focus()")), "S focuses the path field");
    // The endpoint's validation errors show under the field.
    await page.type("/media/mock/NOPE");
    await page.press("Enter");
    await page.waitFor("/\\/media\\/mock\\/NOPE does not exist/.test(document.querySelector('.imp-field-error').textContent) && !document.querySelector('.imp-field-error').hidden", {what: "fs_not_found inline"});
    await ctrl(page, "a");
    await page.type("media/mock");
    await page.press("Enter");
    await page.waitFor("/Not an absolute path/.test(document.querySelector('.imp-field-error').textContent)", {what: "relative path inline"});
    await ctrl(page, "a");
    await page.type("/media/mock/CARD/DCIM/101MOCK");
    await page.press("Enter");
    await waitImp("I.src.chosen === '/media/mock/CARD/DCIM/101MOCK'");
    await waitImp("/imp-dest/.test(T.focus())", {what: "Enter moves on to the destination"});
    assert(await imp("I.dest.value") === "101MOCK", `suggested destination ${await imp("I.dest.value")}`);
    await page.type("Keyboard/A7C");
    await waitImp("I.dest.value === 'Keyboard/A7C'");
    assert(/New folder/.test(await page.eval("document.querySelector('.imp-dest-info').textContent")), "a new folder is announced");
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'review' && I.items.complete", {timeout: 15000});
    const c = await imp("I.scan.counts");
    assert(c.total === 48 && c.new === 48, `counts ${JSON.stringify(c)}`);
    assert(/imp-grid/.test(await imp("T.focus()")), "the grid has the focus after the scan");
    await page.press("ArrowRight");
    await page.press("ArrowRight");
    await page.press(" ");
    const t = await imp("T.totals()");
    assert(t.files === 47 && t.excluded === 1, `after Space: ${JSON.stringify(t)}`);
    const excluded = await imp("I.sel.excludeList()");
    assert(excluded.length === 1 && excluded[0] === "A7C_90002.ARW", `exclude ${excluded}`);
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'done' && I.importJob.state === 'done'", {timeout: 20000});
    const r = await imp("I.importJob.result");
    assert(r.imported === 47 && r.excluded === 1, `result ${JSON.stringify(r)}`);
    destFolderId = r.dest_folder_id;
    if (shots) await page.screenshot(join(shots, "import-done.png"));
    await page.press("g");
    await page.waitFor(`location.hash.startsWith('#library') && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready && okphotosLibrary.state.folder === ${destFolderId}`, {timeout: 20000, what: "the Library grid on the destination folder"});
    const f = await page.eval(`(async () => (await window.__imp.api('GET', '/api/folders')).folders.find((x) => x.id === ${destFolderId}))()`);
    assert(f && f.path === "Keyboard/A7C" && f.count_recursive === 47, `folder ${JSON.stringify(f)}`);
    await page.waitFor("document.querySelectorAll('.lib-cell:not([hidden])').length > 0", {what: "grid cells"});
    note(`Library grid opened on folder ${f.path} (id ${f.id}, ${f.count_recursive} photos)`);
  });

  await check("from a shortcut: duplicates, damaged files and collisions show the right counts and badges", async () => {
    await ctrl(page, "I", ["Shift"]);
    await waitImp("I.phase === 'done'", {what: "the last result after coming back"});
    await page.eval(HELPERS);
    await page.press("n");
    await waitImp("I.phase === 'setup' && /imp-dirlist/.test(T.focus())");
    await page.press("1");
    await waitImp("I.src.chosen === '/media/mock/CARD' && /imp-dirlist/.test(T.focus())", {what: "shortcut 1 opens the card"});
    await page.press("f");
    await page.type("Card 2026");
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'review' && I.items.complete", {timeout: 15000});
    const c = await imp("I.scan.counts");
    assert(JSON.stringify(c) === JSON.stringify({total: 170, new: 118, duplicate: 47, damaged: 4, collision: 1}), `counts ${JSON.stringify(c)}`);
    assert(await imp("I.scan.ignored") === 13, "13 ignored (._* and .DS_Store)");
    const chips = await page.eval("Object.fromEntries([...document.querySelectorAll('.imp-count')].map((b) => [b.dataset.count, b.querySelector('strong').textContent]))");
    assert(chips.duplicate === "47" && chips.damaged === "4" && chips.collision === "1" && chips.ignored === "13", `chips ${JSON.stringify(chips)}`);
    const kinds = await page.eval("({...document.querySelector('.imp-kinds').dataset})");
    assert(kinds.raw === "161" && kinds.jpeg === "8" && kinds.other === "1", `kinds ${JSON.stringify(kinds)}`);
    // Filters and badges.
    await shiftDigit(page, 3);
    await waitImp("I.filter === 'duplicate' && T.view() === 47");
    let cells = await imp("T.cells()");
    assert(cells.length && cells.every((x) => x.status === "duplicate" && x.badge === "DUP" && x.selected === "false"), `duplicate cells ${JSON.stringify(cells.slice(0, 2))}`);
    const dupNote = await page.eval("document.querySelector('.imp-dup-note')?.textContent || ''");
    assert(/47 duplicates already in the library are skipped/.test(dupNote), `duplicates say why: ${dupNote}`);
    await shiftDigit(page, 4);
    await waitImp("I.filter === 'damaged' && T.view() === 4");
    cells = await imp("T.cells()");
    assert(cells.filter((x) => x.status === "empty" && x.badge === "EMPTY").length === 1 && cells.filter((x) => x.status === "truncated" && x.badge === "TRUNC").length === 3, `damaged cells ${JSON.stringify(cells)}`);
    await shiftDigit(page, 5);
    await waitImp("I.filter === 'collision' && T.view() === 1");
    cells = await imp("T.cells()");
    assert(cells[0].badge === "RENAMED" && cells[0].name === "lq2_90002.dng → lq2_90002-2.dng", `collision cell ${JSON.stringify(cells[0])}`);
    await shiftDigit(page, 1);
    await waitImp("I.filter === 'all' && T.view() === 170");
    // The damaged-file report.
    await page.press("D", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.imp-report-dialog[open]')");
    const rep = await page.eval("({rows: document.querySelectorAll('.imp-report-table tbody tr').length, text: document.querySelector('.imp-report-text').value})");
    assert(rep.rows === 4 && rep.text.split("\n").length === 5 && /LQ2_90031\.DNG\tempty/.test(rep.text), `report ${JSON.stringify(rep)}`);
    await page.click("dialog.imp-report-dialog .dialog-footer button");
    await page.waitFor("/Copied|Selected/.test(document.querySelector('.imp-report-status').textContent)", {what: "copy feedback"});
    if (shots) await page.screenshot(join(shots, "import-report.png"));
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.imp-report-dialog')");
    if (shots) await page.screenshot(join(shots, "import-review.png"));
  });

  let expectExcluded = 0;
  let expectFiles = 0;
  await check("deselect per file, per folder and all / none changes what is imported", async () => {
    await page.press("v");
    await waitImp("/imp-grid/.test(T.focus())");
    await page.press("Home");
    const t0 = await imp("T.totals()");
    assert(t0.importable === 122 && t0.files === 122, `importable ${JSON.stringify(t0)}`);
    await page.press(" ");
    assert((await imp("T.totals()")).files === 121, "Space excludes one file");
    await page.press(" ", {mods: ["Shift"]});
    assert((await imp("T.totals()")).files === 122, "Shift+Space on a partly excluded folder includes it all");
    await page.press(" ", {mods: ["Shift"]});
    const t1 = await imp("T.totals()");
    const in100 = await imp("I.sel.positionsIn('DCIM/100MOCK').filter((i) => I.sel.importable(i)).length");
    assert(in100 === 120 && t1.files === 122 - in100, `Shift+Space excludes the folder: ${JSON.stringify(t1)} (${in100} in 100MOCK)`);
    await ctrl(page, "a", ["Shift"]);
    assert((await imp("T.totals()")).files === 0, "Mod+Shift+A excludes everything");
    assert(await page.eval("document.querySelector('.imp-primary').disabled"), "nothing to import: the primary action is disabled");
    await ctrl(page, "a");
    assert((await imp("T.totals()")).files === 122, "Mod+A includes everything");
    // Per folder through the side list, then one file by key.
    await page.click(".imp-folder[data-rel='MISC'] input[type=checkbox]");
    await page.click(".imp-folder[data-rel='DCIM/101MOCK'] input[type=checkbox]");
    await page.click(".imp-folder[data-rel='DCIM/100MOCK'] input[type=checkbox]");
    assert((await imp("T.totals()")).files === 0 && JSON.stringify(await imp("I.sel.excludeList()")) === JSON.stringify(["DCIM/", "MISC/"]), `all folders out: ${JSON.stringify(await imp("I.sel.excludeList()"))}`);
    await page.click(".imp-folder[data-rel='DCIM/100MOCK'] input[type=checkbox]");
    await page.press("v");
    await page.press("Home");
    await page.press(" ");
    const list = await imp("I.sel.excludeList()");
    const t3 = await imp("T.totals()");
    assert(JSON.stringify(list) === JSON.stringify(["DCIM/101MOCK/", "MISC/", "DCIM/100MOCK/LQ2_90001.DNG"]), `exclude list ${JSON.stringify(list)}`);
    assert(t3.files === 119 && t3.excluded === 3, `final selection ${JSON.stringify(t3)}`);
    expectExcluded = t3.excluded;
    expectFiles = t3.files;
    note(`selection: ${t3.files} of ${t3.importable} importable files, exclude ${JSON.stringify(list)}`);
  });

  await check("import progress, back-pressure pause with its reason, cancel with confirmation", async () => {
    await imp("(T.importer().holdInbox(true), true)");
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'importing'");
    await page.waitFor("document.querySelector('.imp-progress')?.dataset.paused === 'true'", {what: "paused banner", timeout: 8000});
    const pause = await page.eval("document.querySelector('.imp-pause').textContent");
    assert(/Paused: the inbox is full/.test(pause) && /continues by itself/.test(pause), `pause text: ${pause}`);
    await page.waitFor("/Inbox:/.test(document.querySelector('.imp-pause').textContent)", {what: "inbox facts in the reason"});
    if (shots) await page.screenshot(join(shots, "import-paused.png"));
    await imp("(T.importer().holdInbox(false), true)");
    await waitImp("I.importEvt && I.importEvt.files_done >= 30 && !I.importEvt.inbox_paused", {timeout: 15000});
    await page.waitFor("!/–/.test(document.querySelectorAll('.imp-stat-value')[2].textContent)", {what: "a rate"});
    const stats = await page.eval("[...document.querySelectorAll('.imp-stat')].map((s) => s.textContent).join(' | ')");
    const current = await page.eval("document.querySelector('.imp-current code').textContent");
    assert(/LQ2_9\d+\.DNG/.test(current), `current file ${current}`);
    note(`progress: ${stats} · current ${current}`);
    await imp("(T.importer().holdInbox(true), true)");
    await page.waitFor("document.querySelector('.imp-progress')?.dataset.paused === 'true'", {what: "paused again"});
    await page.press("Escape");
    await page.waitFor("!!document.querySelector('dialog[open]') && /Cancel the import/.test(document.querySelector('dialog[open]').textContent)", {what: "confirmation"});
    // The dialog's primary action (CDP's Enter has no text, so it does not click a button).
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'done' && I.importJob.state === 'cancelled'", {timeout: 15000});
    await imp("(T.importer().holdInbox(false), true)");
    const r = await imp("I.importJob.result");
    assert(r.imported >= 30 && r.imported < expectFiles, `partial result ${JSON.stringify({imported: r.imported, expectFiles})}`);
    assert(r.excluded === expectExcluded, `excluded ${r.excluded} = ${expectExcluded} deselected`);
    const head = await page.eval("document.querySelector('.imp-result h2').textContent");
    assert(head === "Import cancelled", head);
    note(`cancelled after ${r.imported} of ${expectFiles} files; ${r.excluded} excluded as selected`);
  });

  await check("a failed import shows the error and the partial result", async () => {
    await page.press("n");
    await waitImp("I.phase === 'setup'");
    // An existing destination chosen from the list.
    await page.press("f");
    await page.type("card 20");
    await page.press("ArrowDown");
    await page.press("Enter");
    await waitImp("I.dest.value === 'Card 2026'", {what: "existing folder picked from the list"});
    assert(/Existing folder Card 2026/.test(await page.eval("document.querySelector('.imp-dest-info').textContent")), "an existing folder is announced");
    await imp("(Object.assign(T.importer(), {failFiles: 1, failJobAfter: {files: 4, code: 'io_error', message: 'input/output error on the inbox disk'}}), true)");
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'review' && I.items.complete", {timeout: 15000});
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'done' && I.importJob.state === 'failed'", {timeout: 15000});
    const text = await page.eval("document.querySelector('.imp-result').textContent");
    assert(/Import failed/.test(text) && /input\/output error on the inbox disk \(io_error\)/.test(text), `result text ${text.slice(0, 300)}`);
    assert(/1 file failed/.test(text), "the failed file is listed");
    assert(await page.eval("[...document.querySelectorAll('.imp-result button')].some((b) => /Scan again/.test(b.textContent))"), "Scan again offered");
    if (shots) await page.screenshot(join(shots, "import-failed.png"));
  });

  await check("add in place: a folder inside the working root is catalogued where it is", async () => {
    await page.press("n");
    await page.press("s");
    await page.type("/mnt/mock/photos/Dropped by hand");
    await page.press("Enter");
    await waitImp("I.src.chosen === '/mnt/mock/photos/Dropped by hand'");
    await page.waitFor("!document.querySelector('.imp-inplace').hidden && /inside the working root/.test(document.querySelector('.imp-inplace').textContent)", {what: "the add-in-place offer"});
    await page.press("Escape"); // leave the destination field's list
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'review' && I.items.complete", {timeout: 15000});
    assert(await page.eval("document.querySelector('.imp-primary').dataset.action") === "in_place", "the primary action is Add in place");
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'done' && I.importJob.kind === 'import_in_place' && I.importJob.state === 'done'", {timeout: 15000});
    const r = await imp("I.importJob.result");
    assert(r.added === 40, `added ${JSON.stringify(r)}`);
    await page.press("g");
    await page.waitFor("location.hash.startsWith('#library') && !!document.querySelector('.lib')?.dataset.ready", {timeout: 20000});
    const folder = await page.eval("(async () => { const id = okphotosLibrary.state.folder; return (await window.__imp.api('GET', '/api/folders')).folders.find((f) => f.id === id)?.path; })()");
    assert(folder === "Dropped by hand", `library folder ${folder}`);
  });

  await check("reload during an import: the page re-attaches to the running import", async () => {
    await ctrl(page, "I", ["Shift"]);
    await waitImp("I.phase === 'done'");
    await page.eval(HELPERS);
    await page.press("n");
    await waitImp("I.phase === 'setup'");
    await page.press("2");
    await waitImp("I.src.chosen === '/media/mock/ARCHIVE'");
    await page.press("f");
    await page.type("Archive");
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'review' && I.items.complete", {timeout: 15000});
    await imp("(T.importer().holdInbox(true), true)");
    await ctrl(page, "Enter");
    await waitImp("I.phase === 'importing' && I.importEvt && I.importEvt.inbox_paused");
    const before = await page.eval("JSON.parse(localStorage.getItem('okphotos.import.session'))");
    assert(before.importJob && before.importId && before.scanId, `session ${JSON.stringify(before)}`);
    // Reload. The in-browser mock starts afresh, so recreate on it what a daemon would still be
    // running (the same scan and import, held by back-pressure) and give the saved session the
    // ids the daemon would have kept; the module then mounts with nothing but localStorage.
    await page.eval(`window.__old = 1; history.replaceState(null, '', location.pathname + location.search + '#library'); location.reload(); true`);
    await page.waitFor("!window.__old && !!globalThis.okphotosMock && !!document.querySelector('.lib')", {timeout: 30000, what: "reloaded"});
    await page.eval(HELPERS);
    const ids = await page.eval(`(async () => {
      const T = window.__imp;
      const sc = await T.api('POST', '/api/import/scan', {source: '/media/mock/ARCHIVE', dest_folder: 'Archive'});
      // Until the scan is done, however long the machine takes (the import of an unfinished scan
      // is refused with 409 scan_not_ready).
      for (const end = Date.now() + 60000; ;) {
        const s = await T.api('GET', '/api/import/scan/' + sc.scan_id);
        if (s.state === 'done') break;
        if (Date.now() > end) throw new Error('scan not done after 60 s: ' + JSON.stringify(s).slice(0, 200));
        await new Promise((r) => setTimeout(r, 25));
      }
      T.importer().holdInbox(true);
      const imp = await T.api('POST', '/api/import', {scan_id: sc.scan_id, exclude: []});
      const s = JSON.parse(localStorage.getItem('okphotos.import.session'));
      Object.assign(s, {scanId: sc.scan_id, scanJob: sc.job_id, importJob: imp.job_id, importId: imp.import_id});
      localStorage.setItem('okphotos.import.session', JSON.stringify(s));
      return {scan: sc.scan_id, job: imp.job_id, importId: imp.import_id};
    })()`);
    await ctrl(page, "I", ["Shift"]);
    await page.waitFor("!!globalThis.okphotosImport && !!document.querySelector('.imp')?.dataset.ready", {timeout: 20000});
    await page.eval(HELPERS);
    await waitImp(`I.phase === 'importing' && I.importJob.id === '${ids.job}'`, {what: "re-attached to the running import"});
    await page.waitFor("document.querySelector('.imp-progress')?.dataset.paused === 'true'", {what: "paused after reload"});
    const title = await page.eval("document.querySelector('.imp-progress h2').textContent");
    assert(/Importing 90 files/.test(title), `own import after reload: ${title}`);
    assert(await imp("I.items.items.length") === 90, "the scan's files are shown again");
    // A daemon restart: the job ends "failed: interrupted" and the import resumes as a new job
    // (API.md 2.3, 7); the page follows the new job as the same import.
    await page.eval(`(() => { const J = okphotosMock.control.state.jobs; const rec = J.jobs.get('${ids.job}'); rec.cancel = true; J.finish(rec, 'failed', {error: 'interrupted', message: 'the daemon stopped while the job ran'}, null); return true; })()`);
    await waitImp("I.phase === 'done' && I.importJob.error && I.importJob.error.error === 'interrupted'", {what: "interrupted"});
    assert(/resumes the import by itself/.test(await page.eval("document.querySelector('.imp-result').textContent")), "the interruption is explained");
    // The daemon resumes it as a new job with the same import_id (refs and events, API.md 2.3).
    // The mock has no resume: give the new import the interrupted one's id by taking that id
    // back from the mock's counter, so the page has only the contract's signal to go by.
    const resumed = await page.eval(`(async () => {
      const T = window.__imp;
      const sc = await T.api('POST', '/api/import/scan', {source: '/media/mock/ARCHIVE', dest_folder: 'Archive'});
      for (let i = 0; i < 400; i++) { const s = await T.api('GET', '/api/import/scan/' + sc.scan_id); if (s.state === 'done') break; await new Promise((r) => setTimeout(r, 25)); }
      const ids = okphotosMock.control.state.lib.importIds;
      if (ids.at(-1) !== '${ids.importId}') throw new Error('the interrupted import is not the last: ' + ids.slice(-3));
      ids.pop();
      const r = await T.api('POST', '/api/import', {scan_id: sc.scan_id, exclude: []});
      if (r.import_id !== '${ids.importId}') throw new Error('resumed as ' + r.import_id);
      return r.job_id;
    })()`);
    await waitImp(`I.phase === 'importing' && I.importJob.id === '${resumed}'`, {what: "the resumed job is followed"});
    await page.waitFor("/media\\/mock\\/ARCHIVE/.test(document.querySelector('.imp-progress-sub').textContent)", {what: "as the same import (source shown)"});
    await imp("(T.importer().holdInbox(false), true)");
    await waitImp("I.phase === 'done' && I.importJob.state === 'done'", {timeout: 20000});
    assert((await imp("I.importJob.result")).imported === 90, "the resumed import finished");
    // An import started elsewhere (another tab) is picked up while the page shows nothing.
    await page.press("n");
    await waitImp("I.phase === 'setup'");
    await page.eval(`(async () => {
      const T = window.__imp;
      const sc = await T.api('POST', '/api/import/scan', {source: '/home/mock/Pictures/Phone', dest_folder: 'Phone'});
      for (let i = 0; i < 400; i++) { const s = await T.api('GET', '/api/import/scan/' + sc.scan_id); if (s.state === 'done') break; await new Promise((r) => setTimeout(r, 25)); }
      T.importer().holdInbox(true);
      await T.api('POST', '/api/import', {scan_id: sc.scan_id, exclude: []});
      return true;
    })()`);
    await waitImp("I.phase === 'importing'", {what: "an import started elsewhere is followed"});
    // Still not ours after its later events (each one used to make the page adopt its import_id,
    // and the next one then looked like our own import: seen at load 50+).
    await waitImp("!!I.importEvt");
    const b0 = await page.eval("(() => { const e = okphotosImport.importEvt; okphotosMock.control.emit('import', {...e, bytes_done: e.bytes_done + 1}); return e.bytes_done; })()");
    await waitImp(`I.importEvt.bytes_done === ${b0 + 1}`, {what: "a second import event"});
    const t2 = await page.eval("document.querySelector('.imp-progress h2').textContent");
    assert(t2 === "An import is running", t2);
    await imp("(T.importer().holdInbox(false), true)");
    await waitImp("I.phase === 'done' && I.importJob.state === 'done'", {timeout: 20000});
  });

  await check("cheat sheet lists the Import keys", async () => {
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
    const text = await page.eval("document.querySelector('dialog.cheat-dialog').textContent");
    for (const want of ["Import (current)", "Next step: scan, then import", "Use shortcut 1–9", "Choose the destination folder", "Grid: include or exclude the file", "Grid: include or exclude its folder", "Damaged-file report", "Show the imported folder in the Library grid", "Folder list: parent folder"]) assert(text.includes(want), `cheat sheet lacks "${want}"`);
    await page.press("Escape");
  });

  await check("mock pass: no exceptions, console errors or CSP violations", async () => {
    const p = await problemsOf(page);
    assert(!p.length, p.join("\n"));
  });

  // ---- 10,000 files -----------------------------------------------------------------------------
  const big = await browser.newPage();
  await big.setViewport(1440, 900);
  const bimp = (expr) => big.eval(`(async () => { const T = window.__imp, I = T.I(); return ${expr}; })()`);
  await check("a 10,000-file scan result scrolls with a bounded DOM; thumbnails load lazily", async () => {
    await openImport(big, `${base}/?mock=1&mock_assets=2000&mock_speed=40#import`);
    await big.eval(`(() => { const fs = okphotosMock.control.state.fs; for (let d = 0; d < 100; d++) for (let k = 0; k < 100; k++) fs.file('/media/mock/BIG/DCIM/' + (100 + d) + 'MOCK/IMG_' + String(d * 100 + k).padStart(5, '0') + '.JPG', 4194304 + k); return true; })()`);
    await big.press("s");
    await big.type("/media/mock/BIG");
    await big.press("Enter");
    await big.waitFor("okphotosImport.src.chosen === '/media/mock/BIG'");
    await big.type("Big");
    // More than the inbox holds at once: the space check says the import is paced.
    await big.eval("(okphotosMock.control.state.settings.cache.inbox_min_free_bytes = 100e9, true)");
    // A scan can be cancelled (Esc), then started again.
    await big.press("Enter", {mods: [MOD]});
    await big.waitFor("okphotosImport.phase === 'scanning'");
    await big.press("Escape");
    await big.waitFor("okphotosImport.phase === 'review' && okphotosImport.scan.state === 'cancelled'", {what: "the scan is cancelled"});
    assert(/Scan cancelled/.test(await big.eval("document.querySelector('.imp-summary h2').textContent")), "cancelled scan shown");
    assert(await big.eval("document.querySelector('.imp-primary').textContent") === "Scan again", "Scan again offered");
    const t0 = Date.now();
    await big.press("Enter", {mods: [MOD]});
    // Live counts while the scan runs.
    await big.waitFor("okphotosImport.scan.state === 'running' && okphotosImport.scan.counts.total > 500", {what: "a running scan with counts"});
    const live = await big.eval("({total: okphotosImport.scan.counts.total, shown: Number(document.querySelector('.imp-count[data-count=all] strong').textContent.replace(/,/g, '')), state: document.querySelector('.imp-summary').dataset.state})");
    assert(live.state === "running" && live.shown > 0 && live.shown <= 10000, `live counts ${JSON.stringify(live)}`);
    note(`while scanning: ${live.shown.toLocaleString("en-US")} files counted`);
    await big.waitFor("okphotosImport.phase === 'review' && okphotosImport.items.complete", {timeout: 60000, what: "10,000-file scan"});
    const ms = Date.now() - t0;
    const n = await bimp("I.items.items.length");
    const counts = await bimp("I.scan.counts");
    assert(n === 10000 && counts.total === 10000, `items ${n}, counts ${JSON.stringify(counts)}`);
    const m = await bimp("({scan: I.metrics.scanDone - I.metrics.scanStarted, folders: I.scan.folders.length})");
    note(`scan of 10,000 files (mock, speed 40) + items in ${ms} ms (scan job ${Math.round(m.scan)} ms); ${m.folders} source folders`);
    const space = await big.eval("({fits: document.querySelector('.imp-space')?.dataset.fits, note: document.querySelector('.imp-space-note')?.textContent || ''})");
    assert(space.fits === "false" && /still works/.test(space.note), `space check ${JSON.stringify(space)}`);
    await bimp("(document.querySelector('.imp-grid').focus(), true)");
    // Best of up to 8 runs (docs/GATES.md): one run within budget ends it; the machine is shared,
    // so a frame lost to another process is not the grid's, while a real regression fails every run.
    const bestOf = async (expr) => {
      let best = null;
      for (let k = 0; k < 8; k++) {
        await bimp("(document.querySelector('.imp-grid').scrollTop = 0, true)");
        const r = await bimp(expr);
        if (!best || r.long < best.long || (r.long === best.long && r.max < best.max)) best = r;
        if (best.long === 0 && best.max < BUDGET.longFrameMs) break;
      }
      return best;
    };
    const smooth = await bestOf("T.scroll(240, 30)");
    const fling = await bestOf("T.scroll(100, 2400)");
    const jumps = await bestOf("T.scroll(40, (i, g) => (i % 2 ? g.scrollHeight * ((i * 37) % 100) / 100 : g.scrollHeight - g.clientHeight))");
    const stats = await bimp("I.grid.stats()");
    for (const [name, r] of Object.entries({smooth, fling, jumps})) {
      note(`${name}: ${r.frames} frames, median ${r.median.toFixed(1)} ms, p95 ${r.p95.toFixed(1)} ms, max ${r.max.toFixed(1)} ms, long tasks ${r.long}${r.long ? ` (max ${r.longMax.toFixed(0)} ms)` : ""}, cells in DOM ≤ ${r.cellsMax}`);
      assert(r.cellsMax <= BUDGET.cells, `${name}: ${r.cellsMax} cells in the DOM`);
      assert(r.long === 0, `${name}: ${r.long} long tasks (max ${r.longMax} ms)`);
      // The page's own work is the long-task count above. A frame that is late without a long task
      // was held up outside the page (at load 90 the best of 8 still had a 51 ms one), so the frame
      // time gets the coarse bound of docs/GATES.md: twice the budget.
      assert(r.max < 2 * BUDGET.longFrameMs, `${name}: a ${r.max.toFixed(0)} ms frame`);
    }
    note(`grid ${(smooth.height / 1e6).toFixed(2)} Mpx tall; ${stats.cells} cells ever created; ${stats.loads} thumbnail requests, ${stats.cancelled} cancelled by recycling`);
    assert(stats.loads < 2500, `${stats.loads} thumbnail requests for 10,000 files: they should be lazy`);
    // Keyboard to the last file, a filter change, a folder toggle.
    await big.press("End");
    await big.waitFor("okphotosImport.grid.activeIndex === 9999 && !!okphotosImport.grid.cellFor(9999)", {what: "End reaches the last file"});
    const f0 = await bimp("I.metrics.filterMs.length");
    await big.press("@", {code: "Digit2", mods: ["Shift"]});
    await big.waitFor(`okphotosImport.metrics.filterMs.length > ${f0}`);
    const fms = await bimp("I.metrics.filterMs.at(-1)");
    note(`status filter over 10,000 files repaints in ${fms.toFixed(1)} ms`);
    await big.press(" ", {mods: ["Shift"]});
    assert((await bimp("T.totals()")).files === 9900, "Shift+Space excludes a 100-file folder");
    await sleep(250);
    if (shots) await big.screenshot(join(shots, "import-10k.png"));
    const p = await problemsOf(big);
    assert(!p.length, p.join("\n"));
  });

  // ---- the daemon ----------------------------------------------------------------------------------
  if (daemon) {
    console.log(`import smoke: daemon pass (${base}/?mock=0#import)`);
    const dpage = await browser.newPage();
    await dpage.goto(`${base}/?mock=0#import`);
    await check("on the daemon the Import module mounts and explains endpoints that are not there yet", async () => {
      await dpage.waitFor("document.documentElement.dataset.backend === 'real' && !!document.querySelector('.imp')?.dataset.ready", {timeout: 15000});
      const status = await fetch(`${base}/api/fs/list`).then((r) => r.status);
      if (status === 501) {
        await dpage.waitFor("/not implemented|Not implemented/i.test(document.querySelector('.imp-browse-error').textContent + document.querySelector('.imp-shortcuts').textContent)", {what: "the 501 explanation"});
      } else {
        // The real file browser and shortcuts (WP-C4): the home shortcut, and a listing.
        assert(status === 200, `GET /api/fs/list: ${status}`);
        await dpage.waitFor("!!document.querySelector('.imp-shortcut[data-kind=home]')", {what: "the home shortcut"});
      }
      await dpage.press("s");
      await dpage.type("/tmp");
      await dpage.press("Enter");
      await sleep(300);
      if (status === 200) {
        await dpage.waitFor("document.querySelector('.imp-browse-error').hidden && !!document.querySelector('.imp-dir, .imp-dir-empty')", {what: "the listing of /tmp"});
      }
      await dpage.press("Enter", {mods: [MOD]});
      await sleep(300);
      const p = await problemsOf(dpage);
      assert(!p.length, p.join("\n"));
    });
  }
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.stack || err.message}`);
} finally {
  if (browser) await browser.close();
  if (daemon) {
    daemon.kill("SIGTERM");
    await new Promise((r) => { const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000); daemon.once("exit", () => { clearTimeout(t); r(); }); });
  }
  if (scratch) rmSync(scratch, {recursive: true, force: true});
}

console.log(`import smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
