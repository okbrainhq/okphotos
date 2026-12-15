// tests/ui/filmstrip-sync.smoke.mjs - isolated browser smoke pass for Develop filmstrip
// multi-selection, active source highlighting/promotion, and Sync (mock-only, no daemon/live data).
//
//   node tests/ui/filmstrip-sync.smoke.mjs [--chrome PATH]
import assert from "node:assert/strict";
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {findChromium, launch} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("filmstrip-sync smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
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
    console.log(`  FAIL ${name}\n       ${err.message.split("\n").join("\n       ")}`);
  }
}

const browser = await launch(chrome);
try {
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const base = `http://127.0.0.1:${server.address().port}`;
  const page = await browser.newPage();

  const waitEdit = (id, what = `photo ${id} in edit mode`) =>
    page.waitFor(`okDevelop.state?.id === ${id} && okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1`, {timeout: 15000, what});
  const waitSaved = () => page.waitFor("okDevelop.state?.saveState === 'saved'", {timeout: 10000, what: "edit saved"});
  const clickCell = async (id, mods = []) => {
    const r = await page.eval(`(() => {
      okDevelop.instance.revealStrip(${id});
      const c = document.querySelector('.filmstrip-cell[data-id="${id}"]');
      if (!c) return null;
      const b = c.getBoundingClientRect();
      return {x: b.x + b.width / 2, y: b.y + b.height / 2};
    })()`);
    assert.ok(r, `filmstrip cell ${id} not found`);
    const modifiers = (mods.includes("Alt") ? 1 : 0) | (mods.includes("Control") ? 2 : 0) | (mods.includes("Meta") ? 4 : 0) | (mods.includes("Shift") ? 8 : 0);
    await page.send("Input.dispatchMouseEvent", {type: "mousePressed", x: r.x, y: r.y, button: "left", buttons: 1, clickCount: 1, modifiers});
    await page.send("Input.dispatchMouseEvent", {type: "mouseReleased", x: r.x, y: r.y, button: "left", buttons: 0, clickCount: 1, modifiers});
  };
  const getEdit = (id) => page.eval(`okphotosMock.fetch('/api/assets/${id}/edit').then((r) => r.json())`);
  const putEdit = (id, params) => page.eval(`okphotosMock.fetch('/api/assets/${id}/edit', {method: 'PUT', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({params: ${JSON.stringify(params)}, label: 'Fixture'})}).then((r) => r.json())`);

  // Boot the app once to locate a deterministic mock folder with > 150 photos (beyond old 96 cap), >= 5 RAWs and >= 1 unsupported file.
  await page.goto(`${base}/?mock=1&mock_speed=10#develop`);
  await page.waitFor("!!globalThis.okphotosMock && !!globalThis.okDevelop", {timeout: 15000, what: "Develop booted"});
  const fixture = await page.eval(`(async () => {
    const folders = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
    for (const f of folders) {
      const ids = (await okphotosMock.fetch('/api/assets/ids?folder=' + f.id).then((r) => r.json())).ids;
      if (ids.length < 150) continue;
      const items = (await okphotosMock.fetch('/api/assets/batch', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids: ids.slice(0, 60)})}).then((r) => r.json())).items;
      const raws = items.filter((a) => a.develop?.ok);
      const unsup = items.find((a) => a.develop && !a.develop.ok);
      if (raws.length >= 5 && unsup) {
        return {folder: f.id, total: ids.length, firstId: ids[0], lastId: ids[ids.length - 1], ids: ids.slice(0, 20), raws: raws.slice(0, 5).map((a) => ({id: a.id, name: a.name})), unsup: {id: unsup.id, name: unsup.name}};
      }
    }
    return null;
  })()`);
  assert.ok(fixture, "could not find a mock folder with >= 150 photos, >= 5 RAWs and an unsupported asset");
  const [r0, r1, r2, r3, r4] = fixture.raws;
  const unsup = fixture.unsup;

  await page.eval(`location.hash = '#develop?id=${r0.id}&folder=${fixture.folder}'`);
  await waitEdit(r0.id);
  await page.waitFor(`okDevelop.state?.stripCount === ${fixture.total} && !!document.querySelector('.filmstrip-cell[data-id="${r0.id}"]')`, {timeout: 10000, what: "folder filmstrip rendered"});

  await check("folder strip starts as single selection; Cmd+click and Ctrl+click toggle while keeping first-selected source", async () => {
    const s0 = await page.eval("okDevelop.state");
    assert.deepEqual(s0.selection, [r0.id]);
    assert.equal(await page.eval("document.querySelector('[data-action=sync]').disabled"), true, "Sync disabled on single selection");
    assert.equal(await page.eval("document.querySelector('.filmstrip-selected').hidden"), true, "count hidden on single selection");

    // Cmd+click adds r2 while keeping r0 active source.
    await clickCell(r2.id, ["Meta"]);
    await page.waitFor(`okDevelop.state.selection.length === 2`);
    let s = await page.eval("okDevelop.state");
    assert.equal(s.id, r0.id, "active photo stays first-selected");
    assert.deepEqual(s.selection, [r0.id, r2.id]);
    assert.equal(await page.eval("document.querySelector('.filmstrip-selected').textContent"), "2 selected");
    assert.equal(await page.eval("document.querySelector('[data-action=sync]').disabled"), false, "Sync enabled on multi-selection");

    // Distinct visual highlighting: active source vs other selected vs unselected.
    const styles = await page.eval(`(() => {
      const pick = (id) => {
        const el = document.querySelector('.filmstrip-cell[data-id="' + id + '"]');
        const cs = getComputedStyle(el);
        return {
          active: el.classList.contains('active'),
          selected: el.classList.contains('selected'),
          ariaSelected: el.getAttribute('aria-selected'),
          ariaCurrent: el.getAttribute('aria-current'),
          role: el.dataset.role,
          border: cs.borderTopColor,
          outline: cs.outlineColor,
          outlineWidth: cs.outlineWidth,
          bg: cs.backgroundColor,
        };
      };
      return {source: pick(${r0.id}), other: pick(${r2.id}), plain: pick(${r1.id})};
    })()`);
    assert.equal(styles.source.active, true);
    assert.equal(styles.source.selected, true);
    assert.equal(styles.source.ariaCurrent, "true");
    assert.equal(styles.source.role, "source");
    assert.equal(styles.other.active, false);
    assert.equal(styles.other.selected, true);
    assert.equal(styles.other.ariaSelected, "true");
    assert.equal(styles.other.ariaCurrent, null);
    assert.equal(styles.other.role, "selected");
    assert.equal(styles.plain.active, false);
    assert.equal(styles.plain.selected, false);
    assert.equal(styles.plain.ariaSelected, "false");
    assert.notEqual(styles.source.border, styles.other.border, "source border differs from secondary selected");
    assert.notEqual(styles.source.outlineWidth, styles.other.outlineWidth, "source outline width differs from secondary selected");
    assert.notEqual(styles.other.border, styles.plain.border, "secondary selected border differs from unselected");

    // Ctrl+click toggles r3 on and r2 off (including macOS Ctrl+click path).
    await clickCell(r3.id, ["Control"]);
    await page.waitFor(`okDevelop.state.selection.length === 3`);
    assert.equal((await page.eval("okDevelop.state")).id, r0.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r0.id, r2.id, r3.id]);
    assert.equal(await page.eval("document.querySelector('.filmstrip-selected').textContent"), "3 selected");

    await clickCell(r2.id, ["Control"]);
    await page.waitFor(`okDevelop.state.selection.length === 2`);
    assert.equal((await page.eval("okDevelop.state")).id, r0.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r0.id, r3.id]);
  });

  await check("plain click collapses to single selection; Shift+click selects forward and backward ranges from anchor", async () => {
    const stripBefore = await page.eval("okDevelop.state.stripCount");
    await clickCell(r1.id);
    await waitEdit(r1.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r1.id]);
    assert.equal(await page.eval("document.querySelector('.filmstrip-selected').hidden"), true);
    assert.equal(await page.eval("okDevelop.state.stripCount"), stripBefore, "available strip items unchanged");

    // Forward Shift+click from r1 to r3.
    await clickCell(r3.id, ["Shift"]);
    const a = fixture.ids.indexOf(r1.id);
    const b = fixture.ids.indexOf(r3.id);
    const fwdRange = fixture.ids.slice(Math.min(a, b), Math.max(a, b) + 1);
    await page.waitFor(`okDevelop.state.selection.length === ${fwdRange.length}`);
    assert.equal((await page.eval("okDevelop.state")).id, r1.id, "forward Shift+click keeps first-selected source");
    assert.deepEqual((await page.eval("okDevelop.state")).selection, fwdRange);

    // Backward Shift+click from r3 to r1 keeps r3 as active source.
    await clickCell(r3.id);
    await waitEdit(r3.id);
    await clickCell(r1.id, ["Shift"]);
    await page.waitFor(`okDevelop.state.selection.length === ${fwdRange.length}`);
    assert.equal((await page.eval("okDevelop.state")).id, r3.id, "backward Shift+click keeps first-selected source");
    assert.deepEqual((await page.eval("okDevelop.state")).selection, fwdRange);
  });

  await check("Shift+click from first to last in large collection (>96 photos) selects ALL photos and matches total count", async () => {
    assert.ok(fixture.total > 96, `expected > 96 photos in collection, got ${fixture.total}`);
    // Click first photo in folder.
    await clickCell(fixture.firstId);
    await page.waitFor(`okDevelop.state?.id === ${fixture.firstId} && okDevelop.state?.selection.length === 1`, {timeout: 15000});

    // Scroll the filmstrip all the way to the very end and verify the true last photo of the collection is rendered.
    await page.eval("(() => { const l = document.querySelector('.filmstrip-list'); l.scrollLeft = l.scrollWidth; })()");
    await page.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${fixture.lastId}"]')`, {timeout: 10000, what: "true last photo cell rendered at end of strip"});

    // Shift+click the last thumbnail in the filmstrip -> MUST select ALL fixture.total photos!
    await clickCell(fixture.lastId, ["Shift"]);
    await page.waitFor(`okDevelop.state.selection.length === ${fixture.total}`, {timeout: 10000, what: "all photos in collection selected"});
    const countText = await page.eval("document.querySelector('.filmstrip-count').textContent");
    const selText = await page.eval("document.querySelector('.filmstrip-selected').textContent");
    assert.equal(countText, `1 of ${fixture.total.toLocaleString("en-US")}`);
    assert.equal(selText, `${fixture.total.toLocaleString("en-US")} selected`);

    // Plain click back to r0 collapses to 1; Mod+A also selects ALL photos in the collection.
    await clickCell(r0.id);
    await waitEdit(r0.id);
    assert.equal((await page.eval("okDevelop.state.selection.length")), 1);
    await page.eval("document.activeElement?.blur()");
    await page.press("a", {mods: [MOD]});
    await page.waitFor(`okDevelop.state.selection.length === ${fixture.total}`, {timeout: 10000, what: "Mod+A selected all"});
    assert.equal((await page.eval("okDevelop.state.id")), r0.id, "Mod+A keeps current active source");
    await clickCell(r0.id);
    await page.waitFor("okDevelop.state.selection.length === 1");
  });

  await check("multi-selection disables and grays out right-hand sidebar and single-photo tools; single click re-enables", async () => {
    await clickCell(r0.id);
    await waitEdit(r0.id);
    // Single selection: right sidebar enabled.
    const single = await page.eval(`(() => ({
      multiDisabled: okDevelop.state.multiDisabled,
      hasClass: document.querySelector('.dev-right').classList.contains('is-multi-disabled'),
      inert: document.querySelector('.dev-right').inert,
      bannerHidden: document.querySelector('.dev-multi-banner').hidden,
      sliderDisabled: document.querySelector('.dev-slider[data-param=exposure] input').disabled,
      addLayerDisabled: document.querySelector('[data-action=add-layer]').disabled,
      clipIndDisabled: document.querySelector('.clip-indicator.shadows').disabled,
      copyDisabled: document.querySelector('[data-action=copy]').disabled,
      resetText: document.querySelector('[data-action=reset]').textContent,
    }))()`);
    assert.equal(single.multiDisabled, false);
    assert.equal(single.hasClass, false);
    assert.equal(single.inert, false);
    assert.equal(single.bannerHidden, true);
    assert.equal(single.sliderDisabled, false);
    assert.equal(single.addLayerDisabled, false);
    assert.equal(single.clipIndDisabled, false);
    assert.equal(single.copyDisabled, false);
    assert.equal(single.resetText, "Reset");

    // Multi-select r0 + r1: right sidebar is disabled and grayed out, Sync & Reset all are enabled.
    await clickCell(r1.id, ["Meta"]);
    await page.waitFor("okDevelop.state.selection.length === 2");
    const multi = await page.eval(`(() => {
      const right = document.querySelector('.dev-right');
      const cs = getComputedStyle(right);
      return {
        multiDisabled: okDevelop.state.multiDisabled,
        hasClass: right.classList.contains('is-multi-disabled'),
        inert: right.inert,
        opacity: Number(cs.opacity),
        filter: cs.filter,
        pointerEvents: cs.pointerEvents,
        bannerHidden: document.querySelector('.dev-multi-banner').hidden,
        sliderDisabled: document.querySelector('.dev-slider[data-param=exposure] input').disabled,
        addLayerDisabled: document.querySelector('[data-action=add-layer]').disabled,
        clipIndDisabled: document.querySelector('.clip-indicator.shadows').disabled,
        copyDisabled: document.querySelector('[data-action=copy]').disabled,
        syncDisabled: document.querySelector('[data-action=sync]').disabled,
        resetDisabled: document.querySelector('[data-action=reset]').disabled,
        resetText: document.querySelector('[data-action=reset]').textContent,
        pasteDisabled: document.querySelector('[data-action=paste]').disabled,
        presetDisabled: document.querySelector('.preset-list .dev-item')?.disabled,
        historyItemDisabled: document.querySelector('.history-list .dev-item')?.disabled,
      };
    })()`);
    assert.equal(multi.multiDisabled, true);
    assert.equal(multi.hasClass, true);
    assert.equal(multi.inert, true);
    assert.ok(multi.opacity < 0.8, `expected grayed-out opacity < 0.8, got ${multi.opacity}`);
    assert.match(multi.filter, /grayscale/, `expected grayscale filter, got ${multi.filter}`);
    assert.equal(multi.pointerEvents, "none");
    assert.equal(multi.bannerHidden, false);
    assert.equal(multi.sliderDisabled, true, "right sidebar sliders disabled");
    assert.equal(multi.addLayerDisabled, true, "layers panel disabled");
    assert.equal(multi.clipIndDisabled, true, "histogram clip buttons disabled");
    assert.equal(multi.copyDisabled, true, "Copy disabled in multi-select");
    assert.equal(multi.syncDisabled, false, "Sync enabled in multi-select");
    assert.equal(multi.resetDisabled, false, "Reset all enabled in multi-select");
    assert.equal(multi.resetText, "Reset all");
    assert.equal(multi.pasteDisabled, false, "Paste enabled in multi-select");
    assert.equal(multi.presetDisabled, false, "Presets enabled in multi-select (apply to all)");
    assert.equal(multi.historyItemDisabled, true, "single-photo history steps disabled in multi-select");

    // Attempting to mutate single-photo param while multi-selected is blocked.
    const expBefore = await page.eval("okDevelop.state.params.exposure");
    await page.eval("okDevelop.instance.setParam('exposure', 2.5)");
    assert.equal(await page.eval("okDevelop.state.params.exposure"), expBefore, "single-photo edit blocked during multi-select");

    // Clicking single photo re-enables right sidebar cleanly.
    await clickCell(r0.id);
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
    assert.equal(await page.eval("document.querySelector('.dev-slider[data-param=exposure] input').disabled"), false);
  });

  await check("deselecting active source promotes next selected and saves previous edits; last photo stays selected", async () => {
    await clickCell(r0.id);
    await waitEdit(r0.id);
    // Edit single photo FIRST (unsaved pending edit), then multi-select r2 & r1.
    await page.eval("okDevelop.instance.setParam('exposure', 0.77)");
    await clickCell(r2.id, ["Meta"]);
    await clickCell(r1.id, ["Meta"]);
    await page.waitFor("okDevelop.state.selection.length === 3");

    // Deselect active r0 -> promotes r2, saves r0, keeps [r2, r1].
    await clickCell(r0.id, ["Meta"]);
    await waitEdit(r2.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r2.id, r1.id]);
    assert.equal(await page.eval("document.querySelector('.filmstrip-selected').textContent"), "2 selected");
    assert.equal((await getEdit(r0.id)).params?.exposure, 0.77, "previous active photo edit saved on promote");

    // Deselect r2 -> promotes r1; then Ctrl/Cmd+clicking sole remaining r1 is a no-op.
    await clickCell(r2.id, ["Meta"]);
    await waitEdit(r1.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r1.id]);
    await clickCell(r1.id, ["Meta"]);
    assert.equal((await page.eval("okDevelop.state")).id, r1.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r1.id]);
  });

  await check("Sync… saves active edits first, applies chosen groups only to selected others, leaves unselected unaffected, handles unsupported/skipped", async () => {
    // Seed known distinct baseline edits on r1 (selected target), r2 & r3 (unselected), and reset r0.
    await putEdit(r0.id, null);
    await putEdit(r1.id, {v: 1, exposure: -0.25, contrast: -15, wb: {mode: "custom", temp: 4100, tint: -4}});
    await putEdit(r2.id, {v: 1, exposure: -0.5, contrast: 12});
    await putEdit(r3.id, {v: 1, exposure: -0.9, saturation: 20});

    await clickCell(r0.id);
    await waitEdit(r0.id);

    // Record exact request order for PUT /edit vs POST /api/edits/paste.
    await page.eval(`(async () => {
      const api = await import('/static/api.js');
      const m = globalThis.okphotosMock;
      window.__syncLog = [];
      api.setBackend({mode: 'mock', EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
        if (init?.method === 'PUT' && path.endsWith('/edit')) window.__syncLog.push({op: 'put', path, body: JSON.parse(init.body)});
        if (path === '/api/edits/paste') window.__syncLog.push({op: 'paste', body: JSON.parse(init.body)});
        return m.fetch(path, init);
      }});
    })()`);

    // Make unsaved edits on single photo r0 FIRST (do NOT wait for debounce!), then multi-select r1 & unsup and click Sync…
    await page.eval("okDevelop.instance.setParam('exposure', 1.45); okDevelop.instance.setParam('saturation', 35);");
    assert.equal((await page.eval("okDevelop.state")).saveState, "pending", "active photo has unsaved edit");
    await clickCell(r1.id, ["Meta"]);
    await clickCell(unsup.id, ["Control"]);
    await page.waitFor("okDevelop.state.selection.length === 3");

    await page.click("[data-action=sync]");
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')", {what: "sync dialog"});
    const dlg = await page.eval("({title: document.querySelector('dialog.sync-dialog h2, dialog.sync-dialog .dialog-title, dialog.sync-dialog')?.textContent})");
    assert.match(dlg.title, /Sync settings to 2 photos/, dlg.title);
    assert.ok(dlg.title.includes(r0.name), `dialog names active source ${r0.name}: ${dlg.title}`);

    // Choose ONLY Tone (leave Color/saturation out).
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
    await page.press("Enter", {mods: [MOD]});

    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to 1 photo/.test(t.textContent) && /1 cannot be developed/.test(t.textContent))", {what: "sync toast with unsupported count"});

    const log = await page.eval("window.__syncLog");
    const putIdx = log.findIndex((x) => x.op === "put" && x.path === `/api/assets/${r0.id}/edit`);
    const pasteIdx = log.findIndex((x) => x.op === "paste");
    assert.ok(putIdx >= 0 && pasteIdx > putIdx, `expected source PUT before paste, got ${JSON.stringify(log)}`);
    assert.deepEqual(log[pasteIdx].body.to, [r1.id, unsup.id], "paste targeted only selected others");
    assert.deepEqual(log[pasteIdx].body.groups, ["tone"]);

    // Verify stored edits: r0 saved, r1 updated only for tone, unselected r2 & r3 untouched, unsup skipped.
    const e0 = await getEdit(r0.id);
    const e1 = await getEdit(r1.id);
    const e2 = await getEdit(r2.id);
    const e3 = await getEdit(r3.id);
    const eU = await getEdit(unsup.id);
    assert.equal(e0.params?.exposure, 1.45);
    assert.equal(e0.params?.saturation, 35);
    assert.equal(e1.params?.exposure, 1.45, "selected target received synced tone");
    assert.equal(e1.params?.contrast, undefined, "selected target took source's default contrast within tone group");
    assert.deepEqual(e1.params?.wb, {mode: "custom", temp: 4100, tint: -4}, "selected target kept non-synced wb group");
    assert.equal(e1.params?.saturation, undefined, "selected target did not receive unchecked color group");
    assert.deepEqual(e2.params, {v: 1, exposure: -0.5, contrast: 12}, "unselected photo r2 unaffected");
    assert.deepEqual(e3.params, {v: 1, exposure: -0.9, saturation: 20}, "unselected photo r3 unaffected");
    assert.equal(eU.params, null, "unsupported photo remained unedited");

    // Keyboard shortcut (Mod+Shift+S) when all targets are unchanged reports no photos updated.
    await clickCell(unsup.id, ["Meta"]); // deselect unsupported -> [r0, r1]
    await page.waitFor("okDevelop.state.selection.length === 2");
    await page.eval("document.activeElement?.blur()");
    await page.press("s", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')");
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /No photos updated/.test(t.textContent) && /1 unchanged/.test(t.textContent))", {what: "unchanged toast"});

    // Keyboard shortcut when all selected targets are unsupported reports cleanly.
    await clickCell(r0.id);
    await clickCell(unsup.id, ["Meta"]);
    await page.waitFor("okDevelop.state.selection.length === 2");
    await page.eval("document.activeElement?.blur()");
    await page.press("s", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /No selected photos can be developed/.test(t.textContent) && /1 cannot be developed/.test(t.textContent))", {what: "all-unsupported toast"});

    // Restore default mock backend.
    await page.eval(`(async () => { const api = await import('/static/api.js'); const m = globalThis.okphotosMock; api.setBackend({mode: 'mock', fetch: m.fetch, EventSource: m.EventSource, imageURL: m.imageURL}); })()`);
  });

  await check("Reset all, Presets, Paste, and Export apply to ALL selected photos in multi-select with ONE Undo/Redo", async () => {
    await putEdit(r1.id, {v: 1, exposure: -0.6, saturation: 25});
    await putEdit(r2.id, {v: 1, shadows: 30});
    await putEdit(r3.id, {v: 1, blacks: -18});

    // Open single photo r0, make an edit, copy it to clipboard (for Paste test), then multi-select [r0, r1, r2, unsup].
    await clickCell(r0.id);
    await waitEdit(r0.id);
    await page.eval("document.querySelector('[data-action=reset]').click()");
    await page.waitFor("okDevelop.state.reset === true");
    await page.eval("okDevelop.instance.setParam('exposure', 1.1); okDevelop.instance.setParam('contrast', 15);");
    await waitSaved();
    // Copy tone settings while single-selected so we can test multi-select Paste below.
    await page.click("[data-action=copy]");
    await page.waitFor("!!document.querySelector('dialog.copy-dialog[open]')");
    await page.eval("[...document.querySelectorAll('dialog.copy-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.copy-dialog input[data-group=tone]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("!document.querySelector('dialog.copy-dialog[open]')");

    await clickCell(r1.id, ["Meta"]);
    await clickCell(r2.id, ["Meta"]);
    await clickCell(unsup.id, ["Meta"]);
    await page.waitFor("okDevelop.state.selection.length === 4");

    // Click Reset all -> resets r0, r1, r2 to null, skips unsupported, leaves unselected r3 untouched!
    await page.click("[data-action=reset]");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Reset settings on 3 photos/.test(t.textContent) && /1 cannot be developed/.test(t.textContent))", {what: "batch reset toast"});
    assert.equal((await getEdit(r0.id)).params, null, "active r0 reset to null");
    assert.equal((await getEdit(r1.id)).params, null, "selected r1 reset to null");
    assert.equal((await getEdit(r2.id)).params, null, "selected r2 reset to null");
    assert.equal((await page.eval("okDevelop.state.reset")), true, "live active state reset");
    assert.deepEqual((await getEdit(r3.id)).params, {v: 1, blacks: -18}, "unselected r3 untouched");

    // ONE Undo restores all 3 photos (including live r0)!
    await page.eval("document.activeElement?.blur()");
    await page.press("z", {mods: [MOD]});
    await page.waitFor("okDevelop.state.params.exposure === 1.1 && !okDevelop.state.reset", {timeout: 10000, what: "undo restored live r0"});
    await page.eval("okphotos.history.settled()");
    assert.equal((await getEdit(r1.id)).params?.exposure, -0.6, "undo restored r1");
    assert.equal((await getEdit(r2.id)).params?.shadows, 30, "undo restored r2");

    // ONE Redo resets all 3 photos back to null!
    await page.press("z", {mods: [MOD, "Shift"]});
    await page.waitFor("okDevelop.state.reset === true", {timeout: 10000, what: "redo reset live r0"});
    await page.eval("okphotos.history.settled()");
    assert.equal((await getEdit(r1.id)).params, null, "redo reset r1");
    assert.equal((await getEdit(r2.id)).params, null, "redo reset r2");

    // Clicking Paste while multi-selected applies clipboard tone (exposure 1.1) to ALL selected photos (r0, r1, r2)!
    await page.click("[data-action=paste]");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to 3 photos/.test(t.textContent))", {timeout: 10000, what: "batch paste toast"});
    assert.equal((await page.eval("okDevelop.state.params.exposure")), 1.1, "live r0 received paste");
    assert.equal((await getEdit(r1.id)).params?.exposure, 1.1, "r1 received paste");
    assert.equal((await getEdit(r2.id)).params?.exposure, 1.1, "r2 received paste");
    assert.equal((await getEdit(r3.id)).params?.exposure, undefined, "unselected r3 untouched by paste");

    // Clicking a preset while multi-selected applies it to ALL selected photos (active r0 + r1 + r2)!
    await page.eval("[...document.querySelectorAll('.preset-list .dev-item')].find((b) => b.textContent.includes('Warm contrast')).click()");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Warm contrast.*applied to 3 photos/.test(t.textContent))", {timeout: 10000, what: "batch preset toast"});
    assert.equal((await page.eval("okDevelop.state.params.contrast")), 25, "live r0 received preset");
    assert.equal((await getEdit(r0.id)).params?.contrast, 25, "r0 saved preset");
    assert.equal((await getEdit(r1.id)).params?.contrast, 25, "r1 received preset");
    assert.equal((await getEdit(r2.id)).params?.contrast, 25, "r2 received preset");
    assert.equal((await getEdit(r3.id)).params?.contrast, undefined, "unselected r3 untouched by preset");

    // Toolbar Export button exports ALL selected photos!
    await page.click(".dev-export");
    await page.waitFor("!!document.querySelector('dialog.exp-dialog[open]') && document.querySelector('dialog.exp-dialog[open]').dataset.phase === 'form'", {what: "multi-photo export dialog"});
    assert.match(await page.eval("document.querySelector('dialog.exp-dialog h2').textContent"), /Export 4 photos/);
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')");
  });

  await check("unsupported active source disables Sync until deselected and promoted to a developable photo", async () => {
    await clickCell(unsup.id);
    await page.waitFor(`okDevelop.state?.id === ${unsup.id} && okDevelop.state?.mode === 'unsupported'`, {timeout: 10000, what: "unsupported photo opened"});
    await clickCell(r0.id, ["Meta"]);
    await clickCell(r1.id, ["Meta"]);
    await page.waitFor("okDevelop.state.selection.length === 3");
    assert.equal(await page.eval("document.querySelector('[data-action=sync]').disabled"), true, "Sync stays disabled while active photo is unsupported");
    await page.eval("document.activeElement?.blur()");
    await page.press("s", {mods: [MOD, "Shift"]});
    assert.equal(await page.eval("!!document.querySelector('dialog.sync-dialog[open]')"), false, "shortcut does not open Sync on unsupported source");
    // Deselect unsupported active -> promotes r0, opens edit mode, enables Sync for [r1].
    await clickCell(unsup.id, ["Meta"]);
    await waitEdit(r0.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r0.id, r1.id]);
    assert.equal(await page.eval("document.querySelector('[data-action=sync]').disabled"), false, "Sync enabled after promoting developable source");
  });

  await check("Library selection sync workflow (ids=...) is preserved alongside filmstrip refinement and arrow navigation", async () => {
    const libIds = [r0.id, r1.id, r2.id, r3.id];
    await putEdit(r0.id, {v: 1, exposure: 0.2});
    await putEdit(r1.id, {v: 1, exposure: 0.3});
    await putEdit(r2.id, {v: 1, exposure: 0.4});
    await putEdit(r3.id, {v: 1, exposure: 0.5});

    await page.eval(`location.hash = '#develop?id=${r0.id}&ids=${libIds.join(",")}'`);
    await waitEdit(r0.id);
    await page.waitFor(`document.querySelectorAll('.filmstrip-cell').length === ${libIds.length}`);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, libIds);
    assert.equal(await page.eval("document.querySelector('.filmstrip-selected').textContent"), "4 selected");

    // ArrowRight inside Library selection keeps all 4 selected and advances active source to r1.
    await page.eval("document.activeElement?.blur()");
    await page.press("ArrowRight");
    await waitEdit(r1.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, libIds);

    // Plain click r2 collapses selection to [r2], keeping all 4 thumbnails in the strip.
    await clickCell(r2.id);
    await waitEdit(r2.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r2.id]);
    assert.equal(await page.eval("document.querySelectorAll('.filmstrip-cell').length"), libIds.length);

    // Edit single photo r2 FIRST, then multi-select r3 and Sync via shortcut -> r3 updated, r0 & r1 unaffected.
    await page.eval("okDevelop.instance.setParam('exposure', 1.8)");
    await clickCell(r3.id, ["Meta"]);
    await page.waitFor("okDevelop.state.selection.length === 2");
    await page.eval("document.activeElement?.blur()");
    await page.press("s", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')");
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to 1 photo/.test(t.textContent))");
    assert.equal((await getEdit(r2.id)).params?.exposure, 1.8);
    assert.equal((await getEdit(r3.id)).params?.exposure, 1.8, "selected r3 synced");
    assert.equal((await getEdit(r0.id)).params?.exposure, 0.2, "unselected r0 unaffected");
    assert.equal((await getEdit(r1.id)).params?.exposure, 0.3, "unselected r1 unaffected");

    // ArrowLeft steps out of [r2, r3] onto r1 and collapses cleanly to single [r1].
    await page.eval("document.activeElement?.blur()");
    await page.press("ArrowLeft");
    await waitEdit(r1.id);
    assert.deepEqual((await page.eval("okDevelop.state")).selection, [r1.id]);
    await waitSaved();
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const csp = await page.eval("window.__csp || []");
    assert.deepEqual([...page.problems, ...csp], []);
  });
} finally {
  server.close();
  await browser.close();
}

console.log(`filmstrip-sync smoke: ${passed} passed, ${failures.length} failed`);
if (failures.length) process.exit(1);
