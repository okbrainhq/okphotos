// tests/ui/fileops.smoke.mjs - browser smoke pass for Delete (with verification), Duplicate,
// and Virtual Copy across Library (grid + filmstrip) and Develop (filmstrip) on the mock backend.
//
//   node tests/ui/fileops.smoke.mjs [--chrome PATH]
import assert from "node:assert/strict";
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {findChromium, launch} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("fileops smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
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

  const mouseClick = async (x, y, {button = "left"} = {}) => {
    const buttons = button === "right" ? 2 : 1;
    await page.send("Input.dispatchMouseEvent", {type: "mousePressed", x, y, button, buttons, clickCount: 1, modifiers: 0});
    await page.send("Input.dispatchMouseEvent", {type: "mouseReleased", x, y, button, buttons: 0, clickCount: 1, modifiers: 0});
  };

  const rightClick = async (selector) => {
    const r = await page.eval(`(() => {
      const c = document.querySelector(${JSON.stringify(selector)});
      if (!c) return null;
      c.scrollIntoView({block: "nearest", inline: "nearest"});
      const b = c.getBoundingClientRect();
      return b.width > 0 && b.height > 0 ? {x: b.x + b.width / 2, y: b.y + b.height / 2} : null;
    })()`);
    assert.ok(r, `visible element not found: ${selector}`);
    await mouseClick(r.x, r.y, {button: "right"});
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

  const confirmDialogState = () => page.eval(`(() => {
    const d = document.querySelector('dialog[open]');
    if (!d) return null;
    return {
      title: d.querySelector('h2')?.textContent || '',
      message: d.querySelector('.dialog-message')?.textContent || d.querySelector('p')?.textContent || '',
      buttons: [...d.querySelectorAll('.dialog-footer button')].map((b) => b.textContent.trim()),
    };
  })()`);

  const clickDialogButton = async (which) => {
    const ok = await page.eval(`(() => {
      const d = document.querySelector('dialog[open]');
      if (!d) return false;
      const btns = [...d.querySelectorAll('.dialog-footer button')];
      const target = ${JSON.stringify(which)} === 'cancel' ? btns[0] : btns[btns.length - 1];
      if (!target) return false;
      target.click();
      return true;
    })()`);
    assert.ok(ok, `dialog button not found: ${which}`);
    await page.waitFor("!document.querySelector('dialog[open]')", {timeout: 5000, what: "confirm dialog closed"});
  };

  await page.goto(`${base}/?mock=1&mock_speed=10#library/grid`);
  await page.waitFor("!!document.querySelector('.lib[data-ready]') && !!globalThis.okphotosLibrary", {timeout: 15000, what: "Library ready"});

  // Pick a small folder with >= 3 developable RAWs (not stacked if possible) for clean assertions.
  const fixture = await page.eval(`(async () => {
    const folders = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
    let best = null;
    for (const f of folders) {
      const ids = (await okphotosMock.fetch('/api/assets/ids?folder=' + f.id).then((r) => r.json())).ids;
      if (ids.length < 3) continue;
      const items = (await okphotosMock.fetch('/api/assets/batch', {
        method: 'POST',
        headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'},
        body: JSON.stringify({ids: ids.slice(0, 40)}),
      }).then((r) => r.json())).items;
      const raws = items.filter((a) => a.develop?.ok && !a.stack);
      if (raws.length >= 3 && (!best || ids.length < best.total)) {
        best = {folder: f.id, total: ids.length, raws: raws.slice(0, 3).map((a) => ({id: a.id, name: a.name}))};
      }
    }
    return best;
  })()`);
  assert.ok(fixture, "could not find mock folder with >= 3 unstacked RAWs");
  const [p0, p1, p2] = fixture.raws;

  // Open Library Loupe in that folder so the Library filmstrip is visible.
  await page.eval(`location.hash = '#library/loupe?folder=${fixture.folder}&id=${p0.id}'`);
  await page.waitFor(`!document.querySelector('.lib-film').hidden && !!document.querySelector('.lib-fcell[data-id="${p0.id}"]')`, {timeout: 15000, what: "Library filmstrip ready"});

  let libVcId = null;
  let libDupId = null;

  await check("Library filmstrip: create virtual copy shows VC badge and distinct name", async () => {
    const before = await page.eval("okphotosLibrary.source.count");
    await rightClick(`.lib-fcell[data-id="${p0.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Create virtual copy");
    await page.waitFor(`okphotosLibrary.source.count === ${before + 1}`, {timeout: 8000, what: "virtual copy added to library"});
    libVcId = await page.eval("okphotosLibrary.selection.active");
    assert.notEqual(libVcId, p0.id, "newly created virtual copy becomes active");
    const vc = await page.eval(`okphotosLibrary.source.get(${libVcId})`);
    assert.equal(vc.copy_of, p0.id);
    assert.match(vc.name, /\(Copy 1\)/);
    await page.waitFor(`!!document.querySelector('.lib-fcell[data-id="${libVcId}"] .lib-fcell-vc:not([hidden])')`, {timeout: 5000, what: "VC badge on Library filmstrip cell"});
  });

  await check("Library filmstrip: duplicate creates standalone copy without VC badge", async () => {
    const before = await page.eval("okphotosLibrary.source.count");
    await rightClick(`.lib-fcell[data-id="${p0.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Duplicate");
    await page.waitFor(`okphotosLibrary.source.count === ${before + 1}`, {timeout: 8000, what: "duplicate added to library"});
    libDupId = await page.eval("okphotosLibrary.selection.active");
    assert.notEqual(libDupId, p0.id);
    assert.notEqual(libDupId, libVcId);
    const dup = await page.eval(`okphotosLibrary.source.get(${libDupId})`);
    assert.equal(dup.copy_of, undefined);
    assert.match(dup.name, /copy/i);
    assert.equal(await page.eval(`!!document.querySelector('.lib-fcell[data-id="${libDupId}"] .lib-fcell-vc:not([hidden])')`), false, "physical duplicate has no VC badge");
  });

  await check("Library filmstrip: delete always verifies first; cancel keeps photo; deleting VC leaves master intact", async () => {
    const before = await page.eval("okphotosLibrary.source.count");
    // 1. Delete with Cancel keeps photo untouched.
    await rightClick(`.lib-fcell[data-id="${libVcId}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Delete…");
    await page.waitFor("!!document.querySelector('dialog[open]')", {what: "delete confirmation dialog"});
    const dlg = await confirmDialogState();
    assert.match(dlg.title, /Delete virtual copy/);
    assert.match(dlg.message, /original file is not touched/i);
    await clickDialogButton("cancel");
    assert.equal(await page.eval("okphotosLibrary.source.count"), before, "cancel did not delete anything");

    // 2. Delete virtual copy with Confirm removes VC while master stays intact.
    await rightClick(`.lib-fcell[data-id="${libVcId}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Delete…");
    await page.waitFor("!!document.querySelector('dialog[open]')");
    await clickDialogButton("confirm");
    await page.waitFor(`okphotosLibrary.source.count === ${before - 1}`, {timeout: 8000, what: "virtual copy removed"});
    assert.equal(await page.eval(`okphotosLibrary.source.has(${libVcId})`), false, "virtual copy removed from view");
    assert.equal(await page.eval(`okphotosLibrary.source.has(${p0.id})`), true, "master remains intact");
  });

  await check("Library grid: deleting a master with a surviving virtual copy warns and trashes both on confirm", async () => {
    await page.eval(`location.hash = '#library/grid?folder=${fixture.folder}&id=${p1.id}'`);
    await page.waitFor(`document.querySelector('.lib').dataset.view === 'grid' && !!document.querySelector('.lib-cell[data-id="${p1.id}"]')`, {timeout: 10000, what: "Library grid ready"});
    const before = await page.eval("okphotosLibrary.source.count");
    await rightClick(`.lib-cell[data-id="${p1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Create virtual copy");
    await page.waitFor(`okphotosLibrary.source.count === ${before + 1}`, {timeout: 8000, what: "VC created in grid"});
    const vcOfP1 = await page.eval("okphotosLibrary.selection.active");
    await page.waitFor(`!!document.querySelector('.lib-cell[data-id="${vcOfP1}"] .lib-vc-badge:not([hidden])')`, {timeout: 5000, what: "VC badge on grid cell"});

    // Delete master p1: confirmation dialog must warn about its surviving virtual copy.
    await rightClick(`.lib-cell[data-id="${p1.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Delete…");
    await page.waitFor("!!document.querySelector('dialog[open]')");
    const dlg = await confirmDialogState();
    assert.match(dlg.message, /1 virtual copy sharing this file/i, `expected surviving VC warning, got: ${dlg.message}`);
    await clickDialogButton("confirm");
    await page.waitFor(`okphotosLibrary.source.count === ${before - 1}`, {timeout: 8000, what: "master and its VC trashed together"});
    assert.equal(await page.eval(`okphotosLibrary.source.has(${p1.id})`), false);
    assert.equal(await page.eval(`okphotosLibrary.source.has(${vcOfP1})`), false);
  });

  // ============================================================================================
  // PART 2: DEVELOP FILMSTRIP
  // ============================================================================================
  await page.eval(`location.hash = '#develop?folder=${fixture.folder}&id=${p2.id}'`);
  await page.waitFor(`globalThis.okDevelop?.state?.mode === 'edit' && okDevelop.state.id === ${p2.id} && !!document.querySelector('.filmstrip-cell[data-id="${p2.id}"]')`, {timeout: 15000, what: "Develop ready on p2"});

  let devVcId = null;

  await check("Develop filmstrip: flushes unsaved edit before creating virtual copy, edits independently, and shows VC badge", async () => {
    // Make an edit on p2 (do not manually flush — Create virtual copy must flush first!).
    await page.eval("okDevelop.instance.setParam('exposure', 1.15)");
    await rightClick(`.filmstrip-cell[data-id="${p2.id}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Create virtual copy");

    // Develop navigates to the new virtual copy and opens it with exposure 1.15.
    await page.waitFor(`okDevelop.state.mode === 'edit' && okDevelop.state.id !== ${p2.id}`, {timeout: 15000, what: "Develop opened new virtual copy"});
    devVcId = await page.eval("okDevelop.state.id");
    assert.equal(await page.eval("okDevelop.state.params.exposure"), 1.15, "virtual copy inherited unsaved master edit");
    await page.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${devVcId}"] .filmstrip-vc:not([hidden])')`, {timeout: 5000, what: "VC badge on Develop filmstrip cell"});
    assert.match(await page.eval("document.querySelector('.dev-sub')?.textContent || ''"), /Virtual copy/, "Develop subtitle marks virtual copy");

    // Edit virtual copy differently, flush, and return to master to verify independence.
    await page.eval("okDevelop.instance.setParam('exposure', -1.25)");
    await page.eval("okDevelop.instance.flush()");

    await page.eval(`location.hash = '#develop?folder=${fixture.folder}&id=${p2.id}'`);
    await page.waitFor(`okDevelop.state.mode === 'edit' && okDevelop.state.id === ${p2.id}`, {timeout: 15000, what: "returned to master"});
    assert.equal(await page.eval("okDevelop.state.params.exposure"), 1.15, "master edit unaffected by virtual copy edit");

    // Switch back to virtual copy and verify its edit persisted.
    await page.eval(`location.hash = '#develop?folder=${fixture.folder}&id=${devVcId}'`);
    await page.waitFor(`okDevelop.state.mode === 'edit' && okDevelop.state.id === ${devVcId}`, {timeout: 15000, what: "reopened virtual copy"});
    assert.equal(await page.eval("okDevelop.state.params.exposure"), -1.25, "virtual copy kept its independent edit");
  });

  await check("Develop filmstrip: virtual copy can be exported independently", async () => {
    await rightClick(`.filmstrip-cell[data-id="${devVcId}"]`);
    await page.waitFor("!!document.querySelector('.context-menu [data-menu-action=export]')");
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-action=dialog]')", {what: "Export submenu"});
    await page.eval("document.querySelector('.context-submenu [data-export-action=dialog]').click(); true");
    await page.waitFor("!!document.querySelector('dialog.exp-dialog[open]') && document.querySelector('dialog.exp-dialog[open]').dataset.phase === 'form'", {what: "Export dialog open"});
    try {
      const dialogText = await page.eval("document.querySelector('dialog.exp-dialog').textContent");
      assert.match(dialogText, /\(Copy 1\)/, `export dialog should reference virtual copy name, got: ${dialogText.slice(0, 200)}`);
    } finally {
      await page.press("Escape");
      await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')");
    }
  });

  await check("Develop filmstrip: duplicate and delete (cancel then confirm) keep strip & active photo consistent", async () => {
    // Duplicate active virtual copy -> opens standalone duplicate without VC badge.
    await rightClick(`.filmstrip-cell[data-id="${devVcId}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Duplicate");
    await page.waitFor(`okDevelop.state.mode === 'edit' && okDevelop.state.id !== ${devVcId} && okDevelop.state.id !== ${p2.id}`, {timeout: 15000, what: "Develop opened duplicate"});
    const devDupId = await page.eval("okDevelop.state.id");
    assert.equal(await page.eval("okDevelop.state.params.exposure"), -1.25, "duplicate inherited virtual copy's edits");
    assert.equal(await page.eval(`!!document.querySelector('.filmstrip-cell[data-id="${devDupId}"] .filmstrip-vc:not([hidden])')`), false, "duplicate has no VC badge");

    // Make an unsaved edit on the active duplicate BEFORE trashing it:
    // confirming Move to trash must flush pending edits first so restoring from Trash preserves them!
    await page.eval("okDevelop.instance.setParam('exposure', 0.65)");
    assert.equal(await page.eval("okDevelop.state.saveState"), "pending", "edit is unsaved before delete");

    // Delete active duplicate: Cancel first -> stays on devDupId with unsaved edit still pending.
    await rightClick(`.filmstrip-cell[data-id="${devDupId}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Delete…");
    await page.waitFor("!!document.querySelector('dialog[open]')");
    await clickDialogButton("cancel");
    assert.equal(await page.eval("okDevelop.state.id"), devDupId, "cancel kept active photo");

    // Delete active duplicate: Confirm -> flushes pending edit, moves to trash, steps cleanly to neighbour.
    await rightClick(`.filmstrip-cell[data-id="${devDupId}"]`);
    await page.waitFor("!!document.querySelector('.context-menu')");
    await clickMenuItem("Delete…");
    await page.waitFor("!!document.querySelector('dialog[open]')");
    await clickDialogButton("confirm");
    await page.waitFor(`okDevelop.state.mode === 'edit' && okDevelop.state.id !== ${devDupId}`, {timeout: 15000, what: "Develop stepped to neighbour after deleting active photo"});
    assert.equal(await page.eval(`!!document.querySelector('.filmstrip-cell[data-id="${devDupId}"]')`), false, "deleted photo removed from Develop filmstrip");

    // Restore the trashed duplicate and verify its unsaved edit (exposure 0.65) survived!
    const restoredEdit = await page.eval(`(async () => {
      await okphotosMock.fetch('/api/assets/trash', {
        method: 'POST',
        headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'},
        body: JSON.stringify({ids: [${devDupId}], trashed: false}),
      });
      return okphotosMock.fetch('/api/assets/${devDupId}/edit').then((r) => r.json());
    })()`);
    assert.equal(restoredEdit?.params?.exposure, 0.65, "unsaved edit on recoverable photo was flushed before trash and survived restore");
  });

  await check("no uncaught page exceptions or console errors", async () => {
    assert.deepEqual(page.problems, [], `page problems: ${JSON.stringify(page.problems)}`);
  });

  console.log(`fileops smoke: ${passed} passed, ${failures.length} failed`);
  if (failures.length) process.exitCode = 1;
} finally {
  await browser.close();
  server.close();
}
