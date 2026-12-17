// tests/ui/journey.smoke.mjs - the whole user journey of WP-E2 against the real daemon, in one
// page, with the keyboard where PLAN 9 promises it (headless Chromium over CDP, lib/e2.mjs):
//
//   import a directory → grid → star, flag and label with undo → filter and save the filter →
//   Develop: sliders, WB picker, crop, history step back → copy and paste to another photo,
//   save and apply a preset → export a JPEG → the storage plan shows the promotion → apply →
//   back up → restore that backup.
//
// The daemon has three scratch roots; the source is written by tests/ui/seedlib.mjs -source
// (synthetic DNGs of the golden chart, one JPEG, one empty and one truncated DNG). Nothing comes
// from a real photo. With OKPHOTOS_SAMPLES set, a second daemon imports a few of the local
// sample RAW files and opens one in Develop; screenshots are never taken of those.
//
//   node tests/ui/journey.smoke.mjs --daemon build/okphotos-native [--shots DIR]
import {readdirSync, readFileSync, existsSync, mkdirSync, statSync, copyFileSync} from "node:fs";
import {join} from "node:path";
import {harness, assert, MOD} from "./lib/e2.mjs";

const h = await harness("journey");
const mod = (page, key, extra = []) => page.press(key, {mods: [MOD, ...extra]});
const done = new Set(); // checks that passed, for the ones that build on them
async function step(name, needs, fn) {
  const missing = needs.filter((n) => !done.has(n));
  const ok = await h.check(name, missing.length ? async () => { h.note(`(skipped: needs ${missing.join(", ")})`); return "skip"; } : fn);
  if (ok) done.add(name.split(":")[0]);
  return ok;
}

// JPEG size from the SOF marker.
function jpegSize(buf) {
  let i = 2;
  while (i < buf.length) {
    if (buf[i] !== 0xff) { i++; continue; }
    const m = buf[i + 1];
    if (m >= 0xc0 && m <= 0xcf && m !== 0xc4 && m !== 0xc8 && m !== 0xcc) return {h: buf.readUInt16BE(i + 5), w: buf.readUInt16BE(i + 7)};
    i += 2 + buf.readUInt16BE(i + 2);
  }
  return null;
}

