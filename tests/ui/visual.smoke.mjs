// tests/ui/visual.smoke.mjs - the visual pass of WP-E2: every screen and state of the UI at
// 1280×800, 1920×1080 and a narrow 900×640 window, on the in-browser mock (deterministic data)
// and on the daemon (first run, a library without roots, a library on scratch roots), with
// structural layout assertions instead of pixel baselines:
//
//   - the page never scrolls sideways and nothing sticks out of the window;
//   - no text is cut off without an ellipsis; no two in-flow children of a flex row overlap;
//   - text contrast against its effective background is at least 4.5:1 (3:1 for large text);
//   - Tab reaches only visible elements, and every focused element shows a focus ring;
//   - no exceptions, console errors, CSP violations or unexpected failed requests.
//
//   node tests/ui/visual.smoke.mjs --daemon build/okphotos-native [--shots DIR] [--only mock|daemon] [--screen ID]
//
// With --shots every screen is saved as <backend>-<screen>-<size>.png, for a person to look at.
// The mock data is invented; no screenshot here shows a real photo.
import {harness, assert, MOD} from "./lib/e2.mjs";

const h = await harness("visual");
const only = h.args.only || null;
const onlyScreen = h.args.screen || null;
const SIZES = [{w: 1280, h: 800, id: "1280"}, {w: 1920, h: 1080, id: "1920"}, {w: 900, h: 640, id: "narrow"}];

// Waits until #main (and any open dialog) stops changing for `ms`, at most `max` ms: the screen
// has loaded its data and painted. Toasts and the status area are left out (they tick).
const QUIET = (ms = 250, max = 6000) => `new Promise((resolve) => {
  const t0 = performance.now();
  let last = performance.now();
  const obs = new MutationObserver((list) => { if (list.some((m) => !m.target.closest?.('.toast-host, .toasts, .status-area'))) last = performance.now(); });
  obs.observe(document.body, {subtree: true, childList: true, attributes: true, characterData: true});
  const tick = () => { const now = performance.now(); if (now - last >= ${ms} || now - t0 > ${max}) { obs.disconnect(); requestAnimationFrame(() => requestAnimationFrame(() => resolve(now - t0))); } else setTimeout(tick, 50); };
  tick();
})`;

const libReady = "!!document.querySelector('.lib[data-ready]')";
const stReady = "!!document.querySelector('.st-page[data-ready]')";
const modReady = (m) => `!!document.querySelector('section.module[data-module=${m}]') && !document.querySelector('section.module[data-module=${m}] .module-loading')`;

// Screens: id, how to get there from any other screen, what "ready" means, and an optional
// action (a key) after it is ready. `scope` is what the audit looks at besides the top bar.
const MOCK_SCREENS = [
  {id: "library-grid", hash: "#library/grid?sort=captured_at:asc", ready: `${libReady} && !!document.querySelector('.lib-cell.loaded')`},
  {id: "library-filterbar", hash: "#library/grid?sort=captured_at:asc&rating=ge:1", ready: libReady, key: ["\\"], after: "!!document.querySelector('.lib-filterbar:not([hidden]), .lib-fbar:not([hidden])') || true"},
  {id: "library-loupe", hash: "#library/loupe?sort=captured_at:asc", ready: `${libReady} && okphotosLibrary.state.view === 'loupe'`},
  {id: "library-compare", hash: "#library/compare?sort=captured_at:asc", ready: `${libReady} && okphotosLibrary.state.view === 'compare'`},
  {id: "library-survey", hash: "#library/survey?sort=captured_at:asc", ready: `${libReady} && okphotosLibrary.state.view === 'survey'`},
  {id: "library-empty-filter", hash: "#library/grid?q=zzzz-nothing-matches", ready: libReady},
  {id: "develop", hash: "#develop?id=175", ready: "okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1"},
  {id: "develop-crop", hash: "#develop?id=175", ready: "okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", key: ["r"]},
  {id: "develop-start", hash: "#develop", ready: modReady("develop"), fresh: true},
  {id: "import", hash: "#import", ready: "!!document.querySelector('.imp[data-ready]')"},
  {id: "storage-plan", hash: "#storage", ready: `${stReady} && document.querySelectorAll('.st-group').length >= 4`},
  {id: "storage-ops", hash: "#storage/ops", ready: stReady},
  {id: "storage-verify", hash: "#storage/verify", ready: stReady},
  {id: "storage-trash", hash: "#storage/trash", ready: stReady},
  {id: "storage-usage", hash: "#storage/usage", ready: stReady},
  {id: "backup", hash: "#backup", ready: stReady},
  {id: "backup-restore", hash: "#backup/restore", ready: stReady},
  {id: "settings", hash: "#settings", ready: stReady},
  {id: "settings-activity", hash: "#settings/activity", ready: stReady},
  {id: "settings-system", hash: "#settings/system", ready: stReady},
  {id: "cheatsheet", hash: "#library/grid?sort=captured_at:asc", ready: libReady, key: ["?", {mods: ["Shift"]}], after: "!!document.querySelector('dialog.cheat-dialog[open]')", scope: "dialog[open]"},
  {id: "export-dialog", hash: "#library/grid?sort=captured_at:asc", ready: `${libReady} && !!document.querySelector('.lib-cell.loaded')`, key: ["E", {mods: [MOD, "Shift"]}], after: "!!document.querySelector('dialog[open] .exp, dialog[open] form, dialog[open]')", scope: "dialog[open]"},
];

