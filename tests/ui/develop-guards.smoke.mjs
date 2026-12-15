// tests/ui/develop-guards.smoke.mjs - focused browser regression checks for Develop UI guards:
//   1. exportPhotos flushes active edits, aborts with error toast when save fails, keeps
//      other-target exports working, and cancels cleanly on photo switch or module leave.
//   2. Lens correction checkboxes reflect effective RAW state: unchecked + disabled when
//      unsupported or on Leica Original (keeping the camera-applied note), showing stored
//      toggles when supported even if disabled for another reason (e.g. brush layer lock),
//      without mutating stored lens preferences across treatment switches.
//
//   node tests/ui/develop-guards.smoke.mjs [--chrome PATH]
import assert from "node:assert/strict";
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {findChromium, launch} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("develop-guards smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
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

  const waitEdit = (id, what = `photo ${id} in edit mode`) =>
    page.waitFor(`okDevelop.state?.id === ${id} && okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1`, {timeout: 15000, what});
  const getEdit = (id) => page.eval(`okphotosMock.fetch('/api/assets/${id}/edit').then((r) => r.json())`);
  const putEdit = (id, params) => page.eval(`okphotosMock.fetch('/api/assets/${id}/edit', {method: 'PUT', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({params: ${JSON.stringify(params)}, label: 'Fixture'})}).then((r) => r.json())`);
  const restoreBackend = () => page.eval(`(async () => {
    const api = await import('/static/api.js');
    const m = globalThis.okphotosMock;
    api.setBackend({mode: 'mock', fetch: m.fetch, EventSource: m.EventSource, imageURL: m.imageURL});
    window.__putControl = null;
  })()`);
  const readLensUI = () => page.eval(`(() => {
    const out = {};
    for (const key of ['lens.distortion', 'lens.vignette', 'lens.ca']) {
      const cb = document.querySelector('.lens-row .check[data-param="' + key + '"]');
      const row = cb.closest('.lens-row');
      const note = row.querySelector('.lens-note');
      out[key.split('.')[1]] = {
        checked: cb.querySelector('input').checked,
        disabled: cb.querySelector('input').disabled,
        disabledCls: cb.classList.contains('disabled'),
        noteHidden: note.hidden,
        noteText: note.textContent,
      };
    }
    return out;
  })()`);
  const rightClickCell = async (id) => {
    const r = await page.eval(`(() => {
      const c = document.querySelector('.filmstrip-cell[data-id="${id}"]');
      if (!c) return null;
      c.scrollIntoView({block: "nearest", inline: "nearest"});
      const b = c.getBoundingClientRect();
      return {x: b.x + b.width / 2, y: b.y + b.height / 2};
    })()`);
    assert.ok(r, `filmstrip cell ${id} not found`);
    await page.send("Input.dispatchMouseEvent", {type: "mousePressed", x: r.x, y: r.y, button: "right", buttons: 2, clickCount: 1});
    await page.send("Input.dispatchMouseEvent", {type: "mouseReleased", x: r.x, y: r.y, button: "right", buttons: 0, clickCount: 1});
  };

  await page.goto(`${base}/?mock=1&mock_speed=10#develop`);
  await page.waitFor("!!globalThis.okphotosMock && !!globalThis.okDevelop", {timeout: 15000, what: "Develop booted"});

  const fixture = await page.eval(`(async () => {
    const folders = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
    for (const f of folders) {
      const ids = (await okphotosMock.fetch('/api/assets/ids?folder=' + f.id).then((r) => r.json())).ids;
      if (ids.length < 3) continue;
      const items = (await okphotosMock.fetch('/api/assets/batch', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids: ids.slice(0, 40)})}).then((r) => r.json())).items;
      const raws = items.filter((a) => a.develop?.ok);
      if (raws.length >= 2) return {folder: f.id, r0: {id: raws[0].id, name: raws[0].name}, r1: {id: raws[1].id, name: raws[1].name}};
    }
    return null;
  })()`);
  assert.ok(fixture, "could not find a mock folder with >= 2 RAWs");
  const {r0, r1} = fixture;

  await putEdit(r0.id, null);
  await putEdit(r1.id, null);
  await page.eval(`location.hash = '#develop?id=${r0.id}&folder=${fixture.folder}'`);
  await waitEdit(r0.id);
  await page.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${r1.id}"]')`, {timeout: 10000, what: "filmstrip rendered"});

  await check("exportPhotos blocks active export with error toast on failed flush, keeps other-target export working, and succeeds once save recovers", async () => {
    await page.eval(`(async () => {
      const api = await import('/static/api.js');
      const m = globalThis.okphotosMock;
      window.__putControl = {fail: true, calls: 0};
      api.setBackend({mode: 'mock', EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
        if (init?.method === 'PUT' && path === '/api/assets/${r0.id}/edit') {
          window.__putControl.calls++;
          if (window.__putControl.fail) {
            return new Response(JSON.stringify({error: 'io_error', message: 'Catalog disk full'}), {
              status: 500, headers: {'Content-Type': 'application/json'},
            });
          }
        }
        return m.fetch(path, init);
      }});
    })()`);

    await page.eval("okDevelop.instance.setParam('exposure', 1.35)");
    assert.equal((await page.eval("okDevelop.state")).saveState, "pending");

    // Attempt active-photo export while save fails: must NOT open export dialog; must show helpful error toast.
    await page.eval("document.querySelector('.dev-export').click(); true");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Could not save this photo first/.test(t.textContent) && /Catalog disk full/.test(t.textContent))", {timeout: 10000, what: "export save error toast"});
    assert.equal(await page.eval("!!document.querySelector('dialog.exp-dialog[open]')"), false, "export dialog did not open on failed save");
    assert.equal((await page.eval("okDevelop.state")).saveState, "error");
    assert.equal((await getEdit(r0.id)).params, null, "catalog still has no stale exportable edit");

    // Exporting a different filmstrip photo (r1) still works while r0's saver is in error state.
    await rightClickCell(r1.id);
    await page.waitFor("!!document.querySelector('.context-menu [data-menu-action=export]')", {what: "filmstrip export menu"});
    await page.eval("document.querySelector('.context-menu [data-menu-action=export]').click(); true");
    await page.waitFor("!!document.querySelector('.context-submenu [data-export-action=dialog]')", {what: "filmstrip export dialog item"});
    await page.eval("document.querySelector('.context-submenu [data-export-action=dialog]').click(); true");
    await page.waitFor("!!document.querySelector('dialog.exp-dialog[open]') && document.querySelector('dialog.exp-dialog[open]').dataset.phase === 'form'", {what: "other-target export dialog"});
    assert.equal(await page.eval("document.querySelector('dialog.exp-dialog .exp-scope-one').textContent"), `This photo: ${r1.name}`);
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')", {what: "export dialog closed"});

    // Once save recovers, active-photo export retries flush, saves r0, and opens the dialog.
    await page.eval("window.__putControl.fail = false; true");
    await page.eval("document.querySelector('.dev-export').click(); true");
    await page.waitFor("!!document.querySelector('dialog.exp-dialog[open]') && document.querySelector('dialog.exp-dialog[open]').dataset.phase === 'form'", {what: "active export dialog after recovery"});
    assert.equal((await getEdit(r0.id)).params?.exposure, 1.35, "active photo edit flushed before opening export dialog");
    assert.equal(await page.eval("document.querySelector('dialog.exp-dialog .exp-scope-one').textContent"), `This photo: ${r0.name}`);
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.exp-dialog[open]')");
    await restoreBackend();
  });

  await check("exportPhotos cancels cleanly if the user switches photo or leaves Develop while awaiting flush", async () => {
    const installDeferredPut = (assetId, {failAfter = false} = {}) => page.eval(`(async () => {
      const api = await import('/static/api.js');
      const m = globalThis.okphotosMock;
      window.__deferredPut = {started: false, resolve: null};
      api.setBackend({mode: 'mock', EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
        if (init?.method === 'PUT' && path === '/api/assets/${assetId}/edit' && !window.__deferredPut.started) {
          window.__deferredPut.started = true;
          await new Promise((r) => { window.__deferredPut.resolve = r; });
          if (${failAfter}) {
            return new Response(JSON.stringify({error: 'io_error', message: 'Late failure'}), {
              status: 500, headers: {'Content-Type': 'application/json'},
            });
          }
        }
        return m.fetch(path, init);
      }});
    })()`);

    // 1. Switch to another photo while flush is pending (even if the old PUT later fails).
    await installDeferredPut(r0.id, {failAfter: true});
    await page.eval("okDevelop.instance.setParam('contrast', 18)");
    await page.eval("document.querySelector('.dev-export').click(); true");
    await page.waitFor("window.__deferredPut?.started === true", {timeout: 10000, what: "deferred PUT started"});

    await page.eval(`location.hash = '#develop?id=${r1.id}&folder=${fixture.folder}'`);
    await page.waitFor(`okDevelop.state?.id === ${r1.id}`, {timeout: 10000, what: "switched to r1"});
    await page.eval("window.__deferredPut.resolve(); true");
    await waitEdit(r1.id);
    await new Promise((r) => setTimeout(r, 150));
    assert.equal(await page.eval("!!document.querySelector('dialog.exp-dialog[open]')"), false, "no stale export dialog after switching photo");
    assert.equal(await page.eval("[...document.querySelectorAll('.toast')].some((t) => /Late failure/.test(t.textContent))"), false, "no stale export error toast after switching photo");

    // 2. Leave Develop for Library while flush is pending.
    await installDeferredPut(r1.id);
    await page.eval("okDevelop.instance.setParam('contrast', 24)");
    await page.eval("document.querySelector('.dev-export').click(); true");
    await page.waitFor("window.__deferredPut?.started === true", {timeout: 10000, what: "deferred PUT started for r1"});

    await page.eval("location.hash = '#library/grid'");
    await page.waitFor("location.hash.startsWith('#library/grid') && okDevelop.state === null", {timeout: 10000, what: "left Develop"});
    await page.eval("window.__deferredPut.resolve(); true");
    await new Promise((r) => setTimeout(r, 150));
    assert.equal(await page.eval("!!document.querySelector('dialog.exp-dialog[open]')"), false, "no stale export dialog after leaving Develop");

    await restoreBackend();
  });

  await check("lens checkboxes show effective state (unsupported, layer-locked, Leica Original) without mutating stored preferences", async () => {
    await putEdit(r0.id, null);
    await putEdit(r1.id, null);

    // Patch mock develop.open so r0 is a standard RAW with mixed lens caps and r1 is a Leica Original DNG with mixed lens caps.
    await page.eval(`(() => {
      const d = okphotosMock.control.state.develop;
      const origOpen = d.open.bind(d);
      window.__restoreOpen = () => { d.open = origOpen; };
      d.open = (body) => {
        const res = origOpen(body);
        if (body.id === ${r0.id}) {
          res.capabilities.lens = {distortion: true, vignette: false, ca: true};
        } else if (body.id === ${r1.id}) {
          res.capabilities.lens = {distortion: true, vignette: false, ca: true};
          res.defaults = {...(res.defaults || {}), v: 1, profile: 'leica-original', look: 'linear', sharpen: {amount: 0, radius: 1}};
        }
        return res;
      };
    })()`);

    // 1. Standard RAW with partial lens support: unsupported vignette must be unchecked + disabled despite default true.
    await page.eval(`location.hash = '#develop?id=${r0.id}&folder=${fixture.folder}'`);
    await waitEdit(r0.id);
    let ui = await readLensUI();
    let st = await page.eval("okDevelop.state");
    assert.deepEqual(st.params.lens, {distortion: true, vignette: true, ca: true}, "stored defaults unchanged");
    assert.equal(ui.distortion.checked, true);
    assert.equal(ui.distortion.disabled, false);
    assert.equal(ui.distortion.noteHidden, true);
    assert.equal(ui.vignette.checked, false, "unsupported lens correction displays unchecked");
    assert.equal(ui.vignette.disabled, true, "unsupported lens correction is disabled");
    assert.equal(ui.vignette.disabledCls, true);
    assert.equal(ui.vignette.noteHidden, false);
    assert.equal(ui.vignette.noteText, "This file carries no vignetting data.");
    assert.equal(ui.ca.checked, true);
    assert.equal(ui.ca.disabled, false);

    // Toggle supported distortion OFF, then select a brush layer: supported controls remain disabled AND show stored toggles (false / true).
    await page.eval("document.querySelector('.lens-row .check[data-param=\"lens.distortion\"] input').click(); true");
    await page.waitFor("okDevelop.state.params.lens.distortion === false", {what: "distortion unchecked"});
    await page.click('[data-action="add-layer"]');
    await page.waitFor("okDevelop.state.selectedLayer === 0", {what: "brush layer selected"});
    ui = await readLensUI();
    assert.equal(ui.distortion.checked, false, "layer-locked supported toggle shows stored false");
    assert.equal(ui.distortion.disabled, true, "layer-locked supported toggle is disabled");
    assert.equal(ui.distortion.noteHidden, true);
    assert.equal(ui.ca.checked, true, "layer-locked supported toggle shows stored true");
    assert.equal(ui.ca.disabled, true, "layer-locked supported toggle is disabled");
    assert.equal(ui.ca.noteHidden, true);
    assert.equal(ui.vignette.checked, false, "unsupported toggle stays unchecked while layer-locked");
    assert.equal(ui.vignette.disabled, true);
    assert.equal(ui.vignette.noteHidden, false);

    // 2. Leica Original photo: all lens checkboxes unchecked + disabled with camera-applied note; switching treatments preserves stored lens prefs.
    await page.eval(`location.hash = '#develop?id=${r1.id}&folder=${fixture.folder}'`);
    await waitEdit(r1.id);
    await page.waitFor("!document.querySelector('.dev-sources')?.hidden", {what: "treatment buttons visible"});
    ui = await readLensUI();
    st = await page.eval("okDevelop.state");
    assert.equal(st.params.profile, "leica-original");
    assert.deepEqual(st.params.lens, {distortion: true, vignette: true, ca: true}, "Leica Original defaults keep lens contract");
    for (const k of ["distortion", "vignette", "ca"]) {
      assert.equal(ui[k].checked, false, `Leica Original ${k} displays unchecked`);
      assert.equal(ui[k].disabled, true, `Leica Original ${k} is disabled`);
      assert.equal(ui[k].noteHidden, false, `Leica Original ${k} shows camera note`);
      assert.equal(ui[k].noteText, "Already applied by the camera.");
    }

    // Switch to RAW colour -> supported toggles reflect stored true, unsupported vignette stays unchecked + disabled.
    const clickTreatment = (label) => page.eval(`(() => {
      const b = [...document.querySelectorAll('.dev-sources button')].find((n) => n.textContent.trim() === ${JSON.stringify(label)});
      if (!b || b.disabled) return false;
      b.click();
      return true;
    })()`);
    assert.equal(await clickTreatment("RAW colour"), true);
    await page.waitFor("okDevelop.state.params.profile === 'auto'", {what: "switched to RAW colour"});
    ui = await readLensUI();
    assert.equal(ui.distortion.checked, true);
    assert.equal(ui.distortion.disabled, false);
    assert.equal(ui.ca.checked, true);
    assert.equal(ui.ca.disabled, false);
    assert.equal(ui.vignette.checked, false);
    assert.equal(ui.vignette.disabled, true);
    assert.equal(ui.vignette.noteText, "This file carries no vignetting data.");

    // Uncheck distortion, switch back to Leica Original, then back to RAW colour: stored lens preferences must never mutate.
    await page.eval("document.querySelector('.lens-row .check[data-param=\"lens.distortion\"] input').click(); true");
    await page.waitFor("okDevelop.state.params.lens.distortion === false", {what: "r1 distortion set false"});
    assert.equal(await clickTreatment("Leica Original"), true);
    await page.waitFor("okDevelop.state.params.profile === 'leica-original'", {what: "back to Leica Original"});
    st = await page.eval("okDevelop.state");
    assert.deepEqual(st.params.lens, {distortion: false, vignette: true, ca: true}, "switching to Leica Original did not mutate stored lens prefs");
    ui = await readLensUI();
    for (const k of ["distortion", "vignette", "ca"]) {
      assert.equal(ui[k].checked, false);
      assert.equal(ui[k].disabled, true);
      assert.equal(ui[k].noteText, "Already applied by the camera.");
    }

    assert.equal(await clickTreatment("RAW colour"), true);
    await page.waitFor("okDevelop.state.params.profile === 'auto'", {what: "returned to RAW colour"});
    st = await page.eval("okDevelop.state");
    assert.deepEqual(st.params.lens, {distortion: false, vignette: true, ca: true}, "returning to RAW kept stored lens prefs");
    ui = await readLensUI();
    assert.equal(ui.distortion.checked, false, "stored distortion=false restored");
    assert.equal(ui.distortion.disabled, false);
    assert.equal(ui.ca.checked, true, "stored ca=true restored");
    assert.equal(ui.ca.disabled, false);
    assert.equal(ui.vignette.checked, false, "unsupported vignette still unchecked");
    assert.equal(ui.vignette.disabled, true);

    await page.eval("window.__restoreOpen?.(); true");
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const csp = await page.eval("window.__csp || []");
    assert.deepEqual([...page.problems, ...csp], []);
  });
} finally {
  server.close();
  await browser.close();
}

console.log(`develop-guards smoke: ${passed} passed, ${failures.length} failed`);
if (failures.length) process.exit(1);