// Expected failed requests on the daemon: thumbnails and previews of RAW files without an
// embedded JPEG while the daemon does not render them (503 unavailable; see the E2 report), and
// the 503 window of a restore.
const allowFailed = (f) => (/^\/img\/(thumb|preview)\//.test(f.url) && f.status === 503) || (f.status === 503 && f.restoring);

const LIB = `(() => {
  const L = () => globalThis.okphotosLibrary;
  window.__j = {
    L,
    cellAt(i) { const l = L(); if (!l.grid.cellFor(l.source.ids[i])) l.grid.scrollToIndex(i); return l.grid.cellFor(l.source.ids[i]); },
    clickAt(i, opts = {}) { const c = this.cellAt(i); c.querySelector('.lib-cell-img').dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true, ...opts})); return L().source.ids[i]; },
    indexOfName(re) { const l = L(); for (let i = 0; i < l.source.count; i++) { const a = l.source.get(l.source.ids[i]); if (a && new RegExp(re).test(a.name)) return i; } return -1; },
    marks(id) { const a = L().source.get(id); return a ? [a.rating, a.flag, a.label].join() : null; },
    cellMarks(id) { const c = L().grid.cellFor(id); if (!c) return null; const m = c.querySelector('.lib-marks'); return [m.dataset.rating, m.dataset.flag, c.querySelector('.lib-tier')?.dataset.state].join(); },
    async settle() { await L().markQueue(); await new Promise((r) => requestAnimationFrame(r)); },
    fb(sel) { if (!document.querySelector('.lib-filterbar') || document.querySelector('.lib-filterbar').hidden) document.querySelector('[data-act=filterbar], .lib-filter-toggle')?.click(); return document.querySelector(sel); },
  };
  return true;
})()`;

try {
  const d = await h.daemon({label: "journey", roots: true});
  await d.api("PUT", "/api/settings", {cache: {inbox_min_free_bytes: 1073741824}});
  const source = h.source("card", {files: 8, seed: 3});
  assert(source, "failed to create synthetic source with tests/ui/seedlib.mjs");
  const status0 = (await d.api("GET", "/api/status")).data;
  const caps = status0.core?.caps || [];
  h.note(`daemon core caps: ${caps.join(", ")}; source ${source}`);
  const page = await h.page(`${d.base}/?mock=0#import`, {ready: "!!document.querySelector('.imp[data-ready]') && !!globalThis.okphotosImport"});
  const imp = (expr) => page.q(`(() => { const I = globalThis.okphotosImport; return ${expr}; })()`);
  const focusCls = () => page.eval("(document.activeElement?.className || document.activeElement?.tagName || '').toString()");
  // Every request that fails while a restore swaps the catalog is expected.
  let restoring = false;
  page.onEvent((msg) => { if (msg.method === "Network.responseReceived" && restoring) page.failed.at(-1) && (page.failed.at(-1).restoring = true); });
  let folderId = null;
  let ids = {};

  await step("import: typed path → destination → scan → damaged report → import → Library grid, keyboard only", [], async () => {
    assert(/imp-dirlist/.test(await focusCls()), `focus at start: ${await focusCls()}`);
    await page.press("s");
    assert(/imp-path/.test(await focusCls()), "S focuses the path field");
    await page.type(source);
    await page.press("Enter");
    await page.waitFor(`globalThis.okphotosImport.src.chosen === ${JSON.stringify(source)} && /imp-dest/.test(document.activeElement?.className || '')`, {what: "source chosen, destination focused"});
    await mod(page, "a");
    await page.type("Journey/Day 1");
    await mod(page, "Enter");
    await page.waitFor("globalThis.okphotosImport.phase === 'review' && globalThis.okphotosImport.items.complete", {timeout: 30000, what: "scan result"});
    const c = await imp("I.scan.counts");
    assert(c.new === 9 && c.damaged === 2 && c.duplicate === 0, `counts ${JSON.stringify(c)}`);
    await h.shot(page, "journey-import-scan.png");
    await page.eval("document.activeElement?.blur?.(); true");
    await page.press("D", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog[open]') && /OKT_0009\\.DNG/.test(document.querySelector('dialog[open]').textContent) && /OKT_0010\\.DNG/.test(document.querySelector('dialog[open]').textContent)", {what: "damaged-file report with both files"});
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog[open]')");
    await mod(page, "Enter");
    await page.waitFor("globalThis.okphotosImport.phase === 'done' && globalThis.okphotosImport.importJob?.state === 'done'", {timeout: 60000, what: "import done"});
    const r = await imp("I.importJob.result");
    assert(r.imported === 10 && r.damaged.length === 2, `result ${JSON.stringify(r)}`);
    folderId = r.dest_folder_id;
    await h.shot(page, "journey-import-done.png");
    await page.press("g");
    await page.waitFor("location.hash.startsWith('#library') && !!globalThis.okphotosLibrary && !!document.querySelector('.lib[data-ready]')", {timeout: 20000, what: "Library"});
    await page.eval(LIB);
    await page.waitFor("window.__j.L().source.count >= 10 && document.querySelectorAll('.lib-cell').length >= 10", {timeout: 20000, what: "ten cells"});
    h.note(`imported ${r.imported} (damaged: ${r.damaged.map((x) => x.damaged).join(", ")}), folder ${folderId}`);
  });

  await step("marks: 3 stars shows the pick flag within one frame; flag, label and undo with keys; the daemon agrees", ["import"], async () => {
    await page.eval(LIB);
    const i = await page.eval("window.__j.indexOfName('OKT_0001')");
    assert(i >= 0, "OKT_0001 not in the grid");
    const id = await page.eval(`window.__j.clickAt(${i})`);
    ids.starred = id;
    const r = await page.q(`(async () => {
      const t0 = performance.now();
      window.dispatchEvent(new KeyboardEvent('keydown', {key: '3', code: 'Digit3', bubbles: true, cancelable: true}));
      const sync = window.__j.cellMarks(${id});
      const frame = await new Promise((res) => requestAnimationFrame(() => res(performance.now() - t0)));
      await window.__j.settle();
      return {sync, frame};
    })()`);
    assert(r.sync === "3,pick,promote", `painted in the key handler: ${r.sync}`);
    const server = (await d.api("GET", `/api/assets/${id}`)).data.asset;
    assert(server.rating === 3 && server.flag === "pick" && server.want_tier === "picked", `server ${JSON.stringify([server.rating, server.flag, server.want_tier])}`);
    h.note(`3 stars: flag and "promote pending" painted before the next frame (${r.frame.toFixed(1)} ms later)`);
    // Label with 6 (red), reject another photo with X, then undo the reject.
    await page.press("6");
    await page.eval("window.__j.settle()");
    const j = await page.eval("window.__j.indexOfName('OKT_0002')");
    const other = await page.eval(`window.__j.clickAt(${j})`);
    ids.other = other;
    await page.press("x");
    await page.waitFor(`window.__j.marks(${other}) === '0,reject,none'`, {what: "reject"});
    await page.eval("window.__j.settle()");
    await mod(page, "z");
    await page.waitFor(`window.__j.marks(${other}) === '0,none,none'`, {what: "undo"});
    await page.eval("window.__j.settle()");
    const a1 = (await d.api("GET", `/api/assets/${id}`)).data.asset;
    const a2 = (await d.api("GET", `/api/assets/${other}`)).data.asset;
    assert(a1.label === "red" && a2.flag === "none", `server: ${a1.label} ${a2.flag}`);
  });

  await step("filter: the bar (\\) narrows to the picked photo; saved as a filter; cleared again", ["marks"], async () => {
    await page.eval("document.activeElement?.blur?.(); true");
    const bar = await page.eval("!document.querySelector('.lib-filterbar') || document.querySelector('.lib-filterbar').hidden");
    if (bar) await page.press("\\");
    await page.waitFor("!!document.querySelector('.lib-filterbar:not([hidden]) .lib-fb-btn[data-kind=flag][data-value=pick]')", {what: "filter bar"});
    const t0 = Date.now();
    await page.eval("document.querySelector('.lib-fb-btn[data-kind=flag][data-value=pick]').click()");
    await page.waitFor("window.__j.L().source.count === 1 && document.querySelector('.lib-count')?.textContent.includes('1 of')", {what: "1 of N shown"});
    const ms = Date.now() - t0;
    await page.eval("document.querySelector('#lib-saved .panel-actions button').click()");
    await page.waitFor("!!document.querySelector('dialog[open] input')", {what: "save prompt"});
    await page.type("Journey picks");
    await page.press("Enter");
    await page.waitFor("[...document.querySelectorAll('[data-saved]')].some((r) => r.textContent.includes('Journey picks'))", {what: "saved filter listed"});
    const filters = (await d.api("GET", "/api/filters")).data.filters;
    assert(filters.some((f) => f.name === "Journey picks" && /flag=pick/.test(f.query)), `filters ${JSON.stringify(filters)}`);
    await page.eval("[...document.querySelectorAll('.lib-fb-head button')].find((b) => b.textContent === 'Clear').click()");
    await page.waitFor("window.__j.L().source.count >= 10", {what: "filter cleared"});
    h.note(`filter applied and painted in ${ms} ms (wall clock through CDP)`);
  });

  const st = () => page.eval("okDevelop.state");
  const idle = () => page.waitFor("(() => { const s = okDevelop.state; return s && s.mode === 'edit' && document.querySelector('.dev-canvas')?.dataset.seq && s.renderBusy === false; })()", {timeout: 30000, what: "renders idle"});
  const saved = () => page.waitFor("okDevelop.state?.saveState === 'saved'", {timeout: 15000, what: "edit saved"});
  const mouse = (type, x, y) => page.send("Input.dispatchMouseEvent", {type, x, y, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1});
  const rectOf = (sel) => page.eval(`(() => { const n = document.querySelector(${JSON.stringify(sel)}); if (!n) return null; const r = n.getBoundingClientRect(); return {x: r.x, y: r.y, w: r.width, h: r.height}; })()`);
  // Image point (0..1 of the developed image) to page coordinates on the canvas.
  const at = async (dx, dy) => {
    const s = await st();
    const c = await rectOf(".dev-canvas");
    const dpr = await page.eval("devicePixelRatio");
    return {x: c.x + (s.view.C.w / 2 + (dx - s.view.cx) * s.view.D.w * s.view.s) / dpr, y: c.y + (s.view.C.h / 2 + (dy - s.view.cy) * s.view.D.h * s.view.s) / dpr};
  };

  await step("develop: D opens the photo; a slider drag, the WB picker, a crop; Mod+Z steps back; the edit is stored", ["import"], async () => {
    await page.eval(`location.hash = '#library/grid?folder=${folderId}&sort=name:asc'`);
    await page.waitFor("!!document.querySelector('.lib[data-ready]') && globalThis.okphotosLibrary?.state.sort === 'name:asc' && globalThis.okphotosLibrary.source.count >= 10", {what: "grid by name"});
    await page.eval(LIB);
    await page.eval("document.activeElement?.blur?.(); true");
    const i = await page.eval("window.__j.indexOfName('OKT_0003')");
    ids.dev = await page.eval(`window.__j.clickAt(${i})`);
    await page.press("d");
    await page.waitFor(`okDevelop.state?.mode === 'edit' && okDevelop.state.id === ${ids.dev} && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1`, {timeout: 30000, what: "first frame"});
    await idle();
    await h.shot(page, "journey-develop.png");
    // A real drag on the exposure slider.
    const r = await page.eval("(() => { const n = document.querySelector('.dev-slider[data-param=exposure] input[type=range]'); n.scrollIntoView({block: 'center'}); const b = n.getBoundingClientRect(); return {x: b.x, y: b.y, w: b.width, h: b.height}; })()");
    const y = r.y + r.h / 2;
    await mouse("mousePressed", r.x + r.w / 2, y);
    for (let k = 1; k <= 8; k++) await mouse("mouseMoved", r.x + r.w / 2 + k * r.w / 40, y);
    await mouse("mouseReleased", r.x + r.w / 2 + r.w / 5, y);
    await page.waitFor("okDevelop.state.params.exposure > 0.5", {what: "exposure moved"});
    await idle();
    // The WB picker on the grey ramp (bottom half of the chart).
    await page.eval("document.activeElement?.blur?.(); true");
    await page.press("w");
    await page.waitFor("okDevelop.state.tool === 'wb'", {what: "picker on"});
    const p = await at(0.45, 0.8);
    await mouse("mousePressed", p.x, p.y);
    await mouse("mouseReleased", p.x, p.y);
    await page.waitFor("okDevelop.state.tool === null && okDevelop.state.params.wb?.mode === 'custom' || [...document.querySelectorAll('.toast')].some((t) => /Pick another point/.test(t.textContent))", {timeout: 15000, what: "picked (or refused with a reason)"});
    const wb = (await st()).params.wb;
    if ((await st()).tool) { await page.press("Escape"); h.note("the picker refused the grey ramp point (toast shown)"); }
    // Crop: R, drag the top-left handle, Enter.
    await idle();
    await page.press("r");
    await page.waitFor("okDevelop.state.tool === 'crop' && !document.querySelector('.crop-overlay').hidden", {what: "crop tool"});
    const hd = await rectOf(".crop-handle.h-1-1");
    await mouse("mousePressed", hd.x + hd.w / 2, hd.y + hd.h / 2);
    for (let k = 1; k <= 6; k++) await mouse("mouseMoved", hd.x + hd.w / 2 + k * 15, hd.y + hd.h / 2 + k * 10);
    await mouse("mouseReleased", hd.x + hd.w / 2 + 90, hd.y + hd.h / 2 + 60);
    await page.waitFor("okDevelop.state.draft?.crop?.w < 0.98", {what: "crop draft"});
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null && okDevelop.state.params.crop.w < 0.98", {what: "crop applied"});
    await saved();
    const labels = (await st()).history.labels;
    // History: Mod+Z takes the crop back.
    await mod(page, "z");
    await page.waitFor("okDevelop.state.params.crop.w === 1 || okDevelop.state.params.crop.w > 0.999", {what: "crop undone"});
    await saved();
    const e = (await d.api("GET", `/api/assets/${ids.dev}/edit`)).data;
    assert(e.params?.exposure > 0.5 && (!e.params.crop || e.params.crop.w > 0.999), `stored edit ${JSON.stringify(e.params)}`);
    h.note(`history: ${labels.join(" → ")}; WB ${wb?.mode}; stored rev ${e.rev}`);
  });

  await step("develop: copy settings (Mod+Shift+C), → next photo, paste (Mod+Shift+V); save a preset and apply it", ["develop"], async () => {
    await page.eval("document.activeElement?.blur?.(); true");
    await mod(page, "c", ["Shift"]);
    await page.waitFor("!!document.querySelector('dialog.copy-dialog[open]')", {what: "copy dialog"});
    await mod(page, "Enter");
    await page.waitFor("!!okDevelop.state.clipboard", {what: "clipboard"});
    const exposure = (await st()).params.exposure;
    await page.press("ArrowRight");
    await page.waitFor(`okDevelop.state.id !== ${ids.dev} && okDevelop.state.mode === 'edit'`, {timeout: 20000, what: "next photo"});
    ids.pasted = (await st()).id;
    await idle();
    await mod(page, "v", ["Shift"]);
    await page.waitFor(`Math.abs(okDevelop.state.params.exposure - ${exposure}) < 1e-6`, {what: "pasted"});
    await saved();
    const e = (await d.api("GET", `/api/assets/${ids.pasted}/edit`)).data;
    assert(Math.abs(e.params.exposure - exposure) < 1e-6, `pasted edit ${JSON.stringify(e.params)}`);
    // Preset from this look, then apply it on the first photo after a reset.
    await mod(page, "n", ["Shift"]);
    await page.waitFor("!!document.querySelector('dialog.preset-dialog[open] input[type=text]')", {what: "preset dialog"});
    await page.type("Journey look");
    await page.press("Enter");
    await page.waitFor("[...document.querySelectorAll('.preset-list .dev-item')].some((b) => b.textContent.includes('Journey look'))", {what: "preset listed"});
    await page.press("ArrowLeft");
    await page.waitFor(`okDevelop.state.id === ${ids.dev}`, {what: "back"});
    await idle();
    await page.eval("okDevelop.instance.setParam('exposure', -1)");
    await page.eval("[...document.querySelectorAll('.preset-list .dev-item')].find((b) => b.textContent.includes('Journey look')).click()");
    await page.waitFor(`Math.abs(okDevelop.state.params.exposure - ${exposure}) < 1e-6 && okDevelop.state.history.labels.at(-1) === 'Preset: Journey look'`, {what: "preset applied"});
    await saved();
  });

  const exportDir = join(h.scratch, "export");
  await step("export: Mod+Shift+E in Develop writes a JPEG of the long edge asked for (per the capability report)", ["develop"], async () => {
    if (!caps.includes("jpeg")) { h.note("(the core reports no JPEG encoder: not verified)"); return "skip"; }
    mkdirSync(exportDir, {recursive: true});
    await page.eval("document.activeElement?.blur?.(); true");
    await mod(page, "E", ["Shift"]);
    await page.waitFor("!!document.querySelector('dialog.exp-dialog[open]') && document.querySelector('dialog.exp-dialog[open]').dataset.phase === 'form'", {what: "export dialog"});
    await page.eval(`(() => { const set = (sel, v) => { const n = document.querySelector('dialog.exp-dialog[open] ' + sel); n.value = v; n.dispatchEvent(new Event('input', {bubbles: true})); n.dispatchEvent(new Event('change', {bubbles: true})); };
      set('.exp-dest', ${JSON.stringify(exportDir)}); set('.exp-field[data-field=format] select', 'jpeg'); set('.exp-quality', '80'); set('.exp-field[data-field=size] select', 'long_edge'); set('.exp-long-edge', '640'); return true; })()`);
    await h.shot(page, "journey-export-form.png");
    await mod(page, "Enter");
    await page.waitFor("document.querySelector('dialog.exp-dialog[open]')?.dataset.phase === 'result'", {timeout: 60000, what: "export result"});
    const files = readdirSync(exportDir).filter((f) => /\.jpe?g$/i.test(f));
    assert(files.length === 1, `files ${files}`);
    const size = jpegSize(readFileSync(join(exportDir, files[0])));
    assert(size && Math.max(size.w, size.h) === 640, `${files[0]}: ${JSON.stringify(size)}`);
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog[open]')");
    h.note(`${files[0]} ${size.w}×${size.h}`);
  });

  await step("storage: the plan shows the promotion of the starred photo; A applies it; the file is on the picked root", ["marks"], async () => {
    await page.eval("location.hash = '#storage'");
    await page.waitFor("!!document.querySelector('.st-page[data-ready]') && Number(document.querySelector('.st-group[data-kind=promote]')?.dataset.count ?? document.querySelector('.st-group[data-kind=promote] .st-group-count')?.textContent) >= 1", {timeout: 20000, what: "a promote group with the photo"});
    await h.shot(page, "journey-storage-plan.png");
    await page.eval("document.activeElement?.blur?.(); true");
    await page.press("a");
    await page.waitFor("!!document.querySelector('dialog[open]')", {what: "apply confirmation"});
    await mod(page, "Enter");
    await page.waitFor("document.querySelector('.st-apply-card')?.dataset.state === 'done'", {timeout: 60000, what: "apply done"});
    const result = JSON.parse(await page.eval("document.querySelector('.st-batch-counts').dataset.result || '{}'"));
    const a = (await d.api("GET", `/api/assets/${ids.starred}`)).data.asset;
    assert(a.tier === "picked" && result.failed === 0, `asset tier ${a.tier}, result ${JSON.stringify(result)}`);
    const name = a.name;
    const found = (function walk(dir) { for (const e of readdirSync(dir, {withFileTypes: true})) { if (e.name.startsWith(".")) continue; const p = join(dir, e.name); if (e.isDirectory()) { const r = walk(p); if (r) return r; } else if (e.name === name) return p; } return null; })(d.roots.picked);
    assert(found && statSync(found).size > 0, `${name} not on the picked root`);
    await page.waitFor("Number(document.querySelector('.status-chip[data-pending]')?.dataset.pending) === 0 || /0 pending/.test(document.querySelector('.status-area').textContent)", {timeout: 15000, what: "status shows nothing pending"});
    h.note(`result ${JSON.stringify(result)}; ${found.slice(d.roots.picked.length)}`);
  });

  let snapshot = null;
  await step("backup: B writes a snapshot to the backup root", ["import"], async () => {
    await page.eval("location.hash = '#backup'");
    await page.waitFor("!!document.querySelector('.st-page[data-ready]')", {what: "backup"});
    await page.eval("document.activeElement?.blur?.(); true");
    await page.press("b");
    await page.waitFor("document.querySelector('.st-run-result')?.dataset.outcome === 'done'", {timeout: 60000, what: "backup done"});
    snapshot = (await page.eval("document.querySelector('.st-run-result').textContent")).match(/okphotos-\d{8}T\d{6}Z\.db\.gz/)?.[0];
    assert(snapshot, "no snapshot name in the result");
    const files = readdirSync(join(d.roots.backup), {recursive: true}).map(String);
    assert(files.some((f) => f.endsWith(snapshot)), `${snapshot} not under the backup root: ${files.join(", ")}`);
    await h.shot(page, "journey-backup.png");
  });

  await step("restore: a label set after the backup is gone after restoring it (typed confirmation)", ["backup"], async () => {
    await d.api("POST", "/api/assets/marks", {ids: [ids.other], label: "blue"});
    await page.eval("document.activeElement?.blur?.(); true");
    await page.press("R", {mods: ["Shift"]});
    await page.waitFor("location.hash === '#backup/restore' && document.querySelector('.st-restore-card')?.dataset.step === 'source'", {what: "restore tab"});
    await page.eval("document.querySelector('.st-restore-list').click()");
    await page.waitFor(`document.querySelector('.st-restore-card').dataset.step === 'snapshot' && !!document.querySelector('.st-pick-snap label[data-name=${JSON.stringify(snapshot)}]')`, {timeout: 15000, what: "snapshot listed"});
    await page.eval(`document.querySelector('.st-pick-snap label[data-name=${JSON.stringify(snapshot)}] input').click()`);
    await page.eval("document.querySelector('.st-restore-next').click()");
    await page.waitFor("document.querySelector('.st-restore-card').dataset.step === 'review'", {what: "review"});
    await page.eval("document.querySelector('.st-restore-go').click()");
    await page.waitFor("!!document.querySelector('dialog[open] .st-typed')", {what: "typed confirmation"});
    await page.type("REPLACE");
    restoring = true;
    await page.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await page.waitFor("['result', 'done'].includes(document.querySelector('.st-restore-card').dataset.step) || !!document.querySelector('.st-restore-card [data-outcome]')", {timeout: 60000, what: "restore result"});
    await h.shot(page, "journey-restore.png");
    const end = Date.now() + 20000;
    let label = null;
    while (Date.now() < end) {
      const r = await d.api("GET", `/api/assets/${ids.other}`);
      if (r.status === 200) { label = r.data.asset.label; if (label === "none") break; }
      await new Promise((res) => setTimeout(res, 200));
    }
    restoring = false;
    assert(label === "none", `label after restore: ${label}`);
    await page.eval("location.hash = '#library/grid?sort=name:asc'");
    await page.waitFor("!!document.querySelector('.lib[data-ready]') && globalThis.okphotosLibrary?.source.count >= 10", {timeout: 20000, what: "Library after the restore"});
  });

  await h.clean(page, "journey", {allow: allowFailed});
  await page.close();

  // ---- real sample files (optional) ------------------------------------------------------------
  const samples = process.env.OKPHOTOS_SAMPLES;
  await h.check("real samples: import a few local sample RAW files and develop one (OKPHOTOS_SAMPLES)", async () => {
    if (!samples || !existsSync(join(samples, "probe"))) { h.note("(OKPHOTOS_SAMPLES not set or has no probe/: skipped)"); return "skip"; }
    // A source of links to three intact probe files (the probe set has one truncated file).
    const src = join(h.scratch, "samples-src");
    mkdirSync(src, {recursive: true});
    // probe/ holds one directory per camera; take the first intact RAW of up to three of them.
    const raws = [];
    for (const d of readdirSync(join(samples, "probe")).sort()) {
      const dir = join(samples, "probe", d);
      if (!statSync(dir).isDirectory()) continue;
      const f = readdirSync(dir).sort().map((n) => join(dir, n)).find((p) => /\.(dng|arw)$/i.test(p) && statSync(p).size > 10e6);
      if (f && raws.length < 3) raws.push(f);
    }
    if (!raws.length) { h.note("(no RAW files under OKPHOTOS_SAMPLES/probe: skipped)"); return "skip"; }
    // Copies: the scanner does not follow symbolic links.
    raws.forEach((p, k) => copyFileSync(p, join(src, `S${k + 1}${p.slice(p.lastIndexOf("."))}`)));
    const s = await h.daemon({label: "samples", roots: true});
    await s.api("PUT", "/api/settings", {cache: {inbox_min_free_bytes: 1073741824}});
    const sp = await h.page(`${s.base}/?mock=0#import`, {ready: "!!document.querySelector('.imp[data-ready]')"});
    await sp.press("s");
    await sp.type(src);
    await sp.press("Enter");
    await sp.waitFor("/imp-dest/.test(document.activeElement?.className || '')", {what: "destination"});
    await sp.type("Samples");
    await mod(sp, "Enter");
    await sp.waitFor("globalThis.okphotosImport.phase === 'review' && globalThis.okphotosImport.items.complete", {timeout: 60000});
    const found = await sp.q("globalThis.okphotosImport.scan.counts.new");
    assert(found === raws.length, `the scan finds the ${raws.length} sample files (found ${found})`);
    await mod(sp, "Enter");
    try {
      await sp.waitFor("globalThis.okphotosImport.phase === 'done'", {timeout: 300000, what: "import of the samples"});
    } catch (err) {
      const st = await sp.q("({phase: okphotosImport.phase, job: okphotosImport.importJob, text: document.querySelector('.imp')?.innerText.slice(0, 400)})").catch(() => null);
      throw new Error(`${err.message}\n${JSON.stringify(st).slice(0, 1500)}`);
    }
    const r = await sp.q("globalThis.okphotosImport.importJob.result");
    await sp.press("g");
    await sp.waitFor("!!document.querySelector('.lib[data-ready]') && document.querySelectorAll('.lib-cell.loaded').length >= 1", {timeout: 60000, what: "a sample thumbnail"});
    await sp.eval(LIB);
    await sp.eval("window.__j.clickAt(0)");
    await sp.press("d");
    await sp.waitFor("okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", {timeout: 120000, what: "a frame of a real RAW"});
    const t = await sp.eval("okDevelop.timings.slice(-1)[0] || null");
    h.note(`${r.imported} sample files imported; Develop painted a frame${t ? ` (${JSON.stringify(t).slice(0, 120)})` : ""}`);
    const p = await sp.problemList();
    assert(!p.length, p.join("\n"));
    await sp.close();
  });
} catch (err) {
  h.fail(err);
}
await h.finish();