// The daemon with a library on scratch roots: the imported synthetic source, a starred photo
// (a promotion in the plan), an edit.
const DAEMON_SCREENS = [
  {id: "library-grid", hash: "#library/grid?sort=name:asc", ready: `${libReady} && document.querySelectorAll('.lib-cell').length > 0`},
  {id: "library-loupe", hash: "#library/loupe?sort=name:asc", ready: `${libReady} && okphotosLibrary.state.view === 'loupe'`},
  {id: "library-survey", hash: "#library/survey?sort=name:asc", ready: `${libReady} && okphotosLibrary.state.view === 'survey'`},
  {id: "develop", hash: "#develop?id=1", ready: "okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1"},
  {id: "import", hash: "#import", ready: "!!document.querySelector('.imp[data-ready]')"},
  {id: "storage-plan", hash: "#storage", ready: `${stReady} && document.querySelectorAll('.st-group').length >= 4`},
  {id: "storage-ops", hash: "#storage/ops", ready: stReady},
  {id: "storage-usage", hash: "#storage/usage", ready: stReady},
  {id: "backup", hash: "#backup", ready: stReady},
  {id: "settings", hash: "#settings", ready: stReady},
  {id: "settings-activity", hash: "#settings/activity", ready: stReady},
  {id: "export-dialog", hash: "#library/grid?sort=name:asc", ready: `${libReady} && document.querySelectorAll('.lib-cell').length > 0`, key: ["E", {mods: [MOD, "Shift"]}], after: "!!document.querySelector('dialog[open]')", scope: "dialog[open]"},
];

const FIRST_RUN_SCREENS = [
  {id: "first-library", hash: "#library", ready: modReady("library")},
  {id: "first-storage", hash: "#storage", ready: stReady},
  {id: "first-backup", hash: "#backup", ready: stReady},
  {id: "first-settings", hash: "#settings", ready: stReady},
  {id: "first-import", hash: "#import", ready: modReady("import")},
  {id: "first-develop", hash: "#develop", ready: modReady("develop")},
];

const all = {issues: [], focus: []};

// Closes open dialogs the way a person does (Esc), so the keyboard manager knows.
async function closeDialogs(page) {
  for (let i = 0; i < 4 && await page.eval("!!document.querySelector('dialog[open]')"); i++) {
    await page.eval("document.querySelector('dialog[open]')?.focus(); true");
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog[open]') || true");
  }
  await page.waitFor("!document.querySelector('dialog[open]')", {what: "dialogs closed"});
}

