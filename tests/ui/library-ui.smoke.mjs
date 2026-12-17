// tests/ui/library-ui.smoke.mjs - focused browser interaction tests for:
//   1. Develop active button contrast in the actual CSS cascade (Leica Original, Camera B&W,
//      RAW colour, toolbar pressed toggles, segmented controls, history current step);
//   2. Library fullscreen photo viewing (F, top-left enter/exit icon, Escape, navigation,
//      selection and previous-view preservation, browser Fullscreen API + fallback);
//   3. Temporary session Quick Collection (B toggle, cross-folder accumulation, sidebar count,
//      switch back to All, remove/clear without deleting photos, viewing & export, session
//      retention, catalog isolation, flags untouched);
//   4. Shortcut guards for dialogs, editable fields and modifier keys.
//
//   node tests/ui/library-ui.smoke.mjs [--daemon build/okphotos-native] [--chrome PATH]
import {spawn} from "node:child_process";
import {existsSync, mkdtempSync, readFileSync, rmSync} from "node:fs";
import {createServer as createHttpServer} from "node:http";
import {createServer as createNetServer} from "node:net";
import {tmpdir} from "node:os";
import {dirname, extname, join, resolve} from "node:path";
import {fileURLToPath} from "node:url";
import {launch, findChromium} from "./lib/cdp.mjs";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC_DIR = resolve(here, "..", "..", "internal", "server", "static");
const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("library-ui smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}

const freePort = () => new Promise((res) => { const s = createNetServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const assert = (cond, msg) => { if (!cond) throw new Error(msg); };
const MOD = process.platform === "darwin" ? "Meta" : "Control";

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".svg": "image/svg+xml",
  ".woff2": "font/woff2",
  ".json": "application/json",
};

function startStaticServer(port) {
  return new Promise((resolveServer) => {
    const srv = createHttpServer((req, res) => {
      const pathname = new URL(req.url, "http://127.0.0.1").pathname;
      const rel = pathname === "/" ? "index.html" : pathname.startsWith("/static/") ? pathname.slice("/static/".length) : null;
      if (!rel || rel.includes("..")) { res.writeHead(404); res.end(); return; }
      const full = join(STATIC_DIR, rel);
      if (!existsSync(full)) { res.writeHead(404); res.end(); return; }
      res.writeHead(200, {"Content-Type": MIME[extname(full)] || "application/octet-stream"});
      res.end(readFileSync(full));
    });
    srv.listen(port, "127.0.0.1", () => resolveServer(srv));
  });
}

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

const scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-req-"));
const port = await freePort();
const base = `http://127.0.0.1:${port}`;
let daemon = null;
let staticSrv = null;
let daemonLog = "";
let browser = null;

const watchdog = setTimeout(async () => {
  console.log("  FAIL harness: timed out after 180 s");
  try { await browser?.close(); } catch { /* ignore */ }
  daemon?.kill("SIGKILL");
  staticSrv?.close();
  rmSync(scratch, {recursive: true, force: true});
  process.exit(1);
}, 180000);

try {
  if (existsSync(daemonPath)) {
    daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
    daemon.stdout.on("data", (d) => { daemonLog += d; });
    daemon.stderr.on("data", (d) => { daemonLog += d; });
    const end = Date.now() + 15000;
    for (;;) {
      try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* wait */ }
      if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
      await sleep(100);
    }
  } else {
    staticSrv = await startStaticServer(port);
  }

  browser = await launch(chrome);
  const problemsOf = async (p) => [...p.problems.map((x) => `${x.kind}: ${x.text}`), ...(await p.eval("window.__csp || []")).map((c) => `csp: ${c}`)];

  // ---- 1. Develop active states in the actual CSS cascade ---------------------------------------
  console.log(`library-ui smoke: Develop active states (${base}/?mock=1&mock_assets=500&mock_speed=10#develop)`);
  const devPage = await browser.newPage();
  await devPage.setViewport(1440, 900);
  await devPage.goto(`${base}/?mock=1&mock_assets=500&mock_speed=10#library/grid`);
  await devPage.waitFor("document.documentElement.dataset.backend === 'mock' && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready", {timeout: 20000, what: "mock library ready"});

  await check("Develop: Leica Original, Camera B&W, RAW colour and active controls have high-contrast visible labels in the CSS cascade", async () => {
    // Patch mock develop.open for this isolated test page so the opened photo advertises
    // defaults.profile = "original" (a Leica Q2 DNG with embedded Leica Original JPEG).
    const devId = await devPage.eval(`(async () => {
      const ids = okphotosLibrary.source.ids;
      const batch = await (await okphotosMock.fetch('/api/assets/batch', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids: ids.slice(0, 100)})})).json();
      const raw = batch.items.find((a) => a.kind === 'raw');
      const d = okphotosMock.control.state.develop;
      const origOpen = d.open.bind(d);
      d.open = (body) => {
        const res = origOpen(body);
        res.defaults = {...(res.defaults || {}), v: 1, profile: 'leica-original', look: 'linear'};
        res.params = null;
        return res;
      };
      return raw.id;
    })()`);
    await devPage.eval(`location.hash = '#develop?id=${devId}'`);
    await devPage.waitFor("okDevelop.state?.mode === 'edit' && !document.querySelector('.dev-sources')?.hidden", {timeout: 15000, what: "Develop opened with Leica Original sources visible"});

    const auditContrast = async () => devPage.eval(`(() => {
      const parseRgb = (s) => {
        const m = /rgba?\\((\\d+),\\s*(\\d+),\\s*(\\d+)/.exec(s || '');
        return m ? [+m[1], +m[2], +m[3]] : null;
      };
      const lum = ([r, g, b]) => {
        const f = (c) => { const v = c / 255; return v <= 0.03928 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4; };
        return 0.2126 * f(r) + 0.7152 * f(g) + 0.0722 * f(b);
      };
      const ratio = (a, b) => {
        const la = lum(a), lb = lum(b);
        return (Math.max(la, lb) + 0.05) / (Math.min(la, lb) + 0.05);
      };
      const info = (btn) => {
        const cs = getComputedStyle(btn);
        const fg = parseRgb(cs.color);
        const bg = parseRgb(cs.backgroundColor);
        return {
          text: btn.textContent.trim(),
          pressed: btn.getAttribute('aria-pressed'),
          current: btn.getAttribute('aria-current'),
          checked: btn.getAttribute('aria-checked'),
          color: cs.color,
          bg: cs.backgroundColor,
          border: cs.borderColor,
          contrast: fg && bg ? Number(ratio(fg, bg).toFixed(2)) : 0,
        };
      };
      return {
        sources: [...document.querySelectorAll('.dev-sources button')].map(info),
        hasLookControl: !!document.querySelector('[data-param="look"]'),
        profileTitle: document.querySelector('#dev-panel-basic .dev-subsection .dev-subtitle')?.textContent.trim(),
        segmented: [...document.querySelectorAll('.dev-panels .segmented [role=radio][aria-checked="true"], .dev-toolbar .segmented [role=radio][aria-checked="true"]')].map(info),
        historyCurrent: [...document.querySelectorAll('.history-list .dev-item[aria-current]')].map(info),
      };
    })()`);

    const initial = await auditContrast();
    assert(!initial.hasLookControl, "Look control should be hidden (internal setting)");
    assert(initial.profileTitle === "Profile", `first Basic subsection should be Profile, got ${initial.profileTitle}`);
    assert(await devPage.eval("okDevelop.state.params.look") === "linear", "Leica Original should default to linear look");
    const leica = initial.sources.find((b) => b.text === "Leica Original");
    assert(leica && leica.pressed === "true", `Leica Original should start pressed: ${JSON.stringify(initial.sources)}`);
    assert(leica.color !== leica.bg, `Leica Original text color equals background (${leica.color})`);
    assert(leica.contrast >= 7, `Leica Original contrast too low: ${JSON.stringify(leica)}`);

    // Switch to Camera B&W and verify active contrast, then RAW colour, then back to Leica Original.
    for (const [label, wantLook] of [["Camera B&W", "standard"], ["RAW colour", "standard"], ["Leica Original", "linear"]]) {
      await devPage.eval(`[...document.querySelectorAll('.dev-sources button')].find((b) => b.textContent.trim() === ${JSON.stringify(label)}).click()`);
      await devPage.waitFor(`[...document.querySelectorAll('.dev-sources button')].find((b) => b.textContent.trim() === ${JSON.stringify(label)})?.getAttribute('aria-pressed') === 'true'`, {what: `${label} pressed`});
      const gotLook = await devPage.eval("okDevelop.state.params.look");
      assert(gotLook === wantLook, `${label} should set look=${wantLook}, got ${gotLook}`);
      const res = await auditContrast();
      const active = res.sources.find((b) => b.text === label);
      assert(active.contrast >= 7, `${label} active contrast too low: ${JSON.stringify(active)}`);
      for (const inactive of res.sources.filter((b) => b.text !== label)) {
        assert(inactive.pressed === "false" && inactive.contrast >= 4.5, `${inactive.text} inactive contrast too low: ${JSON.stringify(inactive)}`);
      }
    }

    // Verify segmented controls & history current item contrast too.
    assert(initial.segmented.length >= 2 && initial.segmented.every((x) => x.contrast >= 7), `segmented active contrast: ${JSON.stringify(initial.segmented)}`);
    assert(initial.historyCurrent.length >= 1 && initial.historyCurrent.every((x) => x.contrast >= 7), `history active contrast: ${JSON.stringify(initial.historyCurrent)}`);

    // Verify pressed toolbar buttons (before/after) have clear icon/fg contrast.
    await devPage.press("\\");
    await devPage.waitFor("okDevelop.state.before === true");
    const beforeContrast = await devPage.eval(`(() => {
      const b = document.querySelector('.dev-tools button[aria-pressed="true"]');
      const cs = getComputedStyle(b);
      return {color: cs.color, bg: cs.backgroundColor};
    })()`);
    assert(beforeContrast.color !== beforeContrast.bg && beforeContrast.color === "rgb(17, 17, 17)", `beforeBtn contrast: ${JSON.stringify(beforeContrast)}`);
    await devPage.press("\\");
  });

  await check("Develop pass: no exceptions, console errors or CSP violations", async () => {
    const p = await problemsOf(devPage);
    assert(!p.length, p.join("\n"));
  });
  await devPage.close();

  // ---- 2, 3, 4. Library Fullscreen, Quick Collection, Shortcut Guards ---------------------------
  console.log(`library-ui smoke: Library Fullscreen & Quick Collection (${base}/?mock=1&mock_assets=600&mock_speed=20#library/grid)`);
  const page = await browser.newPage();
  await page.setViewport(1440, 900);
  await page.goto(`${base}/?mock=1&mock_assets=600&mock_speed=20#library/grid`);
  await page.waitFor("document.documentElement.dataset.backend === 'mock' && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready && !!document.querySelector('.lib-cell.loaded')", {timeout: 20000, what: "library ready"});

  const clickIndex = (i, opts = {}) => page.eval(`(() => {
    const L = okphotosLibrary;
    if (!L.grid.cellFor(L.source.ids[${i}])) L.grid.scrollToIndex(${i});
    const c = L.grid.cellFor(L.source.ids[${i}]);
    c.querySelector('.lib-cell-img').dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true, ...${JSON.stringify(opts)}}));
    return L.source.ids[${i}];
  })()`);

  await check("Library fullscreen: discoverable top-left enter/exit icon works", async () => {
    const id0 = await clickIndex(2);
    const btnRect = await page.eval("document.querySelector('.lib-fullscreen-btn').getBoundingClientRect().toJSON()");
    assert(btnRect.width > 20 && btnRect.height > 20 && btnRect.left < 300 && btnRect.top < 120, `top-left fullscreen button rect: ${JSON.stringify(btnRect)}`);
    await page.eval("document.querySelector('.lib-fullscreen-btn').click()");
    await page.waitFor("okphotosLibrary.fullscreen === true && !document.querySelector('.lib-fullscreen').hidden", {what: "fullscreen opened via icon"});
    const fsInfo = await page.eval(`(() => {
      const fs = document.querySelector('.lib-fullscreen');
      const r = fs.getBoundingClientRect();
      const ex = document.querySelector('.lib-fs-exit').getBoundingClientRect();
      return {w: r.width, h: r.height, vw: innerWidth, vh: innerHeight, exLeft: ex.left, exTop: ex.top, id: Number(fs.querySelector('.lib-photo').dataset.id)};
    })()`);
    assert(fsInfo.w === fsInfo.vw && fsInfo.h === fsInfo.vh, `fullscreen size ${JSON.stringify(fsInfo)}`);
    assert(fsInfo.exLeft < 40 && fsInfo.exTop < 40, `exit icon not top-left: ${JSON.stringify(fsInfo)}`);
    assert(fsInfo.id === id0, `shown photo ${fsInfo.id} !== ${id0}`);
    await page.eval("document.querySelector('.lib-fs-exit').click()");
    await page.waitFor("okphotosLibrary.fullscreen === false && document.querySelector('.lib-fullscreen').hidden", {what: "fullscreen closed via exit icon"});
  });

  await check("Library fullscreen: F enters/exits from Grid preserving multi-selection and view; Esc from Loupe restores Loupe after navigation", async () => {
    const id1 = await clickIndex(1);
    const id3 = await clickIndex(3, {shiftKey: true});
    assert(await page.eval("okphotosLibrary.selection.size === 3 && okphotosLibrary.selection.active === " + id3), "3 photos selected");
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === true");
    assert(await page.eval("Number(document.querySelector('.lib-fullscreen .lib-photo').dataset.id)") === id3, "fullscreen shows active photo");
    // Exit with F without navigating: multi-selection and grid view are preserved.
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === false");
    assert(await page.eval(`okphotosLibrary.state.view === 'grid' && okphotosLibrary.selection.size === 3 && okphotosLibrary.selection.active === ${id3} && okphotosLibrary.selection.has(${id1})`), "grid view and 3-photo selection preserved");

    // Enter Loupe, then Fullscreen, navigate Right, press Escape -> restores Loupe (not Grid) at navigated photo.
    await page.press("e");
    await page.waitFor("okphotosLibrary.state.view === 'loupe'");
    const nextId = await page.eval("okphotosLibrary.source.ids[4]");
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === true");
    await page.press("ArrowRight");
    await page.waitFor(`Number(document.querySelector('.lib-fullscreen .lib-photo').dataset.id) === ${nextId}`, {what: "Right navigated in fullscreen"});
    await page.press("Escape");
    await page.waitFor("okphotosLibrary.fullscreen === false");
    assert(await page.eval(`okphotosLibrary.state.view === 'loupe' && okphotosLibrary.selection.active === ${nextId}`), "Escape restored Loupe at navigated photo");
    // Second Escape returns from Loupe to Grid.
    await page.press("Escape");
    await page.waitFor("okphotosLibrary.state.view === 'grid'");

    // Compare view -> Fullscreen -> Esc restores Compare.
    await clickIndex(5);
    await page.press("c");
    await page.waitFor("okphotosLibrary.state.view === 'compare'");
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === true");
    await page.press("Escape");
    await page.waitFor("okphotosLibrary.fullscreen === false && okphotosLibrary.state.view === 'compare'");

    // Survey view with 3 selected -> Fullscreen -> Left -> Esc restores Survey and selection.
    await page.press("g");
    await page.waitFor("okphotosLibrary.state.view === 'grid'");
    await clickIndex(6);
    await clickIndex(8, {shiftKey: true});
    await page.press("n");
    await page.waitFor("okphotosLibrary.state.view === 'survey'");
    const surveyPrevId = await page.eval("okphotosLibrary.source.ids[7]");
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === true");
    await page.press("ArrowLeft");
    await page.waitFor(`Number(document.querySelector('.lib-fullscreen .lib-photo').dataset.id) === ${surveyPrevId}`);
    await page.press("Escape");
    await page.waitFor(`okphotosLibrary.fullscreen === false && okphotosLibrary.state.view === 'survey' && okphotosLibrary.selection.size === 3 && okphotosLibrary.selection.active === ${surveyPrevId}`);
    await page.press("g");
    await page.waitFor("okphotosLibrary.state.view === 'grid'");
  });

  await check("Library fullscreen: supports browser Fullscreen API and falls back cleanly when rejected", async () => {
    // 1. Rejection fallback path.
    await page.eval(`(() => {
      window.__origReqFS = document.documentElement.requestFullscreen;
      window.__origExitFS = document.exitFullscreen;
      document.documentElement.requestFullscreen = () => Promise.reject(new Error('not allowed'));
    })()`);
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === true && document.querySelector('.lib').dataset.fullscreenMode === 'fallback'");
    await page.press("Escape");
    await page.waitFor("okphotosLibrary.fullscreen === false");

    // 2. Native browser fullscreen + native fullscreenchange exit path.
    await page.eval(`(() => {
      let fsEl = null;
      Object.defineProperty(document, 'fullscreenElement', {configurable: true, get: () => fsEl});
      document.documentElement.requestFullscreen = () => {
        fsEl = document.documentElement;
        document.dispatchEvent(new Event('fullscreenchange'));
        return Promise.resolve();
      };
      document.exitFullscreen = () => {
        fsEl = null;
        document.dispatchEvent(new Event('fullscreenchange'));
        return Promise.resolve();
      };
      window.__triggerBrowserExit = () => {
        fsEl = null;
        document.dispatchEvent(new Event('fullscreenchange'));
      };
    })()`);
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === true && document.querySelector('.lib').dataset.fullscreenMode === 'browser'", {what: "browser fullscreen mode"});
    await page.eval("window.__triggerBrowserExit()");
    await page.waitFor("okphotosLibrary.fullscreen === false && document.querySelector('.lib-fullscreen').hidden", {what: "browser fullscreenchange exited fullscreen"});
    // Restore descriptors.
    await page.eval(`(() => {
      delete document.fullscreenElement;
      document.documentElement.requestFullscreen = window.__origReqFS;
      document.exitFullscreen = window.__origExitFS;
    })()`);
  });

  await check("Quick Collection: B toggles across folders, keeps flags untouched, sidebar shows count, supports viewing & export & remove/clear without deleting", async () => {
    const folderIds = await page.eval("[...document.querySelectorAll('.lib-tree-row[data-folder]')].slice(0, 2).map((n) => Number(n.dataset.folder))");
    assert(folderIds.length >= 2, `need at least 2 folders, got ${folderIds}`);

    // Folder A: select 2 photos and press B.
    await page.eval(`document.querySelector('.lib-tree-row[data-folder="${folderIds[0]}"]').click()`);
    await page.waitFor(`okphotosLibrary.state.folder === ${folderIds[0]} && okphotosLibrary.source.count >= 2 && !!document.querySelector('.lib-cell.loaded')`, {what: "folder A loaded"});
    const a0 = await clickIndex(0);
    const a1 = await clickIndex(1, {shiftKey: true});
    const flagsBefore = await page.eval(`Promise.all([${a0}, ${a1}].map((id) => okphotosMock.fetch('/api/assets/' + id).then((r) => r.json()).then((j) => [j.asset.flag, j.asset.rating, j.asset.label])))`);
    await page.press("b");
    await page.waitFor("okphotosLibrary.quick.size === 2 && document.querySelector('.lib-quick .lib-tree-count').textContent.trim() === '2'", {what: "2 photos in Quick Collection"});

    // Verify flags/ratings/labels were NOT modified on the server/mock!
    const flagsAfter = await page.eval(`Promise.all([${a0}, ${a1}].map((id) => okphotosMock.fetch('/api/assets/' + id).then((r) => r.json()).then((j) => [j.asset.flag, j.asset.rating, j.asset.label])))`);
    assert(JSON.stringify(flagsBefore) === JSON.stringify(flagsAfter), `B altered marks! before=${JSON.stringify(flagsBefore)} after=${JSON.stringify(flagsAfter)}`);

    // Folder B: select 1 photo and press B -> cross-folder accumulation (count = 3).
    await page.eval(`document.querySelector('.lib-tree-row[data-folder="${folderIds[1]}"]').click()`);
    await page.waitFor(`okphotosLibrary.state.folder === ${folderIds[1]} && okphotosLibrary.source.count >= 1 && !!document.querySelector('.lib-cell.loaded')`, {what: "folder B loaded"});
    const b0 = await clickIndex(0);
    assert(b0 !== a0 && b0 !== a1, "distinct photo in folder B");
    await page.press("b");
    await page.waitFor("okphotosLibrary.quick.size === 3 && document.querySelector('.lib-quick .lib-tree-count').textContent.trim() === '3'", {what: "3 photos across 2 folders"});

    // Open Quick Collection from sidebar.
    await page.eval("document.querySelector('.lib-quick').click()");
    await page.waitFor("okphotosLibrary.state.quick === true && okphotosLibrary.source.count === 3 && !document.querySelector('.lib-quickbar').hidden", {what: "Quick Collection view open"});
    const qcView = await page.eval(`({
      ids: [...okphotosLibrary.source.ids].sort((x, y) => x - y),
      quickCurrent: document.querySelector('.lib-quick').getAttribute('aria-current'),
      allCurrent: document.querySelector('.lib-all').getAttribute('aria-current'),
    })`);
    assert(JSON.stringify(qcView.ids) === JSON.stringify([a0, a1, b0].sort((x, y) => x - y)), `collected ids ${JSON.stringify(qcView.ids)}`);
    assert(qcView.quickCurrent === "true" && qcView.allCurrent === null, `aria-current ${JSON.stringify(qcView)}`);

    // Export from Quick Collection: "Everything the current view shows" exports ONLY the 3 collected ids.
    await clickIndex(0);
    await page.press("e", {mods: [MOD, "Shift"]});
    await page.waitFor("document.querySelector('dialog.exp-dialog[open]')?.dataset.phase === 'form'", {what: "export dialog open"});
    const expScopeText = await page.eval("document.querySelector('dialog.exp-dialog .exp-scope').textContent");
    assert(expScopeText.includes("3 photos"), `export scope should list 3 Quick Collection photos: ${expScopeText}`);
    await page.eval(`(() => {
      document.querySelector('dialog.exp-dialog input[name="exp-scope"][value="filter"]').click();
      const dest = document.querySelector('dialog.exp-dialog .exp-dest');
      dest.value = '/home/mock/export-qc';
      dest.dispatchEvent(new Event('input', {bubbles: true}));
      document.querySelector('dialog.exp-dialog .exp-go').click();
    })()`);
    await page.waitFor("document.querySelector('dialog.exp-dialog[open]')?.dataset.phase === 'result'", {timeout: 15000, what: "Quick Collection export finished"});
    const expResult = await page.eval("({exported: Number(document.querySelector('.exp-result').dataset.exported), skipped: Number(document.querySelector('.exp-result').dataset.skipped), failed: Number(document.querySelector('.exp-result').dataset.failed)})");
    assert(expResult.exported + expResult.skipped + expResult.failed === 3, `export must process only 3 collected photos, got ${JSON.stringify(expResult)}`);
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')");

    // Remove 1 photo via B inside Quick Collection -> count becomes 2, photo NOT deleted.
    const remId = await clickIndex(0);
    await page.press("b");
    await page.waitFor("okphotosLibrary.quick.size === 2 && okphotosLibrary.source.count === 2", {what: "removed 1 from Quick Collection"});
    const stillExists = await page.eval(`okphotosMock.fetch('/api/assets/' + ${remId}).then((r) => r.status)`);
    assert(stillExists === 200, `removed photo ${remId} must still exist in catalog (status ${stillExists})`);

    // Session retention across Develop round-trip and page reload while in Quick Collection.
    await clickIndex(0);
    await page.press("d");
    await page.waitFor("location.hash.startsWith('#develop?') && okphotos.keyboard.module === 'develop'", {timeout: 15000, what: "Develop opened from Quick Collection"});
    await page.press("g");
    await page.waitFor("location.hash.startsWith('#library') && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready", {timeout: 15000, what: "returned to Library from Develop"});
    assert(await page.eval("okphotosLibrary.state.quick === true && okphotosLibrary.quick.size === 2 && okphotosLibrary.source.count === 2"), "Quick Collection retained across Develop round-trip");

    await page.eval("window.__beforeReload = true; setTimeout(() => location.reload(), 0); true");
    await page.waitFor("!window.__beforeReload && document.readyState === 'complete' && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready", {timeout: 20000, what: "reloaded in Quick Collection"});
    assert(await page.eval("okphotosLibrary.state.quick === true && okphotosLibrary.quick.size === 2 && okphotosLibrary.source.count === 2"), "Quick Collection retained across reload in session");

    // Clear Quick Collection -> count 0, photos NOT deleted.
    const remaining = await page.eval("[...okphotosLibrary.quick.ids]");
    await page.eval("document.querySelector('.lib-quickbar-clear').click()");
    await page.waitFor("okphotosLibrary.quick.size === 0 && okphotosLibrary.source.count === 0", {what: "Quick Collection cleared"});
    for (const id of remaining) {
      const st = await page.eval(`okphotosMock.fetch('/api/assets/' + ${id}).then((r) => r.status)`);
      assert(st === 200, `cleared photo ${id} must still exist in catalog (status ${st})`);
    }

    // Switch back to All photographs.
    await page.eval("document.querySelector('.lib-all').click()");
    await page.waitFor("okphotosLibrary.state.quick === false && okphotosLibrary.source.count > 100 && document.querySelector('.lib-all').getAttribute('aria-current') === 'true'", {what: "switched back to All photographs"});
  });

  await check("Quick Collection: never mixes catalogs when catalog library_id changes", async () => {
    const id0 = await clickIndex(0);
    await page.press("b");
    await page.waitFor("okphotosLibrary.quick.size === 1");
    // Simulate switching to a different catalog (e.g. restore / another library_id in store).
    await page.eval(`(() => {
      const st = okphotos.store.get().status;
      window.__origStatus = st;
      okphotos.store.set({status: {...st, library: {...st.library, library_id: 'different-catalog-id-9999'}}});
    })()`);
    await page.waitFor("okphotosLibrary.quick.size === 0 && document.querySelector('.lib-quick .lib-tree-count').textContent.trim() === '0'", {what: "new catalog starts with empty Quick Collection"});
    assert(await page.eval(`!okphotosLibrary.quick.has(${id0})`), "old catalog photo leaked into new catalog");
    // Switching back to original catalog restores its session Quick Collection.
    await page.eval("okphotos.store.set({status: window.__origStatus})");
    await page.waitFor(`okphotosLibrary.quick.size === 1 && okphotosLibrary.quick.has(${id0})`, {what: "original catalog Quick Collection restored"});
    await page.eval("document.querySelector('.lib-quick-clear').click()");
    await page.waitFor("okphotosLibrary.quick.size === 0");
  });

  await check("Shortcuts respect dialogs, editable fields and modifiers", async () => {
    await clickIndex(0);
    // Modifiers on F and B must NOT trigger fullscreen or Quick Collection.
    for (const mods of [["Shift"], ["Alt"], [MOD]]) {
      await page.press("b", {mods});
      assert(await page.eval("okphotosLibrary.quick.size === 0"), `B with ${mods.join("+")} must not toggle Quick Collection`);
    }
    for (const mods of [["Shift"], ["Alt"]]) {
      await page.press("f", {mods});
      assert(await page.eval("okphotosLibrary.fullscreen === false"), `F with ${mods.join("+")} must not enter fullscreen`);
    }

    // Editable fields: filter bar search input, keyword input, sort select, contenteditable.
    await page.press("f", {mods: [MOD]}); // Mod+F opens filter search (not fullscreen)
    await page.waitFor("document.activeElement === document.querySelector('.lib-fb-q')");
    assert(await page.eval("okphotosLibrary.fullscreen === false"), "Mod+F focuses search, not fullscreen");
    await page.press("f");
    await page.press("b");
    assert(await page.eval("okphotosLibrary.fullscreen === false && okphotosLibrary.quick.size === 0"), "F and B ignored in filter search input");
    await page.press("Escape"); // clears input
    await page.press("Escape"); // blurs input

    await page.eval("document.querySelector('.lib-kw-input').focus()");
    await page.press("f");
    await page.press("b");
    assert(await page.eval("okphotosLibrary.fullscreen === false && okphotosLibrary.quick.size === 0"), "F and B ignored in keyword input");
    await page.eval("document.querySelector('.lib-kw-input').value = ''; document.querySelector('.lib-kw-input').blur()");

    await page.eval("document.querySelector('.lib-sort').focus()");
    await page.press("f");
    await page.press("b");
    assert(await page.eval("okphotosLibrary.fullscreen === false && okphotosLibrary.quick.size === 0"), "F and B ignored in select");
    await page.eval("document.querySelector('.lib-sort').blur()");

    await page.eval(`(() => {
      const ce = document.createElement('div');
      ce.id = 'test-ce';
      ce.contentEditable = 'true';
      document.body.append(ce);
      ce.focus();
    })()`);
    await page.press("f");
    await page.press("b");
    assert(await page.eval("okphotosLibrary.fullscreen === false && okphotosLibrary.quick.size === 0"), "F and B ignored in contenteditable");
    await page.eval("document.querySelector('#test-ce').remove(); document.querySelector('.lib-grid').focus()");

    // Dialog open: Cheat Sheet blocks F and B.
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
    await page.press("f");
    await page.press("b");
    assert(await page.eval("okphotosLibrary.fullscreen === false && okphotosLibrary.quick.size === 0"), "F and B ignored while dialog is open");
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.cheat-dialog[open]')");
  });

  await check("Library pass: no exceptions, console errors or CSP violations", async () => {
    const p = await problemsOf(page);
    assert(!p.length, p.join("\n"));
  });
  await page.close();
} finally {
  clearTimeout(watchdog);
  try { await browser?.close(); } catch { /* ignore */ }
  daemon?.kill("SIGTERM");
  staticSrv?.close();
  rmSync(scratch, {recursive: true, force: true});
}

console.log(`library-ui smoke: ${passed} passed, ${failures.length} failed`);
if (failures.length) process.exit(1);
