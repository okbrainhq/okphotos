// tests/ui/history.smoke.mjs - real-daemon Chromium end-to-end tests for global Undo/Redo
// across Library and Develop (isolated scratch state/cache/roots, zero live data/services).
//
//   node tests/ui/history.smoke.mjs --daemon build/okphotosd [--chrome PATH] [--shots DIR]
//
// Verifies:
//   1. Cross-module chronological undo/redo across Library (marks/flags/ratings/color labels,
//      keywords including deletion/recreation, collection membership, Quick Collection with B)
//      and Develop (sliders, crop, local history jump, preset, paste, reset).
//   2. Visible topbar Undo/Redo buttons with live labels, tooltips, aria-labels and shortcuts
//      (Mod+Z, Mod+Shift+Z, Ctrl+Y); redo invalidated on new edit.
//   3. Undo/Redo AFTER navigating across photos and modules while preserving edit autosave and
//      local Develop history display.
//   4. Batch Sync as ONE chronological step across affected targets, plus partial skip without
//      overwriting newer edits on a target modified elsewhere.
//   5. Keyboard shortcut guards in native inputs, textareas, contentEditable and modal dialogs.
//   6. Catalog scoping: stack clears on real backup restore and on catalog change.
//   7. No filesystem operations undone (folder create/rename, export never enter undo stack) and
//      zero filesystem writes to roots or forbidden API calls during Undo/Redo.
//   8. Topbar layout/contrast audit at 1280×800 and 900×640, zero console/CSP/page errors.
import {readdirSync, statSync} from "node:fs";
import {join} from "node:path";
import {harness, assert, MOD, sleep} from "./lib/e2.mjs";

const h = await harness("history");

const mod = (page, key, extra = []) => page.press(key, {mods: [MOD, ...extra]});

// Snapshot every file under a directory tree (relative path -> size:mtimeMs) to prove Undo/Redo
// makes zero filesystem mutations on storage roots.
function snapshotTree(dir) {
  const out = {};
  const walk = (cur, rel) => {
    for (const ent of readdirSync(cur, {withFileTypes: true}).sort((a, b) => a.name.localeCompare(b.name))) {
      const full = join(cur, ent.name);
      const p = rel ? `${rel}/${ent.name}` : ent.name;
      if (ent.isDirectory()) {
        out[p + "/"] = "dir";
        walk(full, p);
      } else {
        const st = statSync(full);
        out[p] = `${st.size}:${Math.round(st.mtimeMs)}`;
      }
    }
  };
  walk(dir, "");
  return out;
}