// Visits the screens at every size in one page each and audits them.
async function pass(label, url, screens, {allowFailed = () => false} = {}) {
  for (const size of SIZES) {
    const list = screens.filter((s) => !onlyScreen || s.id === onlyScreen);
    if (!list.length) return;
    const page = await h.page(url, {width: size.w, height: size.h, ready: "!!document.documentElement.dataset.backend && !!document.querySelector('section.module')"});
    for (const s of list) {
      await h.check(`${label} ${s.id} at ${size.id}`, async () => {
        if (s.fresh) { await page.eval("location.hash = '#library/grid'"); await page.waitFor(modReady("library")); }
        await closeDialogs(page);
        await page.eval(`location.hash = ${JSON.stringify(s.hash)}`);
        await page.waitFor(s.ready, {timeout: 20000, what: `${s.id} ready`}).catch(async (err) => {
          throw new Error(`${err.message}; at ${await page.eval("JSON.stringify({hash: location.hash, view: globalThis.okphotosLibrary?.state.view, module: document.querySelector('section.module')?.dataset.module})")}`);
        });
        await page.eval(QUIET());
        if (s.key) {
          await page.eval("document.activeElement?.blur?.(); true");
          await page.press(s.key[0], s.key[1] || {});
          if (s.after) await page.waitFor(s.after, {timeout: 10000, what: `${s.id} after ${s.key[0]}`});
          await page.eval(QUIET());
        }
        await page.eval("document.fonts.ready.then(() => true)");
        await h.shot(page, `${label}-${s.id}-${size.id}.png`);
        const scope = s.scope || "#main";
        const a = await page.audit(scope, {ellipsis: false});
        const top = s.scope ? {issues: []} : await page.audit("header.app-topbar");
        const issues = [...a.issues, ...top.issues];
        for (const i of issues) all.issues.push({where: `${label} ${s.id} ${size.id}`, ...i});
        // Focus: Tab through the first 20 stops of the screen, at the first size only.
        if (size.id === "1280") {
          await page.eval("document.activeElement?.blur?.(); true");
          for (let k = 0; k < 20; k++) {
            await page.press("Tab");
            const f = await page.eval("window.__e2.focusInfo()");
            if (!f.tag) continue;
            if (!f.onScreen || f.hidden || !f.ring) all.focus.push({where: `${label} ${s.id}`, ...f});
          }
          await page.eval("document.activeElement?.blur?.(); true");
        }
        await closeDialogs(page);
        const focusBad = size.id === "1280" ? all.focus.filter((f) => f.where === `${label} ${s.id}`) : [];
        assert(!issues.length && !focusBad.length, [...issues.map((i) => `${i.kind}: ${i.at} ${i.what} – ${i.detail}`), ...focusBad.map((f) => `focus: ${f.tag} ring=${f.ring} onScreen=${f.onScreen} hidden=${f.hidden}`)].slice(0, 12).join("\n"));
      });
    }
    await h.clean(page, `${label} at ${size.id}`, {allow: allowFailed});
    await page.close();
  }
}

try {
  const d = await h.daemon({label: "first"});
  if (!only || only === "mock") {
    await pass("mock", `${d.base}/?mock=1&mock_assets=5000&mock_speed=10#library/grid`, MOCK_SCREENS);
    await pass("mock-first", `${d.base}/?mock=1&mock_library=0#library`, FIRST_RUN_SCREENS);
  }
  if (!only || only === "daemon") {
    await pass("daemon-first", `${d.base}/?mock=0#library`, FIRST_RUN_SCREENS, {allowFailed: (f) => f.status === 409});
    // A library: import the synthetic source through the API, star one photo, edit another.
    const lib = await h.daemon({label: "lib", roots: true});
    await lib.api("PUT", "/api/settings", {cache: {inbox_min_free_bytes: 1073741824}});
    const src = h.source("visual", {files: 6, seed: 5});
    const s = await lib.api("POST", "/api/import/scan", {source: src, dest_folder: "Visual"});
    await lib.job(s.data.job_id);
    const imp = await lib.api("POST", "/api/import", {scan_id: s.data.scan_id, exclude: []});
    await lib.job(imp.data.job_id);
    await lib.api("POST", "/api/assets/marks", {ids: [2], rating: 4});
    await lib.api("POST", "/api/assets/marks", {ids: [3], label: "green"});
    // Thumbnails of RAW files without an embedded preview answer 503 until the daemon renders them.
    await pass("daemon", `${lib.base}/?mock=0#library/grid?sort=name:asc`, DAEMON_SCREENS, {allowFailed: (f) => /^\/img\//.test(f.url) && f.status === 503});
  }
} catch (err) {
  h.fail(err);
}

const byKind = {};
for (const i of all.issues) byKind[i.kind] = (byKind[i.kind] || 0) + 1;
console.log(`visual: ${all.issues.length} layout findings ${JSON.stringify(byKind)}; ${all.focus.length} focus findings`);
const uniq = new Map();
for (const i of all.issues) { const k = `${i.kind} ${i.at} ${i.what}`; if (!uniq.has(k)) uniq.set(k, []); uniq.get(k).push(i.where); }
for (const [k, w] of [...uniq].slice(0, 80)) console.log(`       ${k}  [${w.length}× e.g. ${w[0]}]`);
for (const f of all.focus.slice(0, 40)) console.log(`       focus: ${f.where}: ${f.tag} ring=${f.ring} onScreen=${f.onScreen} hidden=${f.hidden} (${f.outline})`);
await h.finish();
