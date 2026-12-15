// tests/ui/filmstrip-contextmenu.smoke.mjs - isolated browser smoke pass for filmstrip right-click
// context menus and browser-menu suppression in BOTH Library and Develop (mock-only, no daemon/live data).
//
//   node tests/ui/filmstrip-contextmenu.smoke.mjs [--chrome PATH]
import assert from "node:assert/strict";
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {findChromium, launch} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("filmstrip-contextmenu smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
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

  const installProbe = () => page.eval(`(() => {
    if (window.__ctxProbeInstalled) return true;
    window.__ctxProbeInstalled = true;
    window.__ctxEvents = [];
    // Bubble-phase listener on window observes the final defaultPrevented state after all targets ran.
    window.addEventListener("contextmenu", (e) => {
      window.__ctxEvents.push({
        defaultPrevented: e.defaultPrevented,
        button: e.button,
        ctrlKey: e.ctrlKey,
        tag: e.target?.tagName || "",
        cls: e.target?.className || "",
      });
    }, false);
    return true;
  })()`);

  const clearProbe = () => page.eval("window.__ctxEvents.length = 0; true");
  const lastCtx = () => page.eval("window.__ctxEvents.at(-1) || null");

  const mouseClick = async (x, y, {button = "left", mods = []} = {}) => {
    const modifiers = (mods.includes("Alt") ? 1 : 0) | (mods.includes("Control") ? 2 : 0) | (mods.includes("Meta") ? 4 : 0) | (mods.includes("Shift") ? 8 : 0);
    const buttons = button === "right" ? 2 : 1;
    await page.send("Input.dispatchMouseEvent", {type: "mousePressed", x, y, button, buttons, clickCount: 1, modifiers});
    await page.send("Input.dispatchMouseEvent", {type: "mouseReleased", x, y, button, buttons: 0, clickCount: 1, modifiers});
  };

  const cellCenter = async (selector) => {
    const r = await page.eval(`(() => {
      const c = document.querySelector(${JSON.stringify(selector)});
      if (!c) return null;
      c.scrollIntoView({block: "nearest", inline: "nearest"});
      const b = c.getBoundingClientRect();
      return b.width > 0 && b.height > 0 ? {x: b.x + b.width / 2, y: b.y + b.height / 2} : null;
    })()`);
    assert.ok(r, `visible element not found: ${selector}`);
    return r;
  };

  const rightClick = async (selector, mods = []) => {
    const r = await cellCenter(selector);
    await clearProbe();
    await mouseClick(r.x, r.y, {button: "right", mods});
    return lastCtx();
  };

  const leftClick = async (selector, mods = []) => {
    const r = await cellCenter(selector);
    await mouseClick(r.x, r.y, {button: "left", mods});
  };

  const clickMenuItem = async (labelIncludes) => {
    const ok = await page.eval(`(() => {
      const b = [...document.querySelectorAll('.context-menu [role=menuitem]')].find((n) => n.textContent.includes(${JSON.stringify(labelIncludes)}));
      if (!b || b.disabled) return false;
      b.click();
      return true;
    })()`);
    assert.ok(ok, `enabled menu item not found: ${labelIncludes}`);
  };

  const menuState = () => page.eval(`(() => {
    const m = document.querySelector('.context-menu');
    if (!m) return null;
    const r = m.getBoundingClientRect();
    return {
      label: m.getAttribute('aria-label'),
      inViewport: r.left >= 0 && r.top >= 0 && r.right <= innerWidth && r.bottom <= innerHeight,
      items: [...m.querySelectorAll('[role=menuitem]')].map((b) => ({
        label: b.querySelector('.menu-label')?.textContent || b.textContent.trim(),
        disabled: b.disabled,
      })),
    };
  })()`);

  // ============================================================================================
  // PART 1: LIBRARY FILMSTRIP
  // ============================================================================================
  await page.goto(`${base}/?mock=1&mock_speed=10#library/grid`);
  await page.waitFor("!!document.querySelector('.lib[data-ready]') && !!globalThis.okphotosLibrary", {timeout: 15000, what: "Library ready"});
  await installProbe();

  // Pick a deterministic small folder with >= 4 developable RAWs so empty space is visible beside cells too.
  const libFixture = await page.eval(`(async () => {
    const folders = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
    let best = null;
    for (const f of folders) {
      const ids = (await okphotosMock.fetch('/api/assets/ids?folder=' + f.id).then((r) => r.json())).ids;
      if (ids.length < 4) continue;
      const items = (await okphotosMock.fetch('/api/assets/batch', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids: ids.slice(0, 40)})}).then((r) => r.json())).items;
      const raws = items.filter((a) => a.develop?.ok);
      if (raws.length >= 4 && (!best || ids.length < best.total)) {
        best = {folder: f.id, total: ids.length, raws: raws.slice(0, 4).map((a) => ({id: a.id, name: a.name}))};
      }
    }
    return best;
  })()`);
  assert.ok(libFixture, "could not find a mock folder with >= 4 RAWs");
  const [lp0, lp1, lp2, lp3] = libFixture.raws;

  // Open Library Loupe view in that folder so the filmstrip is visible.
  await page.eval(`location.hash = '#library/loupe?folder=${libFixture.folder}&id=${lp0.id}'`);
  await page.waitFor(`!document.querySelector('.lib-film').hidden && !!document.querySelector('.lib-fcell[data-id="${lp3.id}"]')`, {timeout: 15000, what: "Library filmstrip rendered"});

  await check("Library filmstrip: native right-click opens existing Photo menu, suppresses browser menu, and runs flag actions", async () => {
    // Ensure baseline flag is none on lp0..lp3.
    await page.eval(`okphotosMock.fetch('/api/assets/marks', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids: [${lp0.id},${lp1.id},${lp2.id},${lp3.id}], flag: 'none'})})`);
    await page.eval(`okphotosLibrary.source.invalidate([${lp0.id},${lp1.id},${lp2.id},${lp3.id}]); okphotosLibrary.film.repaint(); true`);

    const ev = await rightClick(`.lib-fcell[data-id="${lp0.id}"]`);
    assert.equal(ev?.defaultPrevented, true, "browser context menu suppressed on Library filmstrip cell");
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "Library photo context menu"});
    const ms = await menuState();
    assert.equal(ms.label, "Photo");
    assert.equal(ms.inViewport, true, "context menu positioned inside viewport above filmstrip");
    assert.equal(ms.items.find((i) => i.label === "Open in loupe")?.disabled, true, "Open in loupe disabled when already active in loupe");
    assert.equal(ms.items.find((i) => i.label === "Open in Develop")?.disabled, false);
    assert.ok(ms.items.some((i) => i.label === "Export"), "Export submenu present");
    assert.ok(ms.items.some((i) => i.label === "Flag as pick"), "Flag as pick present");
    assert.ok(ms.items.some((i) => i.label === "Show its folder"), "Show its folder present");

    // Execute Flag as pick and verify state + filmstrip DOM update.
    await clickMenuItem("Flag as pick");
    await page.waitFor("!document.querySelector('.context-menu')", {what: "menu closed after action"});
    await page.eval("okphotosLibrary.markQueue()");
    assert.equal(await page.eval(`okphotosLibrary.source.get(${lp0.id})?.flag`), "pick");
    assert.equal(await page.eval(`document.querySelector('.lib-fcell[data-id="${lp0.id}"] .lib-marks')?.dataset.flag`), "pick");

    // Execute Remove flag.
    await rightClick(`.lib-fcell[data-id="${lp0.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Remove flag");
    await page.eval("okphotosLibrary.markQueue()");
    assert.equal(await page.eval(`okphotosLibrary.source.get(${lp0.id})?.flag`), "none");
  });

  await check("Library filmstrip: preserves left-click & multi-selection on right-click, applies batch actions to all selected, and selects unselected on right-click", async () => {
    // Normal left-click lp0, Mod+click lp1 & lp2 -> 3 selected, lp2 active.
    await leftClick(`.lib-fcell[data-id="${lp0.id}"]`);
    await leftClick(`.lib-fcell[data-id="${lp1.id}"]`, [MOD]);
    await leftClick(`.lib-fcell[data-id="${lp2.id}"]`, [MOD]);
    assert.equal(await page.eval("okphotosLibrary.selection.size"), 3, "multi-select in Library filmstrip preserved");
    assert.equal(await page.eval("okphotosLibrary.selection.active"), lp2.id);

    // Right-click already-selected non-active lp1 -> keeps 3 selected and active lp2.
    await rightClick(`.lib-fcell[data-id="${lp1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    assert.equal(await page.eval("okphotosLibrary.selection.size"), 3, "right-click selected cell keeps multi-selection");
    assert.equal(await page.eval("okphotosLibrary.selection.active"), lp2.id, "right-click does not disturb active photo before action");

    // Flag as pick applies to all 3 selected photos, leaving lp3 untouched.
    await clickMenuItem("Flag as pick");
    await page.eval("okphotosLibrary.markQueue()");
    const flags = await page.eval(`[${lp0.id},${lp1.id},${lp2.id},${lp3.id}].map((id) => okphotosLibrary.source.get(id)?.flag)`);
    assert.deepEqual(flags, ["pick", "pick", "pick", "none"], `expected batch pick on 3 selected: ${JSON.stringify(flags)}`);

    // Right-click lp1 -> Export > Export… targets all 3 selected photos.
    await rightClick(`.lib-fcell[data-id="${lp1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu [data-menu-action=export]')");
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-action=dialog]')", {what: "Export submenu"});
    await page.eval("document.querySelector('.context-submenu [data-export-action=dialog]').click(); true");
    await page.waitFor("!!document.querySelector('dialog.exp-dialog[open]') && document.querySelector('dialog.exp-dialog[open]').dataset.phase === 'form'", {what: "Export dialog open"});
    assert.match(await page.eval("document.querySelector('dialog.exp-dialog h2').textContent"), /Export 3 photos/);
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')", {what: "Export dialog closed"});

    // Right-click selected non-active lp1 -> Open in loupe switches loupe to lp1 while keeping multi-selection.
    await rightClick(`.lib-fcell[data-id="${lp1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Open in loupe");
    assert.equal(await page.eval("okphotosLibrary.selection.active"), lp1.id, "Open in loupe activated clicked photo");
    assert.equal(await page.eval("okphotosLibrary.selection.size"), 3, "multi-selection stayed intact");

    // Survey & Compare views also support filmstrip right-click.
    await page.eval("document.activeElement?.blur()");
    await page.press("n");
    await page.waitFor("document.querySelector('.lib').dataset.view === 'survey' && !document.querySelector('.lib-film').hidden");
    await rightClick(`.lib-fcell[data-id="${lp2.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Open in loupe");
    await page.waitFor("document.querySelector('.lib').dataset.view === 'loupe'");
    assert.equal(await page.eval("okphotosLibrary.selection.active"), lp2.id, "Survey filmstrip Open in loupe switched to lp2");

    await page.eval("document.activeElement?.blur()");
    await page.press("c");
    await page.waitFor("document.querySelector('.lib').dataset.view === 'compare' && !document.querySelector('.lib-film').hidden");
    await rightClick(`.lib-fcell[data-id="${lp3.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    assert.equal(await page.eval("okphotosLibrary.selection.size"), 1, "right-click unselected in Compare selects single photo");
    assert.equal(await page.eval("okphotosLibrary.selection.active"), lp3.id);

    // Click Open in Develop -> navigates to Develop on lp3.
    await clickMenuItem("Open in Develop");
    await page.waitFor(`location.hash.startsWith('#develop?') && okDevelop?.state?.id === ${lp3.id}`, {timeout: 15000, what: "Open in Develop from Library filmstrip"});
  });

  await check("Library filmstrip: empty space and completely empty strip suppress browser menu, close open menus, and do not affect other areas", async () => {
    // Return to Library Loupe with a 0-match text filter so .lib-film is visible AND completely empty.
    await page.eval(`location.hash = '#library/loupe?folder=${libFixture.folder}&q=definitely-no-matching-photo-xyz-999'`);
    await page.waitFor("!document.querySelector('.lib-film').hidden && okphotosLibrary?.source?.count === 0 && document.querySelectorAll('.lib-fcell').length === 0", {timeout: 15000, what: "empty Library filmstrip"});

    const emptyEv = await rightClick(".lib-film");
    assert.equal(emptyEv?.defaultPrevented, true, "empty Library filmstrip suppresses browser context menu");
    assert.equal(await page.eval("!!document.querySelector('.context-menu')"), false, "no app menu opens on empty Library filmstrip");

    // Clear filter and test empty space beside cells (using Survey/Loupe on a single-photo Quick Collection).
    await page.eval(`okphotosLibrary.quick.clear(); okphotosLibrary.quick.add([${lp0.id}]); location.hash = '#library/loupe?quick=1&id=${lp0.id}'`);
    await page.waitFor(`!document.querySelector('.lib-film').hidden && document.querySelectorAll('.lib-fcell:not([hidden])').length === 1`, {timeout: 15000, what: "1-photo Library filmstrip"});

    // Open menu on the single cell, then right-click empty space to its right -> closes menu & suppresses browser menu.
    await rightClick(`.lib-fcell[data-id="${lp0.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    const emptySpot = await page.eval(`(() => {
      const r = document.querySelector('.lib-film').getBoundingClientRect();
      const x = Math.min(r.right - 40, r.left + 220);
      const y = r.top + r.height / 2;
      return {x, y, inside: !!document.elementFromPoint(x, y)?.closest('.lib-film')};
    })()`);
    assert.equal(emptySpot.inside, true, "empty spot hits .lib-film");
    await clearProbe();
    await mouseClick(emptySpot.x, emptySpot.y, {button: "right"});
    assert.equal((await lastCtx())?.defaultPrevented, true, "empty space in Library filmstrip suppresses browser menu");
    assert.equal(await page.eval("!!document.querySelector('.context-menu')"), false, "open menu closed when right-clicking empty filmstrip space");

    if (process.platform === "darwin") {
      // On macOS, Ctrl+left-click on Library filmstrip cell also acts as secondary click.
      const cellSpot = await cellCenter(`.lib-fcell[data-id="${lp0.id}"]`);
      await clearProbe();
      await mouseClick(cellSpot.x, cellSpot.y, {button: "left", mods: ["Control"]});
      assert.equal((await lastCtx())?.defaultPrevented, true, "macOS Ctrl+left-click suppresses browser menu in Library filmstrip");
      await page.waitFor("!!document.querySelector('.context-menu')", {what: "macOS Ctrl+left-click opens Library filmstrip menu"});
      await page.press("Escape");
      await page.waitFor("!document.querySelector('.context-menu')");
    }

    // Neutral non-filmstrip area (toolbar spacer) is NOT suppressed by our filmstrip handler.
    const tbSpot = await page.eval(`(() => {
      const r = document.querySelector('.lib-toolbar .lib-spacer').getBoundingClientRect();
      return {x: r.left + r.width / 2, y: r.top + r.height / 2};
    })()`);
    await clearProbe();
    await mouseClick(tbSpot.x, tbSpot.y, {button: "right"});
    assert.equal((await lastCtx())?.defaultPrevented, false, "non-filmstrip Library toolbar is not affected");
    assert.equal(await page.eval("!!document.querySelector('.context-menu')"), false);
  });

  // ============================================================================================
  // PART 2: DEVELOP FILMSTRIP
  // ============================================================================================
  const waitEdit = (id, what = `Develop edit mode for ${id}`) =>
    page.waitFor(`okDevelop.state?.id === ${id} && okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1`, {timeout: 15000, what});
  const getEdit = (id) => page.eval(`okphotosMock.fetch('/api/assets/${id}/edit').then((r) => r.json())`);
  const putEdit = (id, params) => page.eval(`okphotosMock.fetch('/api/assets/${id}/edit', {method: 'PUT', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({params: ${JSON.stringify(params)}, label: 'Fixture'})}).then((r) => r.json())`);

  const devFixture = await page.eval(`(async () => {
    const folders = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
    for (const f of folders) {
      const ids = (await okphotosMock.fetch('/api/assets/ids?folder=' + f.id).then((r) => r.json())).ids;
      if (ids.length < 5) continue;
      const items = (await okphotosMock.fetch('/api/assets/batch', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids: ids.slice(0, 60)})}).then((r) => r.json())).items;
      const raws = items.filter((a) => a.develop?.ok);
      const unsup = items.find((a) => a.develop && !a.develop.ok);
      if (raws.length >= 4 && unsup) {
        return {folder: f.id, raws: raws.slice(0, 4).map((a) => ({id: a.id, name: a.name})), unsup: {id: unsup.id, name: unsup.name}};
      }
    }
    return null;
  })()`);
  assert.ok(devFixture, "could not find a Develop mock folder with >= 4 RAWs and 1 unsupported photo");
  const [r0, r1, r2, r3] = devFixture.raws;
  const unsup = devFixture.unsup;

  await putEdit(r0.id, null);
  await putEdit(r1.id, {v: 1, contrast: 15});
  await putEdit(r2.id, {v: 1, contrast: -10});
  await putEdit(r3.id, {v: 1, saturation: 12});

  await page.eval(`location.hash = '#develop?id=${r0.id}&folder=${devFixture.folder}'`);
  await waitEdit(r0.id);
  await page.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${r3.id}"]')`, {timeout: 10000, what: "Develop filmstrip rendered"});

  await check("Develop filmstrip: native right-click opens menu, preserves unsaved edits, and runs Copy & Reset actions", async () => {
    await page.eval("okDevelop.instance.setParam('exposure', 1.25)");
    assert.equal((await page.eval("okDevelop.state")).saveState, "pending");

    const ev = await rightClick(`.filmstrip-cell[data-id="${r0.id}"]`);
    assert.equal(ev?.defaultPrevented, true, "browser context menu suppressed on Develop filmstrip cell");
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "Develop photo context menu"});
    const ms = await menuState();
    assert.equal(ms.inViewport, true, "Develop filmstrip menu fits in viewport");
    assert.equal(ms.items.find((i) => i.label === "Copy settings…")?.disabled, false);
    assert.equal(ms.items.find((i) => i.label === "Sync settings…")?.disabled, true, "Sync disabled on single selection");
    assert.equal(ms.items.find((i) => i.label === "Reset settings")?.disabled, false);

    // Dismissing preserves unsaved editing state completely.
    await page.press("Escape");
    await page.waitFor("!document.querySelector('.context-menu')");
    const stAfterEsc = await page.eval("okDevelop.state");
    assert.equal(stAfterEsc.id, r0.id);
    assert.equal(stAfterEsc.saveState, "pending", "unsaved state preserved on right-click & dismiss");
    assert.equal(stAfterEsc.params.exposure, 1.25);

    // Copy settings… via context menu.
    await rightClick(`.filmstrip-cell[data-id="${r0.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Copy settings…");
    await page.waitFor("!!document.querySelector('dialog.copy-dialog[open]')", {what: "copy dialog"});
    await page.eval("[...document.querySelectorAll('dialog.copy-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.copy-dialog input[data-group=tone]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("!document.querySelector('dialog.copy-dialog[open]')");
    assert.equal((await page.eval("okDevelop.state.clipboard?.params?.exposure")), 1.25, "clipboard captured exposure 1.25");

    // Reset settings via context menu.
    await rightClick(`.filmstrip-cell[data-id="${r0.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Reset settings");
    assert.equal((await page.eval("okDevelop.state.params.exposure")), 0, "Reset settings reset exposure to 0");
    assert.equal((await page.eval("okDevelop.state.reset")), true);
  });

  await check("Develop filmstrip: preserves Ctrl+click & Cmd+click multi-select; right-click runs Sync & multi-photo Export", async () => {
    // Re-apply an unsaved edit on r0 and multi-select r1 (Cmd+click) and r2 (Ctrl+click — macOS toggle preserved!).
    await page.eval("okDevelop.instance.setParam('exposure', 1.6)");
    assert.equal((await page.eval("okDevelop.state")).saveState, "pending");

    await leftClick(`.filmstrip-cell[data-id="${r1.id}"]`, ["Meta"]);
    await page.waitFor("okDevelop.state.selection.length === 2");
    await clearProbe();
    await leftClick(`.filmstrip-cell[data-id="${r2.id}"]`, ["Control"]);
    await page.waitFor("okDevelop.state.selection.length === 3");
    assert.equal(await page.eval("!!document.querySelector('.context-menu')"), false, "macOS Ctrl+left-click toggles multi-select without opening menu");
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r0.id, r1.id, r2.id]);

    // Native right-click on selected r1 preserves selection [r0, r1, r2], active r0, and unsaved state.
    await rightClick(`.filmstrip-cell[data-id="${r1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r0.id, r1.id, r2.id]);
    assert.equal((await page.eval("okDevelop.state")).id, r0.id);
    assert.equal((await page.eval("okDevelop.state")).saveState, "pending");

    // Sync settings… from context menu flushes r0 and syncs tone to r1 & r2, leaving r3 untouched.
    await clickMenuItem("Sync settings…");
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')", {what: "sync dialog"});
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to 2 photos/.test(t.textContent))", {what: "sync applied to 2 photos"});
    assert.equal((await getEdit(r0.id)).params?.exposure, 1.6);
    assert.equal((await getEdit(r1.id)).params?.exposure, 1.6);
    assert.equal((await getEdit(r2.id)).params?.exposure, 1.6);
    assert.equal((await getEdit(r3.id)).params?.exposure, undefined, "unselected r3 untouched");

    // Right-click r1 -> Export > Export… targets all 3 selected photos.
    await rightClick(`.filmstrip-cell[data-id="${r1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu [data-menu-action=export]')");
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-action=dialog]')");
    await page.eval("document.querySelector('.context-submenu [data-export-action=dialog]').click(); true");
    await page.waitFor("!!document.querySelector('dialog.exp-dialog[open]') && document.querySelector('dialog.exp-dialog[open]').dataset.phase === 'form'");
    assert.match(await page.eval("document.querySelector('dialog.exp-dialog h2').textContent"), /Export 3 photos/);
    assert.match(await page.eval("document.querySelector('dialog.exp-dialog .exp-scope-one').textContent"), /3 selected photos/);
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')");

    // Right-click r1 -> Reset settings on all selected resets r0, r1, r2 to null, leaving r3 untouched.
    await rightClick(`.filmstrip-cell[data-id="${r1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Reset settings on all selected");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Reset settings on 3 photos/.test(t.textContent))", {what: "context menu batch reset"});
    assert.equal((await getEdit(r0.id)).params, null, "r0 reset by context menu");
    assert.equal((await getEdit(r1.id)).params, null, "r1 reset by context menu");
    assert.equal((await getEdit(r2.id)).params, null, "r2 reset by context menu");
    assert.equal((await getEdit(r3.id)).params?.saturation, 12, "unselected r3 untouched by context menu reset");
  });

  await check("Develop filmstrip: right-click unselected photo preserves active photo, crop tool & unsaved edits; Paste, Open in Develop & Show in Library work", async () => {
    // Collapse to single selection r0 so single-photo editing & crop tool are active.
    await leftClick(`.filmstrip-cell[data-id="${r0.id}"]`);
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
    await page.eval("okDevelop.instance.setParam('exposure', 0.85)");
    await page.eval("document.activeElement?.blur()");
    await page.press("r");
    await page.waitFor("okDevelop.state.tool === 'crop'", {what: "crop tool active"});
    assert.equal((await page.eval("okDevelop.state")).saveState, "pending");

    // Right-click unselected r3 -> does NOT switch away from r0, drop crop tool, or alter selection.
    await rightClick(`.filmstrip-cell[data-id="${r3.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    const st = await page.eval("okDevelop.state");
    assert.equal(st.id, r0.id, "active photo unchanged on right-click of unselected thumbnail");
    assert.equal(st.tool, "crop", "active crop tool preserved");
    assert.equal(st.saveState, "pending", "unsaved state preserved");
    assert.deepEqual(st.selection, [r0.id], "existing selection preserved");

    // Paste clipboard settings (exposure 1.25 from earlier copy) directly onto unselected r3.
    await clickMenuItem("Paste settings");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to 1 photo/.test(t.textContent))", {what: "paste applied to unselected r3"});
    assert.equal((await getEdit(r3.id)).params?.exposure, 1.25, "pasted exposure to r3");
    assert.equal((await page.eval("okDevelop.state.id")), r0.id, "still editing r0");
    assert.equal((await page.eval("okDevelop.state.tool")), "crop", "crop still active");
    assert.equal((await page.eval("okDevelop.state.params.exposure")), 0.85, "r0 unsaved edit untouched");

    // Exit crop and right-click r3 -> Open in Develop switches to r3 and saves r0.
    await page.press("Escape");
    await page.waitFor("okDevelop.state.tool === null");
    await rightClick(`.filmstrip-cell[data-id="${r3.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Open in Develop");
    await waitEdit(r3.id);
    assert.equal((await getEdit(r0.id)).params?.exposure, 0.85, "r0 unsaved edit saved on Open in Develop");
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r3.id]);

    // Right-click r3 -> Show in Library navigates back to Library Grid focused on r3.
    await rightClick(`.filmstrip-cell[data-id="${r3.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Show in Library");
    await page.waitFor(`location.hash.startsWith('#library/grid') && okphotosLibrary?.selection?.active === ${r3.id}`, {timeout: 15000, what: "Show in Library navigated to r3"});
  });

  await check("Develop filmstrip: empty space, bar, and empty strip suppress browser menu; slider dragging and non-filmstrip areas unaffected", async () => {
    // Open Develop with just 2 photos so .filmstrip-list has wide empty space to the right.
    await page.eval(`location.hash = '#develop?id=${r0.id}&ids=${r0.id},${r1.id}'`);
    await waitEdit(r0.id);
    await page.waitFor("document.querySelectorAll('.filmstrip-cell').length === 2", {timeout: 10000, what: "2-photo Develop filmstrip"});
    // Single-select r0 so editing and slider dragging are enabled.
    await leftClick(`.filmstrip-cell[data-id="${r0.id}"]`);
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
    await page.eval("okDevelop.instance.setParam('exposure', 0.4)");

    // Open menu on r0, then right-click empty space in .filmstrip-list -> closes menu, suppresses browser menu, keeps state.
    await rightClick(`.filmstrip-cell[data-id="${r0.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    const listSpot = await page.eval(`(() => {
      const r = document.querySelector('.filmstrip-list').getBoundingClientRect();
      const x = Math.min(r.right - 40, r.left + 260);
      const y = r.top + r.height / 2;
      return {x, y, inside: !!document.elementFromPoint(x, y)?.closest('.filmstrip-list')};
    })()`);
    assert.equal(listSpot.inside, true, "empty spot hits .filmstrip-list");
    await clearProbe();
    await mouseClick(listSpot.x, listSpot.y, {button: "right"});
    assert.equal((await lastCtx())?.defaultPrevented, true, "empty space in Develop filmstrip-list suppresses browser menu");
    assert.equal(await page.eval("!!document.querySelector('.context-menu')"), false, "open menu closed on empty strip space");
    assert.equal((await page.eval("okDevelop.state")).saveState, "pending", "unsaved edit preserved");

    // Right-click .filmstrip-bar -> browser menu suppressed, no app menu opens.
    const barSpot = await page.eval(`(() => {
      const r = document.querySelector('.filmstrip-bar').getBoundingClientRect();
      const x = Math.min(r.right - 40, r.left + 260);
      const y = r.top + r.height / 2;
      return {x, y, inside: !!document.elementFromPoint(x, y)?.closest('.filmstrip-bar')};
    })()`);
    assert.equal(barSpot.inside, true, "bar spot hits .filmstrip-bar");
    await clearProbe();
    await mouseClick(barSpot.x, barSpot.y, {button: "right"});
    assert.equal((await lastCtx())?.defaultPrevented, true, "Develop filmstrip-bar suppresses browser menu");
    assert.equal(await page.eval("!!document.querySelector('.context-menu')"), false);

    // Completely empty Develop filmstrip (0 cells, unhidden) still suppresses browser menu.
    await page.eval("document.querySelector('.filmstrip-list').replaceChildren(); document.querySelector('.filmstrip').hidden = false; true");
    const emptyDevEv = await rightClick(".filmstrip-list");
    assert.equal(emptyDevEv?.defaultPrevented, true, "empty Develop filmstrip suppresses browser menu");
    assert.equal(await page.eval("!!document.querySelector('.context-menu')"), false);

    // Non-filmstrip area in Develop (toolbar) is NOT suppressed.
    const devTb = await page.eval(`(() => {
      const r = document.querySelector('.dev-toolbar').getBoundingClientRect();
      return {x: r.left + r.width / 2, y: r.top + r.height / 2};
    })()`);
    await clearProbe();
    await mouseClick(devTb.x, devTb.y, {button: "right"});
    assert.equal((await lastCtx())?.defaultPrevented, false, "Develop toolbar contextmenu is unaffected");

    // Slider dragging in Develop still works normally.
    const track = await page.eval(`(() => {
      const s = document.querySelector('[data-param=contrast] input[type=range]');
      if (!s) return null;
      s.scrollIntoView({block: "center"});
      const r = s.getBoundingClientRect();
      return {x0: r.left + r.width * 0.5, x1: r.left + r.width * 0.75, y: r.top + r.height / 2};
    })()`);
    assert.ok(track, "contrast slider track found");
    await page.send("Input.dispatchMouseEvent", {type: "mousePressed", x: track.x0, y: track.y, button: "left", buttons: 1, clickCount: 1});
    await page.send("Input.dispatchMouseEvent", {type: "mouseMoved", x: track.x1, y: track.y, button: "left", buttons: 1});
    await page.send("Input.dispatchMouseEvent", {type: "mouseReleased", x: track.x1, y: track.y, button: "left", buttons: 0, clickCount: 1});
    assert.ok((await page.eval("okDevelop.state.params.contrast")) > 0, "slider drag still updates contrast");
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const csp = await page.eval("window.__csp || []");
    assert.deepEqual([...page.problems, ...csp], []);
  });
} finally {
  server.close();
  await browser.close();
}

console.log(`filmstrip-contextmenu smoke: ${passed} passed, ${failures.length} failed`);
if (failures.length) process.exit(1);