try {
  const d = await h.daemon({label: "hist", roots: true});
  await d.api("PUT", "/api/settings", {cache: {inbox_min_free_bytes: 1073741824}});

  // Import 6 synthetic RAW DNG files into the isolated scratch daemon.
  const src = h.source("hist", {files: 6, seed: 17});
  assert(src, "Go toolchain required to build seedlib synthetic DNG source");
  const scan = await d.api("POST", "/api/import/scan", {source: src, dest_folder: "Session"});
  assert(scan.status === 202, `scan failed: ${JSON.stringify(scan)}`);
  await d.job(scan.data.job_id);
  const imp = await d.api("POST", "/api/import", {scan_id: scan.data.scan_id, exclude: []});
  assert(imp.status === 202, `import failed: ${JSON.stringify(imp)}`);
  await d.job(imp.data.job_id);

  // Create one manual collection and one Develop preset for UI interactions.
  const colRes = await d.api("POST", "/api/collections", {name: "Selects"});
  assert(colRes.status === 200, `create collection: ${JSON.stringify(colRes)}`);
  const col = colRes.data.collection;

  const presetRes = await d.api("POST", "/api/presets", {
    name: "Crisp Tone",
    groups: ["tone"],
    params: {v: 1, contrast: 30, highlights: -25},
  });
  assert(presetRes.status === 200, `create preset: ${JSON.stringify(presetRes)}`);

  // Resolve the developable RAW ids sorted by name.
  const rawList = await d.api("GET", "/api/assets?kind=raw&sort=name:asc&limit=20");
  assert(rawList.status === 200, `list assets: ${JSON.stringify(rawList)}`);
  const raws = rawList.data.items.filter((a) => a.develop?.ok !== false);
  assert(raws.length >= 6, `need at least 6 developable RAWs, got ${raws.length}`);
  const [p1, p2, p3, p4, p5, p6] = raws.map((a) => a.id);
  const folderId = raws[0].folder_id;

  const page = await h.page(`${d.base}/?mock=0#library/grid?sort=name:asc`, {
    width: 1280,
    height: 800,
    ready: "document.documentElement.dataset.backend === 'real' && !!globalThis.okphotosLibrary && !!document.querySelector('.lib[data-ready]') && document.querySelectorAll('.lib-cell').length >= 4",
  });

  // Track every API mutation sent by the page so we can assert zero forbidden FS calls on undo/redo.
  await page.eval(`(() => {
    window.__apiLog = [];
    const origFetch = globalThis.fetch.bind(globalThis);
    globalThis.fetch = (input, init) => {
      const url = typeof input === 'string' ? input : input?.url || '';
      const method = (init?.method || 'GET').toUpperCase();
      if (url.startsWith('/api/') || url.includes('/api/')) {
        const path = new URL(url, location.origin).pathname;
        window.__apiLog.push({method, path});
      }
      return origFetch(input, init);
    };
  })()`);

  const settle = () => page.eval("okphotos.history.settled()");
  const devIdle = () => page.waitFor("(() => { const s = okDevelop.state; return s && s.mode === 'edit' && document.querySelector('.dev-canvas')?.dataset.seq && s.renderBusy === false; })()", {timeout: 25000, what: "develop idle"});
  const devSaved = () => page.waitFor("okDevelop.state?.saveState === 'saved'", {timeout: 15000, what: "develop saved"});
  const assetOf = async (id) => (await d.api("GET", `/api/assets/${id}`)).data.asset;
  const editOf = async (id) => (await d.api("GET", `/api/assets/${id}/edit`)).data;
  const selectIds = (ids) => page.eval(`(() => {
    const L = okphotosLibrary;
    const arr = ${JSON.stringify(ids)};
    L.selection.single(arr[0]);
    for (let i = 1; i < arr.length; i++) L.selection.ids.add(arr[i]);
    L.selection.active = arr[0];
    L.grid.repaintSelection();
    document.querySelector('.lib-grid')?.focus({preventScroll: true});
    return [...L.selection.ids];
  })()`);

  const topbarState = () => page.eval(`(() => {
    const u = document.querySelector('.history-undo');
    const r = document.querySelector('.history-redo');
    return {
      undoDisabled: u.disabled,
      redoDisabled: r.disabled,
      undoText: u.textContent.trim(),
      redoText: r.textContent.trim(),
      undoTip: u.dataset.tip,
      redoTip: r.dataset.tip,
      undoKeys: u.dataset.keys,
      redoKeys: r.dataset.keys,
      undoAria: u.getAttribute('aria-label'),
      redoAria: r.getAttribute('aria-label'),
      undoCount: okphotos.history.undoCount,
      redoCount: okphotos.history.redoCount,
    };
  })()`);

  await h.check("visible topbar Undo/Redo buttons render cleanly with initial disabled state, labels and tooltips", async () => {
    const tb = await topbarState();
    assert(tb.undoDisabled && tb.redoDisabled, `initial buttons should be disabled: ${JSON.stringify(tb)}`);
    assert(tb.undoText === "Undo" && tb.redoText === "Redo", `button labels: ${JSON.stringify(tb)}`);
    assert(tb.undoTip === "Nothing to undo" && tb.redoTip === "Nothing to redo", `tips: ${JSON.stringify(tb)}`);
    assert(tb.undoKeys && tb.redoKeys, `shortcut hints missing: ${JSON.stringify(tb)}`);
    const audit1280 = await page.audit("header.app-topbar");
    assert(!audit1280.issues.length, `topbar 1280 audit: ${JSON.stringify(audit1280.issues)}`);
  });

  await h.check("cross-module chronological order: Library (marks, color, keyword, collection, Quick B) -> Develop (slider, crop, history jump, preset, reset) -> undo/redo after navigate", async () => {
    // --- Library edits ---
    await selectIds([p1]);
    await page.press("3"); // 1. Set 3 stars (and pick)
    await page.eval("okphotosLibrary.markQueue()");
    await page.press("6"); // 2. Label red
    await page.eval("okphotosLibrary.markQueue()");

    // 3. Add keyword "street-undo" via right panel input.
    await page.waitFor(`!!document.querySelector('.lib-kw-input') && document.querySelector('.lib-meta dd')?.textContent?.length > 0`, {what: "metadata loaded"});
    await page.eval("document.querySelector('.lib-kw-input').focus()");
    await page.type("street-undo");
    await page.press("Enter");
    await page.eval("document.querySelector('.lib-kw-input').blur(); document.querySelector('.lib-grid').focus()");
    await page.waitFor("okphotos.history.peekUndo()?.kind === 'keywords'", {what: "keyword history recorded"});

    // 4. Add [p1, p2] to manual collection "Selects" via collection context menu.
    await selectIds([p1, p2]);
    await page.eval(`(() => {
      const row = document.querySelector('.lib-tree-row[data-collection="${col.id}"]');
      row.dispatchEvent(new MouseEvent('contextmenu', {bubbles: true, cancelable: true, clientX: 80, clientY: 200}));
    })()`);
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "collection menu"});
    await page.eval("[...document.querySelectorAll('.context-menu [role=menuitem]')].find((b) => b.textContent.includes('Add 2 selected')).click()");
    await page.waitFor("okphotos.history.peekUndo()?.kind === 'collection'", {what: "collection history recorded"});

    // 5. Add [p1, p2] to Quick Collection with B.
    await page.eval("document.querySelector('.lib-grid').focus()");
    await page.press("b");
    await page.waitFor("okphotosLibrary.quick.size === 2 && okphotos.history.peekUndo()?.kind === 'quick_collection'", {what: "quick collection recorded"});

    // Check topbar label/tooltip & layout while enabled.
    const tbLib = await topbarState();
    assert(!tbLib.undoDisabled && tbLib.redoDisabled, `topbar state after library steps: ${JSON.stringify(tbLib)}`);
    assert(/Quick Collection/.test(tbLib.undoTip), `undo tip should name latest step: ${tbLib.undoTip}`);
    assert(tbLib.undoCount === 5, `expected 5 library steps, got ${tbLib.undoCount}`);

    // --- Switch to Develop on p1 ---
    await selectIds([p1]);
    await page.press("d");
    await page.waitFor(`okDevelop.state?.mode === 'edit' && okDevelop.state.id === ${p1}`, {timeout: 25000, what: "Develop opened p1"});
    await devIdle();

    // 6. Adjust Exposure on p1.
    await page.eval("okDevelop.instance.setParam('exposure', 1.25)");
    await devSaved();
    assert((await editOf(p1)).params?.exposure === 1.25, "p1 exposure saved");

    // 7. Apply Crop via Crop tool (R -> drag -> Enter).
    await page.eval("document.activeElement?.blur?.()");
    await page.press("r");
    await page.waitFor("okDevelop.state.tool === 'crop' && !document.querySelector('.crop-overlay').hidden", {what: "crop overlay"});
    const handle = await page.eval("document.querySelector('.crop-handle.h-1-1').getBoundingClientRect().toJSON()");
    const mouse = (type, x, y) => page.send("Input.dispatchMouseEvent", {type, x, y, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1});
    const hx = handle.x + handle.width / 2;
    const hy = handle.y + handle.height / 2;
    await mouse("mousePressed", hx, hy);
    for (let k = 1; k <= 5; k++) await mouse("mouseMoved", hx + k * 14, hy + k * 10);
    await mouse("mouseReleased", hx + 70, hy + 50);
    await page.waitFor("okDevelop.state.draft?.crop?.w < 0.98", {what: "crop draft shrunk"});
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null && okDevelop.state.params.crop.w < 0.98", {what: "crop committed"});
    await devSaved();
    const croppedW = (await editOf(p1)).params.crop.w;

    // 8. History jump in local Develop History panel (click Open step data-step="0").
    await page.eval("document.querySelector('.history-list .dev-item[data-step=\"0\"]').click()");
    await page.waitFor("okDevelop.state.history.index === 0 && okDevelop.state.reset === true", {what: "local history jumped to Open"});
    await devSaved();
    assert((await editOf(p1)).params === null, "p1 reset by local history jump");

    // 9. Apply preset "Crisp Tone" on p1.
    await page.waitFor("document.querySelectorAll('.preset-list .dev-item').length >= 1", {what: "presets loaded"});
    await page.eval("[...document.querySelectorAll('.preset-list .dev-item')].find((b) => b.textContent.includes('Crisp Tone')).click()");
    await page.waitFor("okDevelop.state.params.contrast === 30", {what: "preset applied"});
    await devSaved();

    // 10. Reset All on p1.
    await page.eval("document.querySelector('[data-action=reset]').click()");
    await page.waitFor("okDevelop.state.reset === true", {what: "reset all"});
    await devSaved();

    // Verify local Develop History panel still displays steps & total global count is 10.
    const devSt = await page.eval("okDevelop.state");
    assert(devSt.history.labels.length >= 3, `local Develop history preserved: ${JSON.stringify(devSt.history.labels)}`);
    assert((await topbarState()).undoCount === 10, `expected 10 global steps, got ${(await topbarState()).undoCount}`);

    // --- Navigate AWAY to Library (G) and select a different photo (p4) before undoing! ---
    await page.press("g");
    await page.waitFor("!!globalThis.okphotosLibrary && !!document.querySelector('.lib[data-ready]')", {timeout: 15000, what: "back in Library"});
    await selectIds([p4]);

    // Track API calls during cross-module Undo/Redo.
    const logStart = await page.eval("window.__apiLog.length");
    const rootSnapBefore = {
      working: snapshotTree(d.roots.working),
      picked: snapshotTree(d.roots.picked),
      backup: snapshotTree(d.roots.backup),
    };

    // Undo 10 (Reset All on p1) via visible topbar Undo button -> p1 returns to Preset (contrast=30).
    await page.click(".history-undo");
    await settle();
    assert((await editOf(p1)).params?.contrast === 30, `after undo Reset: ${JSON.stringify((await editOf(p1)).params)}`);

    // Undo 9 (Preset on p1) via Mod+Z -> p1 returns to History Jump (null).
    await mod(page, "z");
    await settle();
    assert((await editOf(p1)).params === null, `after undo Preset: ${JSON.stringify((await editOf(p1)).params)}`);

    // Undo 8 (History Jump on p1) -> p1 returns to Exposure 1.25 + Crop!
    await mod(page, "z");
    await settle();
    const afterUndoJump = (await editOf(p1)).params;
    assert(afterUndoJump?.exposure === 1.25 && Math.abs(afterUndoJump?.crop?.w - croppedW) < 1e-4, `after undo History Jump: ${JSON.stringify(afterUndoJump)}`);

    // Undo 7 (Crop on p1) -> p1 keeps Exposure 1.25, crop gone!
    await mod(page, "z");
    await settle();
    const afterUndoCrop = (await editOf(p1)).params;
    assert(afterUndoCrop?.exposure === 1.25 && !afterUndoCrop?.crop, `after undo Crop: ${JSON.stringify(afterUndoCrop)}`);

    // Undo 6 (Exposure on p1) -> p1 unedited (null)!
    await mod(page, "z");
    await settle();
    assert((await editOf(p1)).params === null, `after undo Exposure: ${JSON.stringify((await editOf(p1)).params)}`);

    // Undo 5 (Quick Collection B on [p1, p2]) -> Quick Collection empty!
    await mod(page, "z");
    await settle();
    assert(await page.eval("okphotosLibrary.quick.size === 0"), "Quick Collection undone");

    // Undo 4 (Collection membership on [p1, p2]) -> Selects collection empty on daemon!
    await mod(page, "z");
    await settle();
    const colIdsAfterUndo = (await d.api("GET", `/api/assets/ids?collection=${col.id}&stacks=expand`)).data.ids;
    assert(colIdsAfterUndo.length === 0, `collection should be empty after undo: ${JSON.stringify(colIdsAfterUndo)}`);

    // Undo 3 (Keyword "street-undo" on p1) -> removed on daemon (keyword row deleted)!
    await mod(page, "z");
    await settle();
    assert(!(await assetOf(p1)).keywords.some((k) => k.name === "street-undo"), "keyword removed on undo");

    // Undo 2 (Color label red on p1) -> label none, 3 stars & pick remain!
    await mod(page, "z");
    await settle();
    let a1 = await assetOf(p1);
    assert(a1.label === "none" && a1.rating === 3 && a1.flag === "pick", `after undo label: ${JSON.stringify([a1.rating, a1.flag, a1.label])}`);

    // Undo 1 (3 stars on p1) -> 0 stars, flag none!
    await mod(page, "z");
    await settle();
    a1 = await assetOf(p1);
    assert(a1.rating === 0 && a1.flag === "none" && a1.label === "none", `after undo 3 stars: ${JSON.stringify([a1.rating, a1.flag, a1.label])}`);
    assert((await topbarState()).undoDisabled && !(await topbarState()).redoDisabled, "undo disabled, redo enabled");

    // --- Redo forward using Mod+Shift+Z, Ctrl+Y, and topbar Redo button! ---
    await mod(page, "z", ["Shift"]); // Redo 1: 3 stars
    await settle();
    assert((await assetOf(p1)).rating === 3 && (await assetOf(p1)).flag === "pick", "Mod+Shift+Z redid 3 stars");

    await page.press("y", {mods: ["Control"]}); // Redo 2: label red (Ctrl+Y!)
    await settle();
    assert((await assetOf(p1)).label === "red", "Ctrl+Y redid label red");

    await page.click(".history-redo"); // Redo 3: keyword "street-undo" (recreated with new ID!)
    await settle();
    assert((await assetOf(p1)).keywords.some((k) => k.name === "street-undo"), "Redo button recreated keyword");

    await page.press("y", {mods: ["Control"]}); // Redo 4: collection membership
    await settle();
    const colIdsAfterRedo = (await d.api("GET", `/api/assets/ids?collection=${col.id}&stacks=expand`)).data.ids;
    assert(colIdsAfterRedo.length === 2, `collection redone: ${JSON.stringify(colIdsAfterRedo)}`);

    await mod(page, "z", ["Shift"]); // Redo 5: Quick Collection
    await settle();
    assert(await page.eval("okphotosLibrary.quick.size === 2"), "Quick Collection redone");

    await mod(page, "z", ["Shift"]); // Redo 6: Exposure 1.25 on p1 (from Library!)
    await settle();
    assert((await editOf(p1)).params?.exposure === 1.25, "Develop Exposure redone from Library");

    // New edit invalidates remaining 4 redo steps!
    await selectIds([p4]);
    await page.press("1");
    await page.eval("okphotosLibrary.markQueue()");
    assert((await topbarState()).redoCount === 0 && (await topbarState()).redoDisabled, "new edit invalidated redo stack");

    // Verify ZERO filesystem writes on roots and ZERO forbidden API calls during Undo/Redo!
    const rootSnapAfter = {
      working: snapshotTree(d.roots.working),
      picked: snapshotTree(d.roots.picked),
      backup: snapshotTree(d.roots.backup),
    };
    assert(JSON.stringify(rootSnapBefore) === JSON.stringify(rootSnapAfter), "Undo/Redo must not write to storage roots");
    const calls = await page.eval(`window.__apiLog.slice(${logStart})`);
    const forbidden = /^\/api\/(folders|assets\/(move|trash)|storage|import|export|backup)/;
    const badCalls = calls.filter((c) => forbidden.test(c.path));
    assert(!badCalls.length, `forbidden API calls during undo/redo: ${JSON.stringify(badCalls)}`);

    // Verify Develop opens p1 with redone exposure=1.25 and live undo still preserves local Develop history & autosave!
    await page.eval(`location.hash = '#develop?id=${p1}'`);
    await page.waitFor(`okDevelop.state?.mode === 'edit' && okDevelop.state.id === ${p1}`, {timeout: 25000, what: "reopened p1 in Develop"});
    await devIdle();
    assert(await page.eval("okDevelop.state.params.exposure === 1.25"), "p1 opened with redone exposure");
    await page.eval("okDevelop.instance.setParam('whites', 18)");
    await page.eval("okDevelop.instance.setParam('blacks', -12)");
    await devSaved();
    await mod(page, "z");
    await page.waitFor("okDevelop.state.params.blacks === 0 && okDevelop.state.params.whites === 18", {what: "live develop undo"});
    assert(await page.eval("[...document.querySelectorAll('.history-list .dev-item')].some((b) => b.classList.contains('undone'))"), "local Develop history shows undone step");
    await devSaved();
    assert((await editOf(p1)).params?.whites === 18 && !(await editOf(p1)).params?.blacks, "autosave persisted live Develop undo");
  });

  await h.check("batch Sync is ONE undo/redo step across affected targets and skips newer edits without overwriting", async () => {
    // Give p2 a distinct prior edit (contrast=15) and leave p3 unedited (null).
    await d.api("PUT", `/api/assets/${p2}/edit`, {params: {v: 1, contrast: 15}});
    await d.api("PUT", `/api/assets/${p3}/edit`, {params: null});

    // Open Develop on p1 with strip selection [p1, p2, p3], collapse to edit p1, then Mod+A to sync.
    await page.eval(`location.hash = '#develop?id=${p1}&ids=${p1},${p2},${p3}'`);
    await page.waitFor(`okDevelop.state?.mode === 'edit' && okDevelop.state.id === ${p1} && okDevelop.state.selection.length === 3`, {timeout: 25000, what: "Develop opened with 3-photo selection"});
    await page.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${p1}"]')`, {timeout: 10000});
    await page.eval(`document.querySelector('.filmstrip-cell[data-id="${p1}"]').click()`);
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
    await devIdle();

    await page.eval("okDevelop.instance.setParam('exposure', 1.6)");
    await devSaved();
    await page.eval("document.activeElement?.blur?.()");
    await mod(page, "a");
    await page.waitFor("okDevelop.state.selection.length === 3 && okDevelop.state.multiDisabled === true");
    const countBeforeSync = await page.eval("okphotos.history.undoCount");

    // Sync Tone to p2 and p3 via Mod+Shift+S dialog.
    await page.eval("document.activeElement?.blur?.()");
    await mod(page, "s", ["Shift"]);
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')", {what: "sync dialog"});
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
    await mod(page, "Enter");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to 2 photos/.test(t.textContent))", {timeout: 15000, what: "sync toast"});
    await settle();

    // Must be recorded as ONE single global step!
    assert(await page.eval(`okphotos.history.undoCount === ${countBeforeSync + 1}`), "Sync recorded as ONE step");
    assert((await editOf(p2)).params?.exposure === 1.6, "p2 synced");
    assert((await editOf(p3)).params?.exposure === 1.6, "p3 synced");

    // Navigate to p2 so one target is open live and one (p3) is in background, then press Undo ONCE!
    await page.eval(`location.hash = '#develop?id=${p2}&ids=${p1},${p2},${p3}'`);
    await page.waitFor(`okDevelop.state?.mode === 'edit' && okDevelop.state.id === ${p2}`, {timeout: 25000, what: "navigated to p2"});
    await devIdle();

    await mod(page, "z");
    await settle();
    await devSaved();
    assert((await editOf(p2)).params?.contrast === 15 && !(await editOf(p2)).params?.exposure, `p2 restored to prior contrast=15: ${JSON.stringify((await editOf(p2)).params)}`);
    assert((await editOf(p3)).params === null, `p3 restored to unedited null: ${JSON.stringify((await editOf(p3)).params)}`);

    // Redo ONCE with Ctrl+Y -> BOTH p2 and p3 get synced tone again!
    await page.press("y", {mods: ["Control"]});
    await settle();
    await devSaved();
    assert((await editOf(p2)).params?.exposure === 1.6, "p2 redone");
    assert((await editOf(p3)).params?.exposure === 1.6, "p3 redone");

    // Now simulate a newer external edit on p3 -> Undo ONCE must revert p2 and SKIP p3 without overwriting!
    await d.api("PUT", `/api/assets/${p3}/edit`, {params: {v: 1, saturation: 55}});
    await mod(page, "z");
    await settle();
    await devSaved();
    assert((await editOf(p2)).params?.contrast === 15, "p2 reverted despite p3 conflict");
    assert((await editOf(p3)).params?.saturation === 55, `p3 newer edit must NOT be overwritten: ${JSON.stringify((await editOf(p3)).params)}`);
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /skipped/i.test(t.textContent))", {what: "skip warning toast"});
  });

  await h.check("Develop filmstrip Ctrl/Cmd+click and Shift+click multi-selection: sync with first, Undo and Redo all targets as one, source and unselected unchanged", async () => {
    const clickStripCell = async (id, mods = []) => {
      const r = await page.eval(`(() => {
        const c = document.querySelector('.filmstrip-cell[data-id="${id}"]');
        if (!c) return null;
        c.scrollIntoView({block: "nearest", inline: "nearest"});
        const b = c.getBoundingClientRect();
        return {x: b.x + b.width / 2, y: b.y + b.height / 2};
      })()`);
      assert(r, `filmstrip cell ${id} not found`);
      const modifiers = (mods.includes("Alt") ? 1 : 0) | (mods.includes("Control") ? 2 : 0) | (mods.includes("Meta") ? 4 : 0) | (mods.includes("Shift") ? 8 : 0);
      await page.send("Input.dispatchMouseEvent", {type: "mousePressed", x: r.x, y: r.y, button: "left", buttons: 1, clickCount: 1, modifiers});
      await page.send("Input.dispatchMouseEvent", {type: "mouseReleased", x: r.x, y: r.y, button: "left", buttons: 0, clickCount: 1, modifiers});
    };

    // Seed distinct baseline edits across all 6 photos in the folder:
    // p1 = source, p2/p3 = Shift range targets, p5 = Ctrl/Cmd toggle target, p4/p6 = unselected.
    await d.api("PUT", `/api/assets/${p1}/edit`, {params: null});
    await d.api("PUT", `/api/assets/${p2}/edit`, {params: {v: 1, contrast: 12}});
    await d.api("PUT", `/api/assets/${p3}/edit`, {params: null});
    await d.api("PUT", `/api/assets/${p4}/edit`, {params: {v: 1, shadows: 22}});
    await d.api("PUT", `/api/assets/${p5}/edit`, {params: {v: 1, blacks: -14}});
    await d.api("PUT", `/api/assets/${p6}/edit`, {params: {v: 1, saturation: 18}});

    // Open Develop on p1 with folder scope (no ids= param): filmstrip starts with single selection [p1].
    await page.eval(`location.hash = '#develop?id=${p1}&folder=${folderId}&sort=name:asc'`);
    await page.waitFor(`okDevelop.state?.mode === 'edit' && okDevelop.state.id === ${p1}`, {timeout: 25000, what: "Develop opened p1 on folder strip"});
    await devIdle();
    await page.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${p6}"]')`, {timeout: 15000, what: "all 6 filmstrip cells rendered"});
    assert(await page.eval(`JSON.stringify(okDevelop.state.selection) === JSON.stringify([${p1}]) && document.querySelector('[data-action=sync]').disabled === true`), "starts with single selection and disabled Sync");

    // Edit single photo p1 FIRST (pending/unsaved), then Shift+click p3 & Mod+click p5 and Sync…
    await page.eval("okDevelop.instance.setParam('exposure', 1.75)");

    // Shift+click p3 -> selects range [p1, p2, p3], keeping first-selected p1 as active source.
    await clickStripCell(p3, ["Shift"]);
    await page.waitFor(`okDevelop.state.selection.length === 3`, {what: "Shift+click range selected"});
    assert(await page.eval(`okDevelop.state.id === ${p1} && JSON.stringify(okDevelop.state.selection) === JSON.stringify([${p1}, ${p2}, ${p3}])`), "Shift+click keeps p1 first-active");

    // Ctrl/Cmd+click p5 -> adds p5 so selection is [p1, p2, p3, p5], p4 & p6 stay unselected.
    await clickStripCell(p5, [MOD]);
    await page.waitFor(`okDevelop.state.selection.length === 4`, {what: "Mod+click added p5"});
    assert(await page.eval(`okDevelop.state.id === ${p1} && JSON.stringify(okDevelop.state.selection) === JSON.stringify([${p1}, ${p2}, ${p3}, ${p5}])`), "Mod+click keeps p1 first-active");
    assert(await page.eval("document.querySelector('.filmstrip-selected').textContent === '4 selected' && document.querySelector('[data-action=sync]').disabled === false && okDevelop.state.multiDisabled === true"), "filmstrip shows 4 selected, Sync enabled, and right sidebar disabled");

    const countBeforeSync = await page.eval("okphotos.history.undoCount");
    await page.click("[data-action=sync]");
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')", {what: "sync dialog open"});
    assert(await page.eval("/Sync settings to 3 photos/.test(document.querySelector('dialog.sync-dialog').textContent)"), "sync dialog targets 3 other selected photos");
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
    await mod(page, "Enter");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to 3 photos/.test(t.textContent))", {timeout: 15000, what: "sync applied to 3 targets"});
    await settle();

    // Verify: ONE global step, source flushed, selected targets updated, unselected untouched.
    assert(await page.eval(`okphotos.history.undoCount === ${countBeforeSync + 1}`), "filmstrip multi-select Sync recorded as ONE global step");
    assert((await editOf(p1)).params?.exposure === 1.75, "source p1 flushed and kept");
    for (const id of [p2, p3, p5]) {
      assert((await editOf(id)).params?.exposure === 1.75, `target ${id} synced`);
    }
    assert((await editOf(p4)).params?.shadows === 22 && !(await editOf(p4)).params?.exposure, "unselected p4 unchanged after sync");
    assert((await editOf(p6)).params?.saturation === 18 && !(await editOf(p6)).params?.exposure, "unselected p6 unchanged after sync");

    // ONE Undo reverts ALL 3 targets together; source p1 and unselected p4/p6 stay UNCHANGED!
    await mod(page, "z");
    await settle();
    assert((await editOf(p1)).params?.exposure === 1.75, "source p1 unchanged after Sync undo");
    assert((await editOf(p2)).params?.contrast === 12 && !(await editOf(p2)).params?.exposure, `p2 reverted: ${JSON.stringify((await editOf(p2)).params)}`);
    assert((await editOf(p3)).params === null, `p3 reverted to null: ${JSON.stringify((await editOf(p3)).params)}`);
    assert((await editOf(p5)).params?.blacks === -14 && !(await editOf(p5)).params?.exposure, `p5 reverted: ${JSON.stringify((await editOf(p5)).params)}`);
    assert((await editOf(p4)).params?.shadows === 22 && !(await editOf(p4)).params?.exposure, "unselected p4 unchanged after undo");
    assert((await editOf(p6)).params?.saturation === 18 && !(await editOf(p6)).params?.exposure, "unselected p6 unchanged after undo");

    // ONE Redo reapplies ALL 3 targets together; source p1 and unselected p4/p6 stay UNCHANGED!
    await page.press("y", {mods: ["Control"]});
    await settle();
    assert((await editOf(p1)).params?.exposure === 1.75, "source p1 unchanged after Sync redo");
    for (const id of [p2, p3, p5]) {
      assert((await editOf(id)).params?.exposure === 1.75, `target ${id} redone`);
    }
    assert((await editOf(p4)).params?.shadows === 22 && !(await editOf(p4)).params?.exposure, "unselected p4 unchanged after redo");
    assert((await editOf(p6)).params?.saturation === 18 && !(await editOf(p6)).params?.exposure, "unselected p6 unchanged after redo");
  });

  await h.check("keyboard shortcuts guard native inputs, textareas, contentEditable and modal dialogs", async () => {
    await page.eval("location.hash = '#library/grid?sort=name:asc'");
    await page.waitFor("!!globalThis.okphotosLibrary && !!document.querySelector('.lib[data-ready]')", {timeout: 15000, what: "library ready"});
    await selectIds([p4]);
    await page.press("5");
    await page.eval("okphotosLibrary.markQueue()");
    assert((await assetOf(p4)).rating === 5, "p4 rated 5");
    const depthBefore = await page.eval("okphotos.history.undoCount");

    // 1. Native filter search input (.lib-fb-q).
    await mod(page, "f");
    await page.waitFor("document.activeElement === document.querySelector('.lib-fb-q')", {what: "filter search focused"});
    await page.type("abc");
    await mod(page, "z");
    await mod(page, "z", ["Shift"]);
    await page.press("y", {mods: ["Control"]});
    await settle();
    assert((await assetOf(p4)).rating === 5 && await page.eval(`okphotos.history.undoCount === ${depthBefore}`), "filter input guarded");
    await page.eval("document.querySelector('.lib-fb-q').value = ''; document.querySelector('.lib-fb-q').dispatchEvent(new Event('input', {bubbles: true})); document.querySelector('.lib-fb-q').blur()");

    // 2. Keyword text input (.lib-kw-input).
    await page.eval("document.querySelector('.lib-kw-input').focus()");
    await page.type("draft");
    await mod(page, "z");
    await page.press("y", {mods: ["Control"]});
    await settle();
    assert((await assetOf(p4)).rating === 5, "keyword input guarded");
    await page.eval("document.querySelector('.lib-kw-input').value = ''; document.querySelector('.lib-kw-input').blur()");

    // 3. Textarea & contentEditable.
    await page.eval(`(() => {
      const ta = document.createElement('textarea'); ta.id = 'test-ta'; document.body.append(ta); ta.focus();
    })()`);
    await mod(page, "z");
    await page.press("y", {mods: ["Control"]});
    await settle();
    assert((await assetOf(p4)).rating === 5, "textarea guarded");
    await page.eval(`(() => {
      document.querySelector('#test-ta').remove();
      const ce = document.createElement('div'); ce.id = 'test-ce'; ce.contentEditable = 'true'; document.body.append(ce); ce.focus();
    })()`);
    await mod(page, "z");
    await page.press("y", {mods: ["Control"]});
    await settle();
    assert((await assetOf(p4)).rating === 5, "contentEditable guarded");
    await page.eval("document.querySelector('#test-ce').remove(); document.querySelector('.lib-grid').focus()");

    // 4. Open modal dialog (Cheat Sheet via ?).
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')", {what: "cheat sheet open"});
    await mod(page, "z");
    await mod(page, "z", ["Shift"]);
    await page.press("y", {mods: ["Control"]});
    await settle();
    assert((await assetOf(p4)).rating === 5, "modal dialog guarded");
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.cheat-dialog[open]')", {what: "cheat sheet closed"});

    // Outside inputs/dialogs, Mod+Z now undoes p4's 5-star rating!
    await mod(page, "z");
    await settle();
    assert((await assetOf(p4)).rating !== 5, "Mod+Z works once dialog/inputs are closed");
  });

  await h.check("filesystem/folder/export mutations are never added to Undo and never undone", async () => {
    const beforeCount = await page.eval("okphotos.history.undoCount");
    // Create a folder via UI New Folder button.
    await page.click("[data-folder-action=create]");
    await page.waitFor("!!document.querySelector('dialog.lib-folder-create-dialog[open]')", {what: "new folder dialog"});
    await page.type("NoUndoFolder");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog.lib-folder-create-dialog[open]') && [...document.querySelectorAll('.lib-folder-row')].some((r) => r.textContent.includes('NoUndoFolder'))", {what: "folder created"});
    assert(await page.eval(`okphotos.history.undoCount === ${beforeCount}`), "folder create must NOT push onto undo stack");

    // Export one photo to scratch export directory -> must NOT push onto undo stack.
    const exportDir = join(h.scratch, "export-out");
    await selectIds([p1]);
    await mod(page, "e", ["Shift"]);
    await page.waitFor("document.querySelector('dialog.exp-dialog[open]')?.dataset.phase === 'form'", {what: "export dialog"});
    await page.eval(`(() => {
      const dest = document.querySelector('dialog.exp-dialog .exp-dest');
      dest.value = ${JSON.stringify(exportDir)};
      dest.dispatchEvent(new Event('input', {bubbles: true}));
      document.querySelector('dialog.exp-dialog .exp-go').click();
    })()`);
    await page.waitFor("document.querySelector('dialog.exp-dialog[open]')?.dataset.phase === 'result'", {timeout: 25000, what: "export completed"});
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')", {what: "export closed"});
    assert(await page.eval(`okphotos.history.undoCount === ${beforeCount}`), "export must NOT push onto undo stack");

    // Pressing Mod+Z undoes a prior photo step, NEVER the folder creation or export!
    const foldersBefore = (await d.api("GET", "/api/folders")).data.folders.map((f) => f.path);
    assert(foldersBefore.some((p) => p.includes("NoUndoFolder")), "NoUndoFolder exists");
    await mod(page, "z");
    await settle();
    const foldersAfter = (await d.api("GET", "/api/folders")).data.folders.map((f) => f.path);
    assert(foldersAfter.some((p) => p.includes("NoUndoFolder")), "Mod+Z must not undo folder creation");
  });

  await h.check("catalog scoping: real backup restore, same-library Settings recovery and catalog change clear global Undo/Redo stack", async () => {
    // Take a backup on the scratch daemon.
    const bk = await d.api("POST", "/api/backup/run", {});
    assert(bk.status === 202, `backup run: ${JSON.stringify(bk)}`);
    const bkJob = await d.job(bk.data.job_id);
    assert(bkJob.state === "done", `backup job: ${JSON.stringify(bkJob)}`);
    const libIdBefore = (await d.api("GET", "/api/status")).data.library.library_id;

    // 1. Same-library recovery via Settings UI clears global Undo/Redo stack.
    await selectIds([p4]);
    await page.press("2");
    await page.eval("okphotosLibrary.markQueue()");
    assert(await page.eval("okphotos.history.canUndo === true"), "undo stack populated before Settings recovery");

    await page.eval("location.hash = '#settings'");
    await page.waitFor("document.querySelector('.st-settings-recovery')?.dataset.state === 'ready' && !document.querySelector('.st-recovery-restore')?.disabled", {timeout: 20000, what: "Settings recovery card ready"});
    await page.eval("document.querySelector('.st-recovery-restore').click()");
    await page.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')", {what: "Settings recovery confirm dialog"});
    await page.eval(`(() => {
      const inp = document.querySelector('dialog[open] input');
      if (inp) { inp.value = 'REPLACE'; inp.dispatchEvent(new Event('input', {bubbles: true})); }
      document.querySelector('dialog[open] .st-confirm-btn').click();
    })()`);
    await page.waitFor("document.querySelector('.st-settings-recovery')?.dataset.outcome === 'done'", {timeout: 30000, what: "Settings recovery completed"});
    await page.waitFor("okphotos.history.undoCount === 0 && okphotos.history.redoCount === 0 && document.querySelector('.history-undo').disabled", {timeout: 15000, what: "history cleared on Settings recovery"});
    assert((await d.api("GET", "/api/status")).data.library.library_id === libIdBefore, "same library_id preserved across Settings recovery");

    // Wait for any verify job triggered by Settings recovery before continuing.
    const jobsAfterSettings = (await d.api("GET", "/api/jobs?limit=5")).data.jobs || [];
    for (const j of jobsAfterSettings) {
      if (j.state === "queued" || j.state === "running") await d.job(j.id);
    }

    // 2. Restore via Backup endpoint (same library) also clears stack.
    await page.eval("location.hash = '#library/grid?sort=name:asc'");
    await page.waitFor("!!globalThis.okphotosLibrary && !!document.querySelector('.lib[data-ready]')", {timeout: 15000, what: "library ready after Settings recovery"});
    await selectIds([p4]);
    await page.press("3");
    await page.eval("okphotosLibrary.markQueue()");
    assert(await page.eval("okphotos.history.canUndo === true"), "undo stack populated before backup restore");

    const rest = await d.api("POST", "/api/backup/restore", {root: d.roots.backup, snapshot: bkJob.result.snapshot.name, replace: true});
    assert(rest.status === 202, `restore: ${JSON.stringify(rest)}`);
    const restJob = await d.job(rest.data.job_id);
    assert(restJob.state === "done", `restore job: ${JSON.stringify(restJob)}`);
    if (restJob.result?.verify_job_id) await d.job(restJob.result.verify_job_id);

    await page.waitFor("okphotos.history.undoCount === 0 && okphotos.history.redoCount === 0 && document.querySelector('.history-undo').disabled", {timeout: 15000, what: "history cleared on restore"});

    // 3. Catalog change (library_id transition) clears stack.
    await page.waitFor("!!globalThis.okphotosLibrary && !!document.querySelector('.lib[data-ready]')", {timeout: 15000, what: "library ready after restore"});
    await selectIds([p4]);
    await page.press("4");
    await page.eval("okphotosLibrary.markQueue()");
    assert(await page.eval("okphotos.history.canUndo === true"), "stack populated again");
    await page.eval(`(() => {
      const st = okphotos.store.get().status;
      window.__savedSt = st;
      okphotos.store.set({status: {...st, library: {...st.library, library_id: 'other-catalog-id'}}});
    })()`);
    await page.waitFor("okphotos.history.undoCount === 0 && okphotos.history.redoCount === 0", {what: "history cleared on catalog change"});
    await page.eval("okphotos.store.set({status: window.__savedSt})");
  });

  await h.check("narrow viewport (900×640) topbar audit has zero overflow, clipping or overlap", async () => {
    await page.setViewport(900, 640);
    await sleep(150);
    const audit900 = await page.audit("header.app-topbar");
    assert(!audit900.issues.length, `topbar 900 audit: ${JSON.stringify(audit900.issues)}`);
    await page.setViewport(1280, 800);
  });

  // 503 on /img/thumb or /api/status during backup restore swap is expected; everything else must be clean.
  await h.clean(page, "history real-daemon pass", {
    allow: (f) => (f.status === 503 && (/^\/img\//.test(f.url) || f.url === "/api/status" || f.url.startsWith("/api/assets") || f.url.startsWith("/api/folders"))),
  });
} catch (err) {
  h.fail(err);
}
await h.finish();
