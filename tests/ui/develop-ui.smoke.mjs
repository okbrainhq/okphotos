// tests/ui/develop-ui.smoke.mjs - browser smoke pass for Develop UI updates:
//   1. Selecting a photo in Develop and switching to Library (tab click, G, E, Mod+Alt+1)
//      syncs the active photo back to Library, preserves Library's folder/filter/sort/view when
//      compatible, and falls back to All Photos when the photo is outside Library's kept scope.
//   2. Develop fullscreen (F / toolbar button / exit button / Esc): viewport-filling stage,
//      live canvas resize, Before/After + Zoom + Left/Right navigation, browser Fullscreen API
//      and rejection fallback, input/modifier guards, and unmount cleanup.
//   3. Selecting Crop from the top toolbar (or R, or Switch to Base & Crop) expands, scrolls
//      below the sticky histogram, and focuses the sidebar Crop panel while Enter/Esc keep working.
//
//   node tests/ui/develop-ui.smoke.mjs [--chrome PATH]
import assert from "node:assert/strict";
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {findChromium, launch} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("develop-ui smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}

const root = new URL("../../internal/server/static/", import.meta.url);
const server = createServer(async (req, res) => {
  const path = new URL(req.url, "http://localhost").pathname;
  const file = path === "/" ? "index.html" : path.replace(/^\/static\//, "");
  const type = {html: "text/html", js: "text/javascript", css: "text/css", woff2: "font/woff2", svg: "image/svg+xml"}[file.split(".").pop()];
  try {
    if (!type || !/^[\w.-]+(\/[\w.-]+)*$/.test(file)) throw Error();
    const body = await readFile(new URL(file, root));
    res.writeHead(200, {"Content-Type": type}).end(body);
  } catch { res.writeHead(404).end(); }
});

const MOD = process.platform === "darwin" ? "Meta" : "Control";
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

const browser = await launch(chrome);
try {
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const base = `http://127.0.0.1:${server.address().port}`;
  const page = await browser.newPage();
  await page.setViewport(1440, 900);

  const libReady = "!!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready";
  const waitDevEdit = (id = null) => page.waitFor(
    `okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1${id != null ? ` && okDevelop.state?.id === ${id}` : ""}`,
    {timeout: 15000, what: id != null ? `Develop edit photo ${id}` : "Develop edit"},
  );

  // ---- 1. Develop -> Library selection sync ----------------------------------------------------
  await page.goto(`${base}/?mock=1&mock_assets=600&mock_speed=20#library/grid?kind=raw&sort=name:desc`);
  await page.waitFor(`${libReady} && !!document.querySelector('.lib-cell.loaded')`, {timeout: 20000, what: "library ready"});

  const ids = await page.eval("okphotosLibrary.source.ids.slice(0, 6)");
  assert.ok(ids.length >= 6, `expected >= 6 raw photos, got ${ids.length}`);

  await check("Develop -> Library tab click syncs the active photo and preserves Library filter/sort/view", async () => {
    await page.eval(`okphotosLibrary.grid.cellFor(${ids[0]}).click()`);
    await page.waitFor(`okphotosLibrary.selection.active === ${ids[0]}`);
    await page.press("d");
    await waitDevEdit(ids[0]);
    await page.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${ids[2]}"]')`, {timeout: 10000});

    // Select a different photo in Develop filmstrip, then step right once more.
    await page.eval(`document.querySelector('.filmstrip-cell[data-id="${ids[2]}"]').click()`);
    await waitDevEdit(ids[2]);
    await page.press("ArrowRight");
    await waitDevEdit(ids[3]);

    // Click the Library tab in the top bar.
    await page.eval("document.querySelector('.module-tab[data-module=library]').click()");
    await page.waitFor(`${libReady} && okphotosLibrary.selection.active === ${ids[3]}`, {timeout: 15000, what: "Library synced to Develop photo"});
    const state = await page.eval("({view: okphotosLibrary.state.view, sort: okphotosLibrary.state.sort, kind: okphotosLibrary.state.filter.kind, active: okphotosLibrary.selection.active})");
    assert.equal(state.view, "grid");
    assert.equal(state.sort, "name:desc");
    assert.deepEqual(state.kind, ["raw"]);
    assert.equal(state.active, ids[3]);
  });

  await check("Develop -> Library preserves Loupe view on tab click and supports G / E / Mod+Alt+1", async () => {
    await page.press("e");
    await page.waitFor("okphotosLibrary.state.view === 'loupe'");
    await page.press("d");
    await waitDevEdit(ids[3]);
    await page.press("ArrowRight");
    await waitDevEdit(ids[4]);

    // Library tab click returns to Loupe showing ids[4].
    await page.eval("document.querySelector('.module-tab[data-module=library]').click()");
    await page.waitFor(`${libReady} && okphotosLibrary.state.view === 'loupe' && okphotosLibrary.selection.active === ${ids[4]}`, {timeout: 15000, what: "Loupe synced to Develop photo"});
    assert.equal(await page.eval("Number(document.querySelector('.lib-viewer .lib-photo')?.dataset.id)"), ids[4]);

    // G from Develop opens Library Grid on Develop's photo; E opens Library Loupe on Develop's photo.
    await page.press("d");
    await waitDevEdit(ids[4]);
    await page.press("ArrowRight");
    await waitDevEdit(ids[5]);
    await page.press("g");
    await page.waitFor(`${libReady} && okphotosLibrary.state.view === 'grid' && okphotosLibrary.selection.active === ${ids[5]}`, {timeout: 15000, what: "G synced to Develop photo"});

    await page.press("d");
    await waitDevEdit(ids[5]);
    await page.press("ArrowLeft");
    await waitDevEdit(ids[4]);
    await page.press("e");
    await page.waitFor(`${libReady} && okphotosLibrary.state.view === 'loupe' && okphotosLibrary.selection.active === ${ids[4]}`, {timeout: 15000, what: "E synced to Develop photo"});

    await page.press("d");
    await waitDevEdit(ids[4]);
    await page.press("ArrowLeft");
    await waitDevEdit(ids[3]);
    await page.press("1", {mods: [MOD, "Alt"]});
    await page.waitFor(`${libReady} && okphotosLibrary.state.view === 'loupe' && okphotosLibrary.selection.active === ${ids[3]}`, {timeout: 15000, what: "Mod+Alt+1 synced to Develop photo"});
  });

  await check("Develop -> Library falls back to All Photos when the Develop photo is outside Library's kept folder", async () => {
    const folders = await page.eval(`(async () => {
      const fs = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
      const out = [];
      for (const f of fs) {
        const res = await okphotosMock.fetch('/api/assets/ids?folder=' + f.id + '&kind=raw').then((r) => r.json());
        if (res.ids.length >= 2) out.push({id: f.id, sample: res.ids[0]});
        if (out.length >= 2) break;
      }
      return out;
    })()`);
    assert.ok(folders.length >= 2, `need 2 folders with RAW photos, got ${JSON.stringify(folders)}`);

    // Put Library on Folder 0.
    await page.press("g");
    await page.waitFor("okphotosLibrary.state.view === 'grid'");
    await page.eval(`location.hash = '#library/grid?folder=${folders[0].id}'`);
    await page.waitFor(`${libReady} && okphotosLibrary.state.folder === ${folders[0].id}`, {timeout: 15000, what: "Library on folder 0"});

    // Open Develop directly on a photo from Folder 1 (not in Folder 0).
    await page.eval(`location.hash = '#develop?id=${folders[1].sample}&folder=${folders[1].id}'`);
    await waitDevEdit(folders[1].sample);

    // Click Library tab: must fall back to All Photos so Folder 1's photo is selected!
    await page.eval("document.querySelector('.module-tab[data-module=library]').click()");
    await page.waitFor(`${libReady} && okphotosLibrary.selection.active === ${folders[1].sample} && okphotosLibrary.state.folder === null`, {timeout: 15000, what: "Library fell back to All Photos to select Develop photo"});

    // Explicit Library deep link still respects its own route rather than inheriting kept state.
    await page.eval(`location.hash = '#library/grid?folder=${folders[0].id}'`);
    await page.waitFor(`${libReady} && okphotosLibrary.state.folder === ${folders[0].id}`, {timeout: 15000});
    await page.eval(`location.hash = '#library/grid?id=${folders[1].sample}'`);
    await page.waitFor(`${libReady} && okphotosLibrary.state.folder === null && okphotosLibrary.selection.active === ${folders[1].sample}`, {timeout: 15000, what: "explicit deep link not overwritten by kept folder"});
  });

  await check("Develop -> Library handoff resolves without waiting for slow metadata and never overwrites a newer user filter", async () => {
    const folders = await page.eval(`(async () => {
      const fs = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
      const out = [];
      for (const f of fs) {
        const res = await okphotosMock.fetch('/api/assets/ids?folder=' + f.id + '&kind=raw').then((r) => r.json());
        if (res.ids.length >= 2) out.push({id: f.id, sample: res.ids[0]});
        if (out.length >= 2) break;
      }
      return out;
    })()`);
    assert.ok(folders.length >= 2);

    // Put Library on Folder 0, then jump to Develop on a photo from Folder 1.
    await page.eval(`location.hash = '#library/grid?folder=${folders[0].id}'`);
    await page.waitFor(`${libReady} && okphotosLibrary.state.folder === ${folders[0].id}`, {timeout: 15000});
    await page.eval(`location.hash = '#develop?id=${folders[1].sample}&folder=${folders[1].id}'`);
    await waitDevEdit(folders[1].sample);

    // Delay /api/keywords while returning to Library; initial handoff must finish and allow a
    // user filter change before /api/keywords resolves, without overwriting the new filter.
    await page.eval(`(async () => {
      const api = await import('/static/api.js');
      const m = globalThis.okphotosMock;
      window.__kwHit = false;
      window.__kwGate = new Promise((r) => { window.__releaseKw = r; });
      api.setBackend({mode: 'mock', EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
        if (path === '/api/keywords') {
          window.__kwHit = true;
          await window.__kwGate;
        }
        return m.fetch(path, init);
      }});
    })()`);
    try {
      await page.eval("document.querySelector('.module-tab[data-module=library]').click()");
      await page.waitFor(`window.__kwHit && !!document.querySelector('.lib')?.dataset.ready && document.querySelector('.lib')?.dataset.active === '${folders[1].sample}'`, {timeout: 15000, what: "handoff settled while /api/keywords still pending"});

      // User immediately selects Folder 0 in the left panel before /api/keywords finishes.
      await page.waitFor(`!!document.querySelector('.lib-tree-row[data-folder="${folders[0].id}"]')`, {timeout: 10000});
      await page.eval(`document.querySelector('.lib-tree-row[data-folder="${folders[0].id}"]').click()`);
      await page.waitFor(`location.hash.includes('folder=${folders[0].id}')`, {timeout: 10000, what: "user switched to folder 0"});

      // Release delayed /api/keywords and verify user's Folder 0 filter survives!
      await page.eval("window.__releaseKw()");
      await page.waitFor(`${libReady} && okphotosLibrary.state.folder === ${folders[0].id}`, {timeout: 15000, what: "Library finished start with user folder preserved"});
      assert.equal(await page.eval("okphotosLibrary.state.folder"), folders[0].id, "delayed /api/keywords must not overwrite user folder");
    } finally {
      await page.eval(`(async () => {
        window.__releaseKw?.();
        const api = await import('/static/api.js');
        const m = globalThis.okphotosMock;
        api.setBackend({mode: 'mock', fetch: m.fetch, EventSource: m.EventSource, imageURL: m.imageURL});
      })()`);
    }
  });

  // ---- 2. Develop Fullscreen (F) ----------------------------------------------------------------
  await page.eval(`location.hash = '#develop?id=${ids[0]}&ids=${ids.slice(0, 4).join(",")}'`);
  await waitDevEdit(ids[0]);
  await page.eval(`document.querySelector('.filmstrip-cell[data-id="${ids[0]}"]').click()`);
  await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");

  await check("Develop fullscreen: toolbar icon and exit icon toggle full-viewport stage and resize canvas", async () => {
    const before = await page.eval("(() => { const r = document.querySelector('.dev-stage').getBoundingClientRect(); return {w: r.width, h: r.height, cw: okDevelop.state.view.C.w}; })()");
    assert.ok(before.w < 1440 && before.h < 900, `expected stage smaller than viewport initially: ${JSON.stringify(before)}`);

    await page.eval("document.querySelector('.dev-fullscreen-btn').click()");
    await page.waitFor("okDevelop.state.fullscreen === true && document.querySelector('.develop').dataset.fullscreen === '1' && !document.querySelector('.dev-fs-exit').hidden", {what: "Develop fullscreen opened via icon"});
    await page.waitFor("okDevelop.state.view.C.w >= innerWidth && okDevelop.state.view.C.h >= innerHeight", {what: "canvas resized to fullscreen"});

    const fsInfo = await page.eval(`(() => {
      const st = document.querySelector('.dev-stage').getBoundingClientRect();
      const ex = document.querySelector('.dev-fs-exit').getBoundingClientRect();
      return {w: st.width, h: st.height, vw: innerWidth, vh: innerHeight, exLeft: ex.left, exTop: ex.top};
    })()`);
    assert.equal(fsInfo.w, fsInfo.vw);
    assert.equal(fsInfo.h, fsInfo.vh);
    assert.ok(fsInfo.exLeft < 40 && fsInfo.exTop < 40, `exit button not top-left: ${JSON.stringify(fsInfo)}`);

    await page.eval("document.querySelector('.dev-fs-exit').click()");
    await page.waitFor("okDevelop.state.fullscreen === false && document.querySelector('.dev-fs-exit').hidden", {what: "Develop fullscreen closed via exit icon"});
    await page.waitFor(`okDevelop.state.view.C.w <= ${before.cw + 4}`, {what: "canvas resized back on exit"});
  });

  await check("Develop fullscreen: F toggles, Before/After doesn't overlap exit button, Z zoom and Left/Right work, Esc exits", async () => {
    await page.press("f");
    await page.waitFor("okDevelop.state.fullscreen === true");

    // Before/After badge does not overlap the top-left exit button.
    await page.press("\\");
    await page.waitFor("okDevelop.state.before === true && !document.querySelector('.dev-before-badge').hidden");
    const overlap = await page.eval(`(() => {
      const a = document.querySelector('.dev-fs-exit').getBoundingClientRect();
      const b = document.querySelector('.dev-before-badge').getBoundingClientRect();
      return !(b.left >= a.right || a.left >= b.right || b.top >= a.bottom || a.top >= b.bottom);
    })()`);
    assert.equal(overlap, false, "Before badge must not overlap fullscreen exit button");
    await page.press("\\");
    await page.waitFor("okDevelop.state.before === false");

    // Zoom (Z) works in fullscreen.
    await page.press("z");
    await page.waitFor("okDevelop.state.view.mode === '1:1'");
    await page.press("z");
    await page.waitFor("okDevelop.state.view.mode === 'fit'");

    // Right / Left arrows step photos while staying in fullscreen.
    await page.press("ArrowRight");
    await waitDevEdit(ids[1]);
    assert.equal(await page.eval("okDevelop.state.fullscreen"), true, "stayed in fullscreen after ArrowRight");
    await page.press("ArrowLeft");
    await waitDevEdit(ids[0]);
    assert.equal(await page.eval("okDevelop.state.fullscreen"), true, "stayed in fullscreen after ArrowLeft");

    // Esc exits fullscreen.
    await page.press("Escape");
    await page.waitFor("okDevelop.state.fullscreen === false");

    // F enters and F exits again.
    await page.press("f");
    await page.waitFor("okDevelop.state.fullscreen === true");
    await page.press("f");
    await page.waitFor("okDevelop.state.fullscreen === false");
  });

  await check("Develop fullscreen: supports browser Fullscreen API, rejection fallback, Esc priority with tools, guards, and unmount cleanup", async () => {
    // 1. Rejection fallback path.
    await page.eval(`(() => {
      window.__origReqFS = document.documentElement.requestFullscreen;
      window.__origExitFS = document.exitFullscreen;
      document.documentElement.requestFullscreen = () => Promise.reject(new Error('denied'));
    })()`);
    await page.press("f");
    await page.waitFor("okDevelop.state.fullscreen === true && document.querySelector('.develop').dataset.fullscreenMode === 'fallback'");
    await page.press("Escape");
    await page.waitFor("okDevelop.state.fullscreen === false");

    // 2. Native browser fullscreen + fullscreenchange exit path.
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
    await page.waitFor("okDevelop.state.fullscreen === true && document.querySelector('.develop').dataset.fullscreenMode === 'browser'");
    await page.eval("window.__triggerBrowserExit()");
    await page.waitFor("okDevelop.state.fullscreen === false && document.querySelector('.dev-fs-exit').hidden");
    await page.eval(`(() => {
      delete document.fullscreenElement;
      document.documentElement.requestFullscreen = window.__origReqFS;
      document.exitFullscreen = window.__origExitFS;
    })()`);

    // 3. Crop + Fullscreen interplay: F while cropping asks to finish crop first; R while in fullscreen exits fullscreen and opens crop.
    await page.press("r");
    await page.waitFor("okDevelop.state.tool === 'crop'");
    await page.press("f");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => t.textContent.includes('Finish the crop first'))", {what: "Finish crop toast"});
    assert.equal(await page.eval("okDevelop.state.fullscreen"), false, "F does not enter fullscreen while crop draft is open");
    await page.press("Escape");
    await page.waitFor("okDevelop.state.tool === null");
    await page.press("f");
    await page.waitFor("okDevelop.state.fullscreen === true");
    await page.press("r");
    await page.waitFor("okDevelop.state.fullscreen === false && okDevelop.state.tool === 'crop'", {what: "R exited fullscreen and opened crop"});
    await page.press("Escape");
    await page.waitFor("okDevelop.state.tool === null");

    // 4. Modifiers and text inputs must NOT toggle fullscreen.
    for (const mods of [["Shift"], ["Alt"], [MOD]]) {
      await page.press("f", {mods});
      assert.equal(await page.eval("okDevelop.state.fullscreen"), false, `F with ${mods.join("+")} must not enter fullscreen`);
    }
    await page.eval("document.querySelector('.dev-slider[data-param=contrast] .slider-value').click()");
    await page.waitFor("!!document.querySelector('.dev-slider[data-param=contrast] input.slider-edit')");
    await page.press("f");
    assert.equal(await page.eval("okDevelop.state.fullscreen"), false, "F ignored while typing in slider input");
    await page.press("Escape");
    await page.waitFor("!document.querySelector('.dev-slider[data-param=contrast] input.slider-edit')");

    // 5. Leaving Develop while in fullscreen cleans up cleanly.
    await page.press("f");
    await page.waitFor("okDevelop.state.fullscreen === true");
    await page.press("g");
    await page.waitFor(`${libReady} && okphotosLibrary.selection.active === ${ids[0]}`);
    assert.equal(await page.eval("!!document.querySelector('.develop[data-fullscreen]')"), false);
  });

  // ---- 3. Crop tool from top focuses sidebar Crop panel ----------------------------------------
  await page.eval(`location.hash = '#develop?id=${ids[0]}&ids=${ids.slice(0, 4).join(",")}'`);
  await waitDevEdit(ids[0]);
  await page.eval(`document.querySelector('.filmstrip-cell[data-id="${ids[0]}"]').click()`);
  await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");

  const checkCropVisibleAndFocused = async (label) => {
    const info = await page.eval(`(() => {
      const scroller = document.querySelector('aside[data-side=right] .side-panel-scroll');
      const hist = document.querySelector('.histogram');
      const crop = document.getElementById('dev-panel-crop');
      const sr = scroller.getBoundingClientRect();
      const hr = hist.getBoundingClientRect();
      const cr = crop.getBoundingClientRect();
      const done = crop.querySelector('.crop-done').getBoundingClientRect();
      return {
        open: crop.open,
        activeClass: crop.classList.contains('crop-active'),
        focused: document.activeElement === crop,
        scrollTop: scroller.scrollTop,
        cropTop: cr.top,
        histBottom: hr.bottom,
        scrollerBottom: sr.bottom,
        doneBottom: done.bottom,
      };
    })()`);
    assert.equal(info.open, true, `${label}: crop panel must open (${JSON.stringify(info)})`);
    assert.equal(info.activeClass, true, `${label}: crop panel must have crop-active class`);
    assert.equal(info.focused, true, `${label}: crop panel must receive focus (${JSON.stringify(info)})`);
    assert.ok(info.scrollTop > 0, `${label}: right sidebar must scroll to crop panel (${JSON.stringify(info)})`);
    assert.ok(info.cropTop >= info.histBottom - 2, `${label}: crop panel top (${info.cropTop}) must not be hidden under sticky histogram (${info.histBottom})`);
    assert.ok(info.doneBottom <= info.scrollerBottom, `${label}: crop controls must be visible in sidebar viewport (${JSON.stringify(info)})`);
  };

  await check("Crop tool button from top toolbar expands, scrolls below sticky histogram, and focuses sidebar Crop panel", async () => {
    await page.eval(`(() => {
      const scroller = document.querySelector('aside[data-side=right] .side-panel-scroll');
      const crop = document.getElementById('dev-panel-crop');
      crop.open = false;
      scroller.scrollTop = 0;
    })()`);
    await page.eval("document.querySelector('.dev-tools button[aria-label=\"Crop tool\"]').click()");
    await page.waitFor("okDevelop.state.tool === 'crop'");
    await checkCropVisibleAndFocused("top crop button");

    // Escape cancels crop cleanly while focused on #dev-panel-crop.
    await page.press("Escape");
    await page.waitFor("okDevelop.state.tool === null");

    // R shortcut also opens, scrolls, and focuses collapsed/offscreen Crop panel; Enter commits.
    await page.eval(`(() => {
      const scroller = document.querySelector('aside[data-side=right] .side-panel-scroll');
      const crop = document.getElementById('dev-panel-crop');
      crop.open = false;
      scroller.scrollTop = 0;
      document.activeElement?.blur();
    })()`);
    await page.press("r");
    await page.waitFor("okDevelop.state.tool === 'crop'");
    await checkCropVisibleAndFocused("R shortcut");
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null");
  });

  await check("Crop from top while on a brush layer does not focus Crop until Switch to Base & Crop is accepted", async () => {
    // Add a brush layer and finish painting so a local layer is selected.
    await page.press("k");
    await page.waitFor("okDevelop.state.tool === 'brush' && okDevelop.state.selectedLayer === 0");
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null && okDevelop.state.selectedLayer === 0");

    // Collapse Crop panel and scroll to top.
    await page.eval(`(() => {
      const scroller = document.querySelector('aside[data-side=right] .side-panel-scroll');
      const crop = document.getElementById('dev-panel-crop');
      crop.open = false;
      scroller.scrollTop = 0;
    })()`);

    // Click top toolbar Crop button: blocked by layer, toast shown, crop remains closed.
    await page.eval("document.querySelector('.dev-tools button[aria-label=\"Crop tool\"]').click()");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => t.textContent.includes('Switch to Base & Crop'))", {what: "Switch to Base & Crop toast"});
    assert.equal(await page.eval("okDevelop.state.tool"), null);
    assert.equal(await page.eval("document.getElementById('dev-panel-crop').open"), false);

    // Click "Switch to Base & Crop" toast button: now switches to Base and opens/scrolls/focuses Crop!
    await page.eval("[...document.querySelectorAll('.toast button')].find((b) => b.textContent.includes('Switch to Base & Crop')).click()");
    await page.waitFor("okDevelop.state === null ? false : okDevelop.state.tool === 'crop' && okDevelop.state.selectedLayer === -1");
    await checkCropVisibleAndFocused("Switch to Base & Crop");
    await page.press("Escape");
    await page.waitFor("okDevelop.state.tool === null");
  });

  await check("Develop toolbar never wraps or shifts layout during edits and save-state changes", async () => {
    for (const width of [1280, 1110]) {
      await page.setViewport(width, 900);
      await page.waitFor("okDevelop.state?.saveState === 'saved'", {timeout: 10000, what: `saved at ${width}px`});
      const readMetrics = () => page.eval(`(() => {
        const tb = document.querySelector('.dev-toolbar').getBoundingClientRect();
        const st = document.querySelector('.dev-stage').getBoundingClientRect();
        const tl = document.querySelector('.dev-tools').getBoundingClientRect();
        const sb = document.querySelector('.dev-save').getBoundingClientRect();
        return {
          tbH: Math.round(tb.height),
          stTop: Math.round(st.top),
          tlX: Math.round(tl.x),
          tlW: Math.round(tl.width),
          sbW: Math.round(sb.width),
          state: document.querySelector('.dev-save').dataset.state,
        };
      })()`);
      const before = await readMetrics();
      assert.equal(before.tbH, 44, `toolbar height at ${width}px before edit`);

      await page.eval(`(() => {
        const inp = document.querySelector('[data-param=contrast] input[type=range]');
        inp.value = String(Number(inp.value) === 15 ? 5 : 15);
        inp.dispatchEvent(new Event('input', {bubbles: true}));
        inp.dispatchEvent(new Event('change', {bubbles: true}));
      })()`);
      const during = await readMetrics();
      assert.equal(during.tbH, before.tbH, `toolbar height stayed fixed during edit at ${width}px`);
      assert.equal(during.stTop, before.stTop, `stage top stayed fixed during edit at ${width}px`);
      assert.equal(during.tlX, before.tlX, `toolbar tools X stayed fixed during edit at ${width}px`);
      assert.equal(during.tlW, before.tlW, `toolbar tools width stayed fixed during edit at ${width}px`);
      assert.equal(during.sbW, before.sbW, `save badge width stayed fixed during edit at ${width}px`);

      await page.waitFor("okDevelop.state?.saveState === 'saved'", {timeout: 10000, what: `resaved at ${width}px`});
      const after = await readMetrics();
      assert.equal(after.tbH, before.tbH, `toolbar height stayed fixed after save at ${width}px`);
      assert.equal(after.stTop, before.stTop, `stage top stayed fixed after save at ${width}px`);
    }
    await page.setViewport(1440, 900);
  });

  await check("Develop left and right side panels never change size or jiggle when switching photos", async () => {
    const vcId = await page.eval(`(async () => {
      const r = await okphotosMock.fetch('/api/assets/virtual-copy', {
        method: 'POST',
        headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'},
        body: JSON.stringify({ids: [${ids[0]}]}),
      }).then((x) => x.json());
      return r.assets[0].id;
    })()`);
    const diverse = await page.eval(`(async () => {
      const res = await okphotosMock.fetch('/api/assets?kind=raw&limit=200').then((r) => r.json());
      const seen = new Set();
      const picks = [${ids[0]}, ${vcId}];
      for (const a of res.items) {
        const key = [a.model, a.lens, a.folder_id].join('|');
        if (!seen.has(key) && !picks.includes(a.id)) { seen.add(key); picks.push(a.id); }
        if (picks.length >= 7) break;
      }
      return picks;
    })()`);
    assert.ok(diverse.length >= 4, `expected diverse photos, got ${JSON.stringify(diverse)}`);

    // Include a short viewport with classic-width scrollbars to verify scrollbar-gutter stability too.
    await page.setViewport(1280, 620);
    await page.eval(`(() => {
      const st = document.createElement('style');
      st.id = 'test-classic-scrollbars';
      st.textContent = '::-webkit-scrollbar { width: 12px; height: 12px; }';
      document.head.append(st);
    })()`);
    try {
      await page.eval(`location.hash = '#develop?id=${diverse[0]}&ids=${diverse.join(",")}'`);
      await waitDevEdit(diverse[0]);
      await page.eval(`document.querySelector('.filmstrip-cell[data-id="${diverse[0]}"]')?.click()`);
      await page.waitFor("okDevelop.state.selection.length === 1");

      for (const [lw, rw] of [[240, 310], [200, 260]]) {
        await page.eval(`(() => {
          const l = document.querySelector('aside[data-side=left]');
          const r = document.querySelector('aside[data-side=right]');
          l.style.width = l.style.flexBasis = '${lw}px';
          r.style.width = r.style.flexBasis = '${rw}px';
        })()`);

        const measure = () => page.eval(`(() => {
          const g = (sel) => {
            const el = document.querySelector(sel);
            const b = el.getBoundingClientRect();
            return {w: +b.width.toFixed(1), h: +b.height.toFixed(1), cw: el.clientWidth, sw: el.scrollWidth};
          };
          const dts = [...document.querySelectorAll('.dev-info dt')].map((d) => +d.getBoundingClientRect().width.toFixed(1));
          return {
            leftAside: g('aside[data-side=left]'),
            leftScroll: g('aside[data-side=left] .side-panel-scroll'),
            leftPhoto: g('#dev-left-photo'),
            devInfo: g('.dev-info'),
            dtWidths: [...new Set(dts)],
            rightAside: g('aside[data-side=right]'),
            rightScroll: g('aside[data-side=right] .side-panel-scroll'),
            histogram: g('.histogram'),
            histInfo: g('.histogram-info'),
            profile: g('.profile-readout'),
            cropSize: g('.crop-size'),
          };
        })()`);

        // Settle observer after resizing sidebars, then clear initial callback.
        await page.eval(`(() => {
          window.__panelResizes = [];
          window.__panelRO?.disconnect();
          const sels = [
            'aside[data-side=left]',
            'aside[data-side=left] .side-panel-scroll',
            '#dev-left-photo',
            '.dev-info',
            'aside[data-side=right]',
            'aside[data-side=right] .side-panel-scroll',
            '.histogram',
            '.histogram-info',
            '.profile-readout',
          ];
          window.__panelRO = new ResizeObserver((entries) => {
            for (const e of entries) {
              const b = e.target.getBoundingClientRect();
              window.__panelResizes.push({
                id: e.target.id || e.target.className,
                w: +b.width.toFixed(1),
                h: +b.height.toFixed(1),
              });
            }
          });
          for (const s of sels) { const el = document.querySelector(s); if (el) window.__panelRO.observe(el); }
        })()`);
        await new Promise((r) => setTimeout(r, 80));
        await page.eval("window.__panelResizes.length = 0");

        const baseline = await measure();
        assert.equal(baseline.leftScroll.sw <= baseline.leftScroll.cw, true, `left scroll no horizontal overflow at ${lw}px: ${JSON.stringify(baseline.leftScroll)}`);
        assert.equal(baseline.rightScroll.sw <= baseline.rightScroll.cw, true, `right scroll no horizontal overflow at ${rw}px: ${JSON.stringify(baseline.rightScroll)}`);

        for (let i = 1; i < diverse.length; i++) {
          await page.press("ArrowRight");
          await waitDevEdit(diverse[i]);
          await new Promise((r) => setTimeout(r, 120));
          const cur = await measure();
          assert.deepEqual(cur.leftAside, baseline.leftAside, `left aside size unchanged on photo ${diverse[i]} (${lw}px)`);
          assert.deepEqual(cur.leftScroll, baseline.leftScroll, `left scroll size unchanged on photo ${diverse[i]} (${lw}px)`);
          assert.deepEqual(cur.leftPhoto, baseline.leftPhoto, `left photo info panel size unchanged on photo ${diverse[i]} (${lw}px)`);
          assert.deepEqual(cur.devInfo, baseline.devInfo, `dev-info size unchanged on photo ${diverse[i]} (${lw}px)`);
          assert.deepEqual(cur.dtWidths, baseline.dtWidths, `dev-info label column width unchanged on photo ${diverse[i]} (${lw}px)`);
          assert.deepEqual(cur.rightAside, baseline.rightAside, `right aside size unchanged on photo ${diverse[i]} (${rw}px)`);
          assert.deepEqual(cur.rightScroll, baseline.rightScroll, `right scroll size unchanged on photo ${diverse[i]} (${rw}px)`);
          assert.deepEqual(cur.histogram, baseline.histogram, `histogram size unchanged on photo ${diverse[i]} (${rw}px)`);
          assert.deepEqual(cur.histInfo, baseline.histInfo, `histogram info size unchanged on photo ${diverse[i]} (${rw}px)`);
          assert.deepEqual(cur.profile, baseline.profile, `profile readout size unchanged on photo ${diverse[i]} (${rw}px)`);
          assert.equal(cur.cropSize.h, baseline.cropSize.h, `crop size line height unchanged on photo ${diverse[i]} (${rw}px)`);
        }

        const midSwitchResizes = await page.eval("window.__panelResizes");
        assert.deepEqual(midSwitchResizes, [], `expected zero mid-switch resize events at ${lw}/${rw}px`);

        // Step back to diverse[0] for next width iteration.
        await page.eval(`location.hash = '#develop?id=${diverse[0]}&ids=${diverse.join(",")}'`);
        await waitDevEdit(diverse[0]);
      }
    } finally {
      await page.eval(`(() => {
        window.__panelRO?.disconnect();
        document.getElementById('test-classic-scrollbars')?.remove();
        const l = document.querySelector('aside[data-side=left]');
        const r = document.querySelector('aside[data-side=right]');
        if (l) l.style.width = l.style.flexBasis = '240px';
        if (r) r.style.width = r.style.flexBasis = '310px';
      })()`);
      await page.setViewport(1440, 900);
    }
  });

  // ---- 4. Switch stability, multi-select lock, unsupported/error & smooth histogram -------------
  const putEdit = (id, params, label = "Seed") => page.eval(`okphotosMock.fetch('/api/assets/${id}/edit', {
    method: 'PUT', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'},
    body: JSON.stringify({params: ${JSON.stringify(params)}, label: ${JSON.stringify(label)}}),
  }).then((r) => r.json())`);
  const restoreMockBackend = () => page.eval(`(async () => {
    const api = await import('/static/api.js');
    const m = globalThis.okphotosMock;
    api.setBackend({mode: 'mock', fetch: m.fetch, EventSource: m.EventSource, imageURL: m.imageURL});
  })()`);
  const readNonEditable = () => page.eval(`(() => {
    const cv = document.querySelector('.histogram-canvas');
    const px = cv.getContext('2d').getImageData(0, 0, cv.width || 1, cv.height || 1).data;
    let histNonZero = 0;
    for (let i = 3; i < px.length; i += 4) if (px[i] > 0) histNonZero++;
    return {
      panelsDisabled: document.querySelector('.dev-panels').classList.contains('disabled'),
      resetDisabled: document.querySelector('[data-action=reset]').disabled,
      histState: document.querySelector('.histogram').dataset.state,
      histNonZero,
      targetHidden: document.querySelector('.layer-target-bar').hidden,
      globalLockHidden: [...document.querySelectorAll('.global-lock-bar')].every((n) => n.hidden),
      historyItems: document.querySelectorAll('.history-list .dev-item').length,
    };
  })()`);

  await check("Develop photo switch keeps left buttons and right panels visually steady, preserves focus/scroll, blocks stale edits, and closes active drags", async () => {
    const [pA, pB, pC] = ids;
    await putEdit(pA, {v: 1, exposure: 0.4}, "Step 1");
    await putEdit(pA, {v: 1, exposure: 0.4, contrast: 10}, "Step 2");
    await putEdit(pA, {v: 1, exposure: 0.4, contrast: 10, shadows: 15}, "Step 3");
    await putEdit(pA, {v: 1, exposure: 0.4, contrast: 10, shadows: 15, highlights: -10}, "Step 4");
    await putEdit(pB, null, "Reset");
    await putEdit(pC, {v: 1, exposure: -0.6}, "C1");
    await putEdit(pC, {v: 1, exposure: -0.6, contrast: -15}, "C2");
    await putEdit(pC, {v: 1, exposure: -0.6, contrast: -15, vibrance: 20}, "C3");

    await page.eval(`(() => {
      const d = okphotosMock.control.state.develop;
      const origOpen = d.open.bind(d);
      window.__restoreSwitchOpen = () => { d.open = origOpen; };
      d.open = (body) => {
        const res = origOpen(body);
        if ([${pA}, ${pB}, ${pC}].includes(body.id) && res.capabilities?.lens) {
          res.capabilities.lens = {distortion: true, vignette: false, ca: true};
        }
        return res;
      };
    })()`);

    try {
      await page.eval(`location.hash = '#develop?id=${pB}&ids=${pA},${pB},${pC}'`);
      await waitDevEdit(pB);
      await page.eval(`location.hash = '#develop?id=${pA}&ids=${pA},${pB},${pC}'`);
      await waitDevEdit(pA);
      await page.eval(`document.querySelector('.filmstrip-cell[data-id="${pA}"]')?.click()`);
      await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
      await page.waitFor("document.querySelectorAll('.history-saved .dev-item').length >= 4 && document.querySelectorAll('.preset-list .dev-item').length >= 1", {timeout: 10000, what: "saved history & presets loaded"});

      await page.eval(`(() => {
        document.querySelector('aside[data-side=right] .side-panel-scroll').scrollTop = 120;
        const reset = document.querySelector('[data-action=reset]');
        reset.focus({preventScroll: true});
        window.__refs = {
          reset,
          resetSpan: reset.querySelector('span'),
          baseRow: document.querySelector('.layer-row-base'),
          baseBtn: document.querySelector('[data-layer-select="-1"]'),
          expInput: document.querySelector('.dev-slider[data-param=exposure] input'),
          firstInfoDD: document.querySelector('.dev-info dd'),
        };
        window.__effOpacity = (el) => {
          let o = 1;
          for (let n = el; n && n.nodeType === 1; n = n.parentElement) o *= Number(getComputedStyle(n).opacity);
          return +o.toFixed(3);
        };
        window.__rect = (sel) => {
          const b = document.querySelector(sel).getBoundingClientRect();
          return {x: +b.x.toFixed(1), y: +b.y.toFixed(1), w: +b.width.toFixed(1), h: +b.height.toFixed(1)};
        };
      })()`);

      const snapshotUI = () => page.eval(`(() => {
        const g = window.__rect;
        const o = window.__effOpacity;
        const more = document.querySelector('.preset-list .dev-item-more');
        return {
          rects: {
            settings: g('#dev-left-settings'), copy: g('[data-action=copy]'), paste: g('[data-action=paste]'),
            sync: g('[data-action=sync]'), reset: g('[data-action=reset]'),
            histogram: g('.histogram'), layers: g('#dev-panel-layers'), basic: g('#dev-panel-basic'),
          },
          opacity: {
            reset: o(document.querySelector('[data-action=reset]')),
            presetMore: more ? +Number(getComputedStyle(more).opacity).toFixed(3) : 0,
          },
          disabled: {
            sync: document.querySelector('[data-action=sync]').disabled,
            distortion: document.querySelector('.lens-row .check[data-param="lens.distortion"] input').disabled,
            vignette: document.querySelector('.lens-row .check[data-param="lens.vignette"] input').disabled,
          },
          scrollTop: Math.round(document.querySelector('aside[data-side=right] .side-panel-scroll').scrollTop),
          focusKept: document.activeElement === window.__refs.reset,
        };
      })()`);

      const baseSnap = await snapshotUI();
      assert.equal(baseSnap.opacity.reset, 1);
      assert.equal(baseSnap.opacity.presetMore, 0);
      assert.equal(baseSnap.disabled.sync, true);
      assert.equal(baseSnap.disabled.distortion, false);
      assert.equal(baseSnap.disabled.vignette, true);
      assert.ok(baseSnap.scrollTop > 0);
      assert.equal(baseSnap.focusKept, true);

      await page.eval(`(async () => {
        const api = await import('/static/api.js');
        const m = globalThis.okphotosMock;
        window.__gates = {openHit: false, openRelease: null, histRelease: null, cHistHit: false, cHistRelease: null};
        api.setBackend({mode: 'mock', EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
          if (path === '/api/develop/open' && JSON.parse(init.body).id === ${pB}) {
            window.__gates.openHit = true;
            await new Promise((r) => { window.__gates.openRelease = r; });
          } else if (path.startsWith('/api/assets/${pB}/edit/history')) {
            await new Promise((r) => { window.__gates.histRelease = r; });
          } else if (path.startsWith('/api/assets/${pC}/edit/history')) {
            window.__gates.cHistHit = true;
            await new Promise((r) => { window.__gates.cHistRelease = r; });
          }
          return m.fetch(path, init);
        }});
        window.__switchSamples = [];
        window.__sampling = true;
        const sample = () => {
          const o = window.__effOpacity;
          const more = document.querySelector('.preset-list .dev-item-more');
          const rb = window.__rect('[data-action=reset]');
          window.__switchSamples.push({
            minOp: Math.min(...['[data-action=reset]', '[data-action=copy]', '.preset-list .dev-item', '.histogram', '.dev-panels', '.dev-slider[data-param=exposure]', '.curve-editor', '#dev-panel-layers'].map((s) => o(document.querySelector(s)))),
            moreOp: more ? +Number(getComputedStyle(more).opacity).toFixed(3) : 0,
            syncDisabled: document.querySelector('[data-action=sync]').disabled,
            vigDisabled: document.querySelector('.lens-row .check[data-param="lens.vignette"] input').disabled,
            distDisabled: document.querySelector('.lens-row .check[data-param="lens.distortion"] input').disabled,
            resetX: rb.x, resetY: rb.y, settingsY: window.__rect('#dev-left-settings').y,
            focusKept: document.activeElement === window.__refs.reset,
          });
          if (window.__sampling) requestAnimationFrame(sample);
        };
        requestAnimationFrame(sample);
      })()`);

      await page.press("ArrowRight");
      await page.waitFor("window.__gates.openHit === true", {timeout: 10000, what: "pB open gated"});
      await new Promise((r) => setTimeout(r, 70));

      // Attempt stale click on Reset and lens checkbox while pB is still loading: must be blocked!
      const blocked = await page.eval(`(() => {
        document.querySelector('[data-action=reset]').click();
        const cb = document.querySelector('.lens-row .check[data-param="lens.distortion"] input');
        const before = cb.checked;
        cb.click();
        return {mode: okDevelop.state?.mode, before, after: cb.checked};
      })()`);
      assert.equal(blocked.mode, "loading");
      assert.equal(blocked.after, blocked.before, "lens checkbox must not toggle while switching");

      await page.eval("window.__gates.openRelease()");
      await waitDevEdit(pB);
      await new Promise((r) => setTimeout(r, 50));
      const afterBOpen = await snapshotUI();
      await page.eval("window.__gates.histRelease?.()");

      // Switch pB -> pC holding pC's delayed saved history, then release: Settings must never shift!
      await page.press("ArrowRight");
      await waitDevEdit(pC);
      await page.waitFor("window.__gates.cHistHit === true", {timeout: 10000, what: "pC history gated"});
      const beforeCHist = await snapshotUI();
      await page.eval("window.__gates.cHistRelease()");
      await page.waitFor("document.querySelectorAll('.history-saved .dev-item').length >= 3", {timeout: 10000, what: "pC saved history loaded"});
      await new Promise((r) => setTimeout(r, 50));
      const afterCHist = await snapshotUI();

      await page.eval("window.__sampling = false");
      const samples = await page.eval("window.__switchSamples");
      assert.ok(samples.length >= 4);
      assert.deepEqual(samples.filter((s) => s.minOp < 1), [], "opacity dipped during photo switch");
      assert.deepEqual(samples.filter((s) => s.moreOp > 0), [], "preset .dev-item-more flashed visible during switch");
      assert.deepEqual(samples.filter((s) => !s.syncDisabled), [], "Sync button must remain disabled on single select");
      assert.deepEqual(samples.filter((s) => !s.vigDisabled || s.distDisabled), [], "lens disabled states flipped mid-switch");
      assert.deepEqual(samples.filter((s) => s.resetY !== baseSnap.rects.reset.y || s.resetX !== baseSnap.rects.reset.x || s.settingsY !== baseSnap.rects.settings.y), [], "Reset/Settings shifted during switch");
      assert.deepEqual(samples.filter((s) => !s.focusKept), [], "focus on Reset button must be preserved across ArrowRight");

      assert.deepEqual(afterBOpen.rects, baseSnap.rects, "panel rects identical after switching to 0-history photo");
      assert.deepEqual(beforeCHist.rects, baseSnap.rects, "panel rects identical before delayed saved history");
      assert.deepEqual(afterCHist.rects, baseSnap.rects, "panel rects identical after delayed saved history arrived");
      assert.equal(afterBOpen.scrollTop, baseSnap.scrollTop, "right panel scrollTop preserved on switch");
      assert.equal(afterCHist.scrollTop, baseSnap.scrollTop, "right panel scrollTop preserved across second switch");

      const identity = await page.eval(`({
        reset: document.querySelector('[data-action=reset]') === window.__refs.reset,
        resetSpan: document.querySelector('[data-action=reset] span') === window.__refs.resetSpan,
        baseRow: document.querySelector('.layer-row-base') === window.__refs.baseRow,
        baseBtn: document.querySelector('[data-layer-select="-1"]') === window.__refs.baseBtn,
        expInput: document.querySelector('.dev-slider[data-param=exposure] input') === window.__refs.expInput,
        firstInfoDD: document.querySelector('.dev-info dd') === window.__refs.firstInfoDD,
        expVal: document.querySelector('.dev-slider[data-param=exposure]').get(),
      })`);
      assert.deepEqual(identity, {reset: true, resetSpan: true, baseRow: true, baseBtn: true, expInput: true, firstInfoDD: true, expVal: -0.6});

      // Switch during an active slider drag on pC: closes drag onto pC, updates slider to pB, and late window pointerup must NOT leak into pB!
      await restoreMockBackend();
      await page.eval(`(() => {
        const s = document.querySelector('.dev-slider[data-param=exposure]');
        const inp = s.querySelector('input');
        inp.dispatchEvent(new PointerEvent('pointerdown', {button: 0, bubbles: true}));
        inp.value = '1.75';
        inp.dispatchEvent(new Event('input', {bubbles: true}));
      })()`);
      assert.equal(await page.eval("document.querySelector('.dev-slider[data-param=exposure]').isDragging()"), true, "slider dragging started");
      await page.eval(`location.hash = '#develop?id=${pB}&ids=${pA},${pB},${pC}'`);
      await waitDevEdit(pB);
      // Fire late window pointerup after landing on pB: must NOT overwrite pB with pC's 1.75!
      await page.eval("window.dispatchEvent(new PointerEvent('pointerup', {button: 0, bubbles: true}))");
      await new Promise((r) => setTimeout(r, 80));
      const dragSwitch = await page.eval(`(async () => ({
        dragging: document.querySelector('.dev-slider[data-param=exposure]').isDragging(),
        bSlider: document.querySelector('.dev-slider[data-param=exposure]').get(),
        bParam: okDevelop.state.params.exposure,
        cSaved: (await okphotosMock.fetch('/api/assets/${pC}/edit').then((r) => r.json())).params?.exposure,
      }))()`);
      assert.equal(dragSwitch.dragging, false, "slider dragging cleared on switch");
      assert.equal(dragSwitch.bSlider, 0, "pB slider synced to pB's own value");
      assert.equal(dragSwitch.bParam, 0, "late pointerup did not leak pC's dragged exposure into pB");
      assert.equal(dragSwitch.cSaved, 1.75, "outgoing drag closed out and saved on pC");

      // Narrow sidebar width (200/260) + Reset <-> Reset all toggle must never reflow rows or overflow!
      await page.eval(`(() => {
        const st = document.createElement('style');
        st.id = 'test-narrow-scrollbars';
        st.textContent = '::-webkit-scrollbar { width: 12px; height: 12px; }';
        document.head.append(st);
        document.querySelector('aside[data-side=left]').style.cssText = 'width:200px;flex-basis:200px';
        document.querySelector('aside[data-side=right]').style.cssText = 'width:260px;flex-basis:260px';
      })()`);
      const readActions = () => page.eval(`(() => {
        const g = window.__rect;
        const ls = document.querySelector('aside[data-side=left] .side-panel-scroll');
        return {
          rects: {copy: g('[data-action=copy]'), paste: g('[data-action=paste]'), sync: g('[data-action=sync]'), reset: g('[data-action=reset]')},
          text: document.querySelector('[data-action=reset]').textContent,
          hasSpan: !!document.querySelector('[data-action=reset] span'),
          overflow: ls.scrollWidth > ls.clientWidth,
        };
      })()`);
      const singleNarrow = await readActions();
      assert.equal(singleNarrow.overflow, false, "no horizontal overflow at 200px");
      await page.eval("document.activeElement?.blur()");
      await page.press("a", {mods: [MOD]});
      await page.waitFor("okDevelop.state.selection.length === 3");
      const multiNarrow = await readActions();
      assert.equal(multiNarrow.text, "Reset all");
      assert.equal(multiNarrow.hasSpan, true);
      assert.equal(multiNarrow.overflow, false);
      assert.deepEqual(multiNarrow.rects, singleNarrow.rects, "Settings buttons never reflow on Reset <-> Reset all at 200px");
    } finally {
      await page.eval(`(() => {
        window.__sampling = false;
        window.__gates?.openRelease?.();
        window.__gates?.histRelease?.();
        window.__gates?.cHistRelease?.();
        window.__restoreSwitchOpen?.();
        document.getElementById('test-narrow-scrollbars')?.remove();
        const l = document.querySelector('aside[data-side=left]');
        const r = document.querySelector('aside[data-side=right]');
        if (l) l.style.width = l.style.flexBasis = '240px';
        if (r) r.style.width = r.style.flexBasis = '310px';
      })()`);
      await restoreMockBackend();
      await putEdit(pA, null);
      await putEdit(pB, null);
      await putEdit(pC, null);
    }
  });

  await check("Develop switch preserves multi-select lock during ArrowRight, collapses cleanly on click, and disables properly on unsupported/error", async () => {
    const [pA, pB, pC] = ids;
    const unsupId = await page.eval(`(async () => {
      const res = await okphotosMock.fetch('/api/assets?limit=200').then((r) => r.json());
      return res.items.find((a) => a.develop && !a.develop.ok)?.id ?? null;
    })()`);
    assert.ok(unsupId, "expected an unsupported asset in mock library");

    try {
      await page.eval(`document.querySelector('aside[data-side=right] .side-panel-scroll').scrollTop = 0; location.hash = '#develop?id=${pA}&ids=${pA},${pB},${pC},${ids[3]}'`);
      await waitDevEdit(pA);
      await page.waitFor("okDevelop.state.selection.length === 4 && okDevelop.state.multiDisabled === true");

      const histTopBefore = await page.eval("+document.querySelector('.histogram').getBoundingClientRect().y.toFixed(1)");
      await page.eval(`(async () => {
        const api = await import('/static/api.js');
        const m = globalThis.okphotosMock;
        window.__mGate = {hit: false, release: null, failId: null};
        api.setBackend({mode: 'mock', EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
          if (path === '/api/develop/open') {
            const id = JSON.parse(init.body).id;
            if (id === ${pB} && !window.__mGate.failId) {
              window.__mGate.hit = true;
              await new Promise((r) => { window.__mGate.release = r; });
            }
            if (id === window.__mGate.failId) {
              return new Response(JSON.stringify({error: 'io_error', message: 'Injected open failure'}), {status: 500, headers: {'Content-Type': 'application/json'}});
            }
          }
          return m.fetch(path, init);
        }});
        window.__mSamples = [];
        window.__mRun = true;
        const tick = () => {
          const r = document.querySelector('.dev-right');
          window.__mSamples.push({
            bannerHidden: document.querySelector('.dev-multi-banner').hidden,
            multiCls: r.classList.contains('is-multi-disabled'),
            inert: r.inert,
            resetDisabled: document.querySelector('[data-action=reset]').disabled,
            syncDisabled: document.querySelector('[data-action=sync]').disabled,
            histTop: +document.querySelector('.histogram').getBoundingClientRect().y.toFixed(1),
          });
          if (window.__mRun) requestAnimationFrame(tick);
        };
        requestAnimationFrame(tick);
      })()`);

      await page.eval("document.activeElement?.blur()");
      await page.press("ArrowRight");
      await page.waitFor("window.__mGate.hit === true", {timeout: 10000, what: "multi ArrowRight open gated"});
      await new Promise((r) => setTimeout(r, 70));
      await page.eval("window.__mGate.release()");
      await waitDevEdit(pB);
      await page.eval("window.__mRun = false");

      const badMulti = (await page.eval("window.__mSamples")).filter((s) => s.bannerHidden || !s.multiCls || !s.inert || s.resetDisabled || s.syncDisabled || s.histTop !== histTopBefore);
      assert.deepEqual(badMulti, [], `multi-select lock flickered during ArrowRight: histTopBefore=${histTopBefore} bad=${JSON.stringify(badMulti.slice(0, 3))}`);

      // Plain click collapses cleanly to single selection and keeps Reset label span intact.
      await page.eval(`document.querySelector('.filmstrip-cell[data-id="${pC}"]').click()`);
      await waitDevEdit(pC);
      assert.deepEqual(await page.eval(`({selLen: okDevelop.state.selection.length, multiDisabled: okDevelop.state.multiDisabled, resetText: document.querySelector('[data-action=reset]').textContent, hasSpan: !!document.querySelector('[data-action=reset] span')})`), {selLen: 1, multiDisabled: false, resetText: "Reset", hasSpan: true});

      // Select a brush layer on pC, then switch to single unsupported asset -> layer lock, histogram & history clear and controls disable.
      await page.click('[data-action="add-layer"]');
      await page.waitFor("okDevelop.state.selectedLayer === 0 && !document.querySelector('.layer-target-bar').hidden");
      await page.press("Enter");
      await page.waitFor("okDevelop.state.tool === null");
      await page.waitFor("document.querySelector('.histogram')?.dataset.state === 'ready'", {timeout: 10000});

      await page.eval(`location.hash = '#develop?id=${unsupId}&ids=${unsupId}'`);
      await page.waitFor(`okDevelop.state?.id === ${unsupId} && okDevelop.state?.mode === 'unsupported'`, {timeout: 10000});
      assert.deepEqual(await readNonEditable(), {panelsDisabled: true, resetDisabled: true, histState: "empty", histNonZero: 0, targetHidden: true, globalLockHidden: true, historyItems: 0});

      // Back to editable pA, then open pB with injected 500 error -> disabled & histogram cleared.
      await page.eval(`location.hash = '#develop?id=${pA}&ids=${pA},${pB}'`);
      await waitDevEdit(pA);
      await page.waitFor("document.querySelector('.histogram')?.dataset.state === 'ready'", {timeout: 10000});
      await page.eval(`window.__mGate.failId = ${pB}; document.querySelector('.filmstrip-cell[data-id="${pB}"]').click();`);
      await page.waitFor(`okDevelop.state?.id === ${pB} && okDevelop.state?.mode === 'error'`, {timeout: 10000});
      const errState = await readNonEditable();
      assert.equal(errState.panelsDisabled, true);
      assert.equal(errState.resetDisabled, true);
      assert.equal(errState.histState, "empty");
      assert.equal(errState.histNonZero, 0);
    } finally {
      await page.eval("window.__mRun = false; window.__mGate?.release?.();");
      await restoreMockBackend();
      await putEdit(pC, null);
    }
  });

  await check("Develop histogram smoothly transitions across photo switches, handles rapid switches/late responses/errors, and respects reduced motion", async () => {
    const [pA, pB, pC] = ids;
    await putEdit(pA, {v: 1, exposure: -2.5}, "HistSeed");
    await putEdit(pB, {v: 1, exposure: 2.5}, "HistSeed");
    await putEdit(pC, {v: 1, exposure: 0.2}, "HistSeed");

    try {
      await page.eval(`location.hash = '#develop?id=${pA}&ids=${pA},${pB},${pC}'`);
      await waitDevEdit(pA);
      await page.eval(`document.querySelector('.filmstrip-cell[data-id="${pA}"]')?.click()`);
      await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
      await page.waitFor("document.querySelector('.histogram')?.dataset.state === 'ready'", {timeout: 10000});

      await page.eval(`(async () => {
        window.__histPixels = () => {
          const cv = document.querySelector('.histogram-canvas');
          const d = cv.getContext('2d').getImageData(0, 0, cv.width || 1, cv.height || 1).data;
          let nonZero = 0;
          const out = new Uint8Array(d.length / 4);
          for (let i = 0, j = 0; i < d.length; i += 4, j++) {
            const m = Math.max(d[i], d[i + 1], d[i + 2]);
            out[j] = m;
            if (d[i + 3] > 0 && m > 0) nonZero++;
          }
          return {nonZero, buf: out};
        };
        window.__pixDiff = (a, b) => {
          if (!a || !b || a.buf.length !== b.buf.length) return Infinity;
          let diff = 0;
          for (let i = 0; i < a.buf.length; i++) if (Math.abs(a.buf[i] - b.buf[i]) > 6) diff++;
          return diff;
        };
        window.__pixA = window.__histPixels();
        const api = await import('/static/api.js');
        const m = globalThis.okphotosMock;
        window.__hCtl = {hold: false, failNext: false, delayNextMs: 0, held: [], hits: 0};
        api.setBackend({mode: 'mock', EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
          if (path === '/api/develop/histogram') {
            window.__hCtl.hits++;
            if (window.__hCtl.failNext) {
              window.__hCtl.failNext = false;
              return new Response(JSON.stringify({error: 'decode_failed', message: 'Injected hist failure'}), {status: 500, headers: {'Content-Type': 'application/json'}});
            }
            if (window.__hCtl.delayNextMs > 0) {
              const ms = window.__hCtl.delayNextMs;
              window.__hCtl.delayNextMs = 0;
              const res = await m.fetch(path, {...init, signal: undefined});
              await new Promise((r) => setTimeout(r, ms));
              return res;
            }
            if (window.__hCtl.hold) {
              const res = await m.fetch(path, {...init, signal: undefined});
              await new Promise((r) => window.__hCtl.held.push(r));
              return res;
            }
          }
          return m.fetch(path, init);
        }});
      })()`);
      assert.ok(await page.eval("window.__pixA.nonZero > 200"));

      // 1 & 2. Pending histogram holds A's visual curve (no blank flash), then smoothly morphs to B.
      await page.eval("window.__hCtl.hold = true; window.__hCtl.held.length = 0;");
      await page.press("ArrowRight");
      await waitDevEdit(pB);
      await page.waitFor("window.__hCtl.held.length >= 1", {timeout: 10000, what: "histogram B gated"});
      assert.deepEqual(await page.eval("({state: document.querySelector('.histogram').dataset.state, diffFromA: window.__pixDiff(window.__histPixels(), window.__pixA)})"), {state: "switching", diffFromA: 0});

      await page.eval(`(() => {
        window.__animFrames = [];
        window.__animRun = true;
        const step = () => {
          window.__animFrames.push({animating: document.querySelector('.histogram').dataset.animating === 'true', pix: window.__histPixels()});
          if (window.__animRun) requestAnimationFrame(step);
        };
        requestAnimationFrame(step);
        window.__hCtl.hold = false;
        while (window.__hCtl.held.length) window.__hCtl.held.shift()();
      })()`);
      await page.waitFor("document.querySelector('.histogram').dataset.state === 'ready' && document.querySelector('.histogram').dataset.animating !== 'true'", {timeout: 5000, what: "histogram B settled"});
      await new Promise((r) => setTimeout(r, 40));
      const morph = await page.eval(`(() => {
        window.__animRun = false;
        window.__pixB = window.__histPixels();
        return {
          abDiff: window.__pixDiff(window.__pixA, window.__pixB),
          intermediates: window.__animFrames.filter((f) => window.__pixDiff(f.pix, window.__pixA) > 25 && window.__pixDiff(f.pix, window.__pixB) > 25).length,
          sawAnimating: window.__animFrames.some((f) => f.animating),
        };
      })()`);
      assert.ok(morph.abDiff > 200 && morph.sawAnimating && morph.intermediates >= 1, `expected smooth morph: ${JSON.stringify(morph)}`);

      // 3a. Rapid A -> B -> C mid-animation cancels B's RAF and lands cleanly on C.
      await page.press("ArrowLeft");
      await waitDevEdit(pA);
      await page.waitFor("document.querySelector('.histogram').dataset.state === 'ready' && document.querySelector('.histogram').dataset.animating !== 'true'", {timeout: 5000});
      await page.press("ArrowRight");
      await waitDevEdit(pB);
      await page.waitFor("document.querySelector('.histogram').dataset.animating === 'true'", {timeout: 5000, what: "B animating"});
      await page.press("ArrowRight");
      await waitDevEdit(pC);
      await page.waitFor("document.querySelector('.histogram').dataset.state === 'ready' && document.querySelector('.histogram').dataset.animating !== 'true'", {timeout: 5000, what: "C settled"});
      await page.eval("window.__pixC = window.__histPixels();");
      assert.ok(await page.eval("window.__pixDiff(window.__pixC, window.__pixB) > 200"));
      await new Promise((r) => setTimeout(r, 220));
      assert.equal(await page.eval("window.__pixDiff(window.__histPixels(), window.__pixC)"), 0, "interrupted B animation never wrote stale frame onto C");

      // 3b. Late histogram response (deaf to abort) from superseded B is dropped and never clobbers C.
      await page.press("ArrowLeft");
      await waitDevEdit(pB);
      await page.press("ArrowLeft");
      await waitDevEdit(pA);
      await page.waitFor("document.querySelector('.histogram').dataset.state === 'ready' && document.querySelector('.histogram').dataset.animating !== 'true'", {timeout: 5000});
      const hitsBefore = await page.eval("window.__hCtl.hits");
      await page.eval("window.__hCtl.delayNextMs = 260;");
      await page.press("ArrowRight");
      await waitDevEdit(pB);
      await page.waitFor(`window.__hCtl.hits > ${hitsBefore}`, {timeout: 5000});
      await page.press("ArrowRight");
      await waitDevEdit(pC);
      await page.waitFor("document.querySelector('.histogram').dataset.state === 'ready' && document.querySelector('.histogram').dataset.animating !== 'true'", {timeout: 5000});
      await new Promise((r) => setTimeout(r, 120));
      assert.equal(await page.eval("window.__pixDiff(window.__histPixels(), window.__pixC)"), 0, "late histogram from superseded B must not clobber C");

      // 4. Histogram error after switch clears cleanly instead of holding stale shape forever.
      await page.eval("window.__hCtl.failNext = true;");
      await page.press("ArrowLeft");
      await waitDevEdit(pB);
      await page.waitFor("document.querySelector('.histogram').dataset.state === 'empty'", {timeout: 10000});
      assert.equal(await page.eval("window.__histPixels().nonZero"), 0);

      // 5. Reduced motion snaps directly to final histogram without RAF animation.
      await page.send("Emulation.setEmulatedMedia", {features: [{name: "prefers-reduced-motion", value: "reduce"}]});
      await page.press("ArrowLeft");
      await waitDevEdit(pA);
      await page.waitFor("document.querySelector('.histogram').dataset.state === 'ready'", {timeout: 5000});
      await page.eval("window.__hCtl.hold = true; window.__hCtl.held.length = 0;");
      await page.press("ArrowRight");
      await waitDevEdit(pB);
      await page.waitFor("window.__hCtl.held.length >= 1", {timeout: 10000});
      const reducedRes = await page.eval(`(async () => {
        let sawAnimating = false;
        const mo = new MutationObserver(() => { if (document.querySelector('.histogram').dataset.animating === 'true') sawAnimating = true; });
        mo.observe(document.querySelector('.histogram'), {attributes: true, attributeFilter: ['data-animating']});
        window.__hCtl.hold = false;
        while (window.__hCtl.held.length) window.__hCtl.held.shift()();
        const end = performance.now() + 3000;
        while (performance.now() < end && document.querySelector('.histogram').dataset.state !== 'ready') await new Promise((r) => setTimeout(r, 5));
        mo.disconnect();
        return {sawAnimating, immediateDiff: window.__pixDiff(window.__histPixels(), window.__pixB), state: document.querySelector('.histogram').dataset.state};
      })()`);
      assert.deepEqual(reducedRes, {sawAnimating: false, immediateDiff: 0, state: "ready"});
    } finally {
      await page.send("Emulation.setEmulatedMedia", {features: []}).catch(() => {});
      await page.eval("window.__animRun = false; while (window.__hCtl?.held?.length) window.__hCtl.held.shift()();");
      await restoreMockBackend();
      await putEdit(pA, null);
      await putEdit(pB, null);
      await putEdit(pC, null);
    }
  });

  await check("develop-ui pass: no exceptions, console errors or CSP violations", async () => {
    const csp = await page.eval("window.__csp || []");
    const problems = [...page.problems.map((p) => `${p.kind}: ${p.text}`), ...csp.map((c) => `csp: ${c}`)];
    assert.deepEqual(problems, []);
  });
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.stack || err.message}`);
} finally {
  server.close();
  await browser.close();
}

console.log(`develop-ui smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
