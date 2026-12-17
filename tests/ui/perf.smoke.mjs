// tests/ui/perf.smoke.mjs - the performance promises of track D (PLAN 11), measured in the
// browser against the real daemon, best of N as docs/GATES.md does (this machine is shared):
//
//   1. a 100,000-photo grid scrolls smoothly: frame times while scrolling (smooth, fling, jumps),
//      long tasks, cells in the DOM;
//   2. starring shows the pick flag within one frame: painted in the key handler, before the next
//      frame;
//   3. a filter change repaints the grid in under 100 ms (end to end: click → request → frame);
//   4. a Develop slider drag stays within 33 ms on the UI side; the daemon's render time (the C
//      core, being vectorised by WP-A6) is reported separately and does not fail the pass;
//   5. nothing leaks across 50 module switches: DOM nodes, JS event listeners, live object URLs
//      and open event streams after a garbage collection.
//
//   node tests/ui/perf.smoke.mjs --daemon build/okphotos-native [--assets 100000] [--runs 3]
//
// The seeded catalog (tests/ui/seedlib) has no originals for the 100,000 photos, so their
// thumbnails answer 503 and the grid shows placeholders: the scroll numbers do not include
// decoding thumbnails (the mock pass of library.smoke.mjs does). Develop uses a small seeded
// library whose RAW assets have synthetic DNG originals.
import {loadavg} from "node:os";
import {harness, assert, MOD, FRAMES} from "./lib/e2.mjs";

const h = await harness("perf");
const ASSETS = Number(h.args.assets || 100000);
const RUNS = Number(h.args.runs || 3);
const f1 = (v) => (Number.isFinite(v) ? v.toFixed(1) : "–");
const pct = (list, p) => { const s = [...list].sort((a, b) => a - b); return s[Math.min(s.length - 1, Math.floor((p / 100) * s.length))]; };
const best = (list, key) => list.reduce((a, b) => (b[key] < a[key] ? b : a));
// docs/GATES.md "Confirmation": a budget still over after the best of RUNS is measured up to 5
// more times (the load average logged) before it counts; one run within budget ends it.
const CONFIRM = 5;
async function confirm(runs, key, budget, label, measure) {
  for (let k = 0; k < CONFIRM && best(runs, key)[key] >= budget; k++) {
    h.note(`${label}: best ${f1(best(runs, key)[key])} ms ≥ ${budget} ms (load ${loadavg()[0].toFixed(1)}): confirming`);
    runs.push(await measure());
  }
  return best(runs, key);
}
const report = {};

// Counts object URLs and event streams the page creates and closes (installed before any script).
const COUNTERS = `(() => {
  const live = new Set();
  const c = URL.createObjectURL.bind(URL), r = URL.revokeObjectURL.bind(URL);
  URL.createObjectURL = (o) => { const u = c(o); live.add(u); return u; };
  URL.revokeObjectURL = (u) => { live.delete(u); return r(u); };
  const ES = window.EventSource;
  const streams = new Set();
  window.EventSource = class extends ES { constructor(...a) { super(...a); streams.add(this); } };
  let inflight = 0;
  const f = window.fetch.bind(window);
  window.fetch = (...a) => { inflight++; const p = f(...a); p.then(() => {}, () => {}).finally(() => { setTimeout(() => inflight--, 0); }); return p; };
  window.__count = {urls: () => live.size, streams: () => [...streams].filter((s) => s.readyState !== 2).length, inflight: () => inflight};
})()`;

try {
  const d = await h.daemon({label: "big", seed: {assets: ASSETS}});
  h.note(`seeded ${ASSETS.toLocaleString("en")} photos; runs ${RUNS}`);
  // Thumbnails of seeded photos without originals; the plan of a library without roots (503).
  const allow = (f) => /^\/img\//.test(f.url) || (f.status === 503 && /^\/api\/storage\/plan/.test(f.url));
  const page = await h.page(null, {width: 1280, height: 800});
  await page.send("Page.addScriptToEvaluateOnNewDocument", {source: COUNTERS});
  await page.goto(`${d.base}/?mock=0#library/grid?sort=captured_at:asc`);
  await page.waitFor("!!document.querySelector('.lib[data-ready]') && globalThis.okphotosLibrary?.source.count > 0", {timeout: 60000, what: "Library on the daemon"});
  await page.eval(FRAMES);
  const L = "globalThis.okphotosLibrary";

  await h.check(`a ${ASSETS.toLocaleString("en")}-photo grid scrolls smoothly (best of ${RUNS})`, async () => {
    const total = await page.eval(`${L}.source.count`);
    assert(total > ASSETS * 0.75, `only ${total} photos shown (stacks collapsed)`);
    const kinds = {
      smooth: "(i) => { g.scrollTop += 40; }",
      fling: "(i) => { g.scrollTop += 2400; }",
      jumps: "(i) => { g.scrollTop = ((i * 7919) % 97) / 97 * (g.scrollHeight - g.clientHeight); }",
    };
    const out = {};
    for (const [k, step] of Object.entries(kinds)) {
      const measure = async () => {
        await page.eval("document.querySelector('.lib-grid').scrollTop = 0; true");
        return page.eval(`(async () => { const g = document.querySelector('.lib-grid'); let cells = 0; const s = ${step}; const m = await window.__frames.measure(${k === "smooth" ? 240 : 90}, (i) => { s(i); cells = Math.max(cells, g.querySelectorAll('.lib-cell').length); }); return {...m, cells}; })()`);
      };
      const runs = [];
      for (let r = 0; r < RUNS; r++) runs.push(await measure());
      out[k] = await confirm(runs, "p95", 34.0001, `scroll ${k}`, measure);
      h.note(`${k}: ${out[k].frames} frames, median ${f1(out[k].median)} ms, p95 ${f1(out[k].p95)} ms, max ${f1(out[k].max)} ms, long tasks ${out[k].long}, cells in the DOM ≤ ${out[k].cells}`);
    }
    report.scroll = out;
    for (const [k, m] of Object.entries(out)) {
      assert(m.p95 <= 34, `${k}: p95 frame ${f1(m.p95)} ms (budget: two frames, 34 ms)`);
      assert(m.cells <= 200, `${k}: ${m.cells} cells in the DOM`);
    }
  });

  await h.check("starring shows the pick flag in the key handler, before the next frame (daemon)", async () => {
    await page.eval("document.querySelector('.lib-grid').scrollTop = 0; true");
    const plainInView = `(() => { const L = ${L}; for (let k = 0; k < 300; k++) { const a = L.source.get(L.source.ids[k]); if (a && a.flag === 'none' && a.rating === 0 && !a.damaged && !a.stack && L.grid.cellFor(a.id)) return true; } return false; })()`;
    const runs = [];
    for (let r = 0; r < RUNS; r++) {
      await page.waitFor(plainInView, {timeout: 15000, what: "an unflagged photo painted in view"});
      runs.push(await page.q(`(async () => {
        const L = ${L};
        let k = 0, id = null;
        for (; k < 300; k++) { const a = L.source.get(L.source.ids[k]); if (a && a.flag === 'none' && a.rating === 0 && !a.damaged && !a.stack && L.grid.cellFor(a.id)) { id = a.id; break; } }
        if (id == null) return null;
        L.grid.cellFor(id).querySelector('.lib-cell-img').dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true}));
        const cell = L.grid.cellFor(id);
        const t0 = performance.now();
        window.dispatchEvent(new KeyboardEvent('keydown', {key: '2', code: 'Digit2', bubbles: true, cancelable: true}));
        const handler = performance.now() - t0;
        const flag = cell.querySelector('.lib-marks').dataset.flag;
        const visible = getComputedStyle(cell.querySelector('.lib-flag')).visibility;
        const frame = await new Promise((res) => requestAnimationFrame(() => res(performance.now() - t0)));
        await L.markQueue();
        return {id, handler, frame, flag, visible};
      })()`));
    }
    const ok = runs.filter(Boolean);
    assert(ok.length === RUNS, "no unflagged photo in view");
    for (const r of ok) assert(r.flag === "pick" && r.visible === "visible", `not painted in the handler: ${JSON.stringify(r)}`);
    for (const r of ok) {
      const a = (await d.api("GET", `/api/assets/${r.id}`)).data.asset;
      assert(a.flag === "pick" && a.rating === 2, `daemon: ${a.flag} ${a.rating}`);
    }
    const b = best(ok, "handler");
    report.star = b;
    h.note(`painted ${f1(b.handler)} ms after the key event (in the handler); next frame ${f1(b.frame)} ms later`);
  });

  await h.check(`a filter change repaints the grid in under 100 ms (end to end, best of ${RUNS})`, async () => {
    await page.eval("document.activeElement?.blur?.(); true");
    if (await page.eval("!document.querySelector('.lib-filterbar') || document.querySelector('.lib-filterbar').hidden")) await page.press("\\");
    await page.waitFor("!!document.querySelector('.lib-filterbar:not([hidden]) .lib-fb-btn[data-kind=flag][data-value=pick]')", {what: "filter bar"});
    const time = (action) => page.q(`(async () => {
      const m = ${L}.metrics.filter;
      const n = m.length;
      const t0 = performance.now();
      ${action};
      const end = t0 + 10000;
      while (m.length === n && performance.now() < end) await new Promise((r) => requestAnimationFrame(r));
      if (m.length === n) throw new Error('no repaint after ' + ${JSON.stringify(action)} + ' at ' + location.hash + ' ' + JSON.stringify(${L}.metrics.lastRepaint));
      await new Promise((r) => requestAnimationFrame(r));
      return {endToEnd: performance.now() - t0, module: m.at(-1).ms, matched: m.at(-1).matched};
    })()`);
    const click = (sel) => `document.querySelector(${JSON.stringify(sel)}).click()`;
    const changes = [
      ["flag = picked", click(".lib-fb-btn[data-kind=flag][data-value=pick]"), click(".lib-fb-btn[data-kind=flag][data-value=pick]")],
      ["stars ≥ 3", click(".lib-fb-btn[data-kind=rating][data-value='3']"), click(".lib-fb-btn[data-kind=rating][data-value='3']")],
      ["label red", click(".lib-fb-btn[data-kind=label][data-value=red]"), click(".lib-fb-btn[data-kind=label][data-value=red]")],
      ["kind JPEG", click(".lib-fb-btn[data-kind=kind][data-value=jpeg]"), click(".lib-fb-btn[data-kind=kind][data-value=jpeg]")],
      ["tier picked", click(".lib-fb-btn[data-kind=tier][data-value=picked]"), click(".lib-fb-btn[data-kind=tier][data-value=picked]")],
    ];
    const rows = [];
    for (const [label, on, off] of changes) {
      const measure = async () => { const r = {...(await time(on)), label}; await time(off); return r; };
      const runs = [];
      for (let r = 0; r < RUNS; r++) runs.push(await measure());
      const b = await confirm(runs, "endToEnd", 100, label, measure);
      rows.push(b);
      h.note(`${label.padEnd(14)} ${f1(b.endToEnd)} ms end to end (module ${f1(b.module)} ms), ${b.matched.toLocaleString("en")} shown`);
    }
    report.filter = rows;
    const worst = Math.max(...rows.map((r) => r.endToEnd));
    h.note(`filter repaint: median ${f1(pct(rows.map((r) => r.endToEnd), 50))} ms, worst ${f1(worst)} ms`);
    for (const r of rows) assert(r.endToEnd < 100, `${r.label}: ${f1(r.endToEnd)} ms`);
  });

  await h.check("nothing leaks across 50 module switches (DOM nodes, listeners, object URLs, event streams)", async () => {
    const modules = ["library", "develop", "import", "storage", "backup", "settings"];
    // Read once the page has settled: no request in flight (the Library fills panels and facets
    // from a timer after it reports ready) and the same node and listener counts on three reads in a row. Once,
    // at load 24, a baseline taken earlier counted 2,234 nodes against 3,323 after 50 switches,
    // with the same attached DOM: the counter includes nodes created for content still arriving.
    const counters = async () => {
      await page.send("HeapProfiler.enable", {});
      let last = null, same = 0, c = null;
      for (let k = 0; k < 40 && same < 2; k++) {
        await page.waitFor("window.__count.inflight() === 0", {timeout: 30000, what: "no request in flight"});
        await page.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(() => r(true))))");
        // Several collections: one leaves detached nodes the next one frees (the counter counts them).
        for (let g = 0; g < 4; g++) await page.send("HeapProfiler.collectGarbage", {});
        c = await page.send("Memory.getDOMCounters", {});
        if (process.env.E2_DEBUG_NODES) h.note(`read ${k}: ${c.nodes}/${c.jsEventListeners}, attached ${await page.eval("document.getElementsByTagName('*').length")}`);
        const key = `${c.nodes}/${c.jsEventListeners}`;
        same = key === last ? same + 1 : 0;
        last = key;
      }
      return {nodes: c.nodes, listeners: c.jsEventListeners, documents: c.documents, urls: await page.eval("window.__count.urls()"), streams: await page.eval("window.__count.streams()")};
    };
    const visit = async (m) => {
      await page.press(String(modules.indexOf(m) + 1), {mods: [MOD, "Alt"]});
      await page.waitFor(`location.hash.split('/')[0].split('?')[0] === '#${m}' && !!document.querySelector('section.module[data-module=${m}]') && !document.querySelector('section.module .module-loading') && (${m === "library" ? "!!document.querySelector('.lib[data-ready]')" : "true"})`, {timeout: 20000, what: `module ${m}`});
    };
    // One round to load every module, then a baseline, then 50 switches.
    for (const m of modules) await visit(m);
    await visit("library");
    // Counted at the Library after 0, 25 and 50 switches. The last is compared with the larger
    // of the first two: a Library still loading a panel at one count cannot fail it, while a
    // leak grows each count and shows over the last 25 switches.
    const before = await counters();
    const switches = async (n) => { for (let i = 0; i < n; i++) await visit(modules[(i + 1) % modules.length]); await visit("library"); };
    await switches(25);
    const mid = await counters();
    await switches(25);
    const after = await counters();
    report.leaks = {before, mid, after};
    h.note(`before ${JSON.stringify(before)}; after 25 switches ${JSON.stringify(mid)}; after 50 ${JSON.stringify(after)}`);
    const base = (k) => Math.max(before[k], mid[k]);
    assert(after.streams === 1, `${after.streams} event streams open`);
    assert(after.nodes <= base("nodes") * 1.1 + 200, `DOM nodes grew ${before.nodes} → ${mid.nodes} → ${after.nodes}`);
    assert(after.listeners <= base("listeners") * 1.1 + 50, `listeners grew ${before.listeners} → ${mid.listeners} → ${after.listeners}`);
    assert(after.urls <= base("urls") + 20, `live object URLs grew ${before.urls} → ${mid.urls} → ${after.urls}`);
  });
  await h.clean(page, "perf Library", {allow});
  await page.close();

  // ---- Develop -----------------------------------------------------------------------------------
  await h.check(`Develop slider drag: UI side within 33 ms (p95, best of ${RUNS}); the daemon's render reported apart`, async () => {
    const small = await h.daemon({label: "dev", seed: {assets: 30, originals: true}});
    const dp = await h.page(`${small.base}/?mock=0#library/grid?sort=name:asc`, {width: 1280, height: 800, ready: "!!document.querySelector('.lib[data-ready]') && globalThis.okphotosLibrary?.source.count > 0"});
    const id = await dp.eval("(() => { const L = okphotosLibrary; for (let k = 0; k < L.source.count; k++) { const a = L.source.get(L.source.ids[k]); if (a && a.develop?.ok && a.kind === 'raw') return a.id; } return null; })()");
    assert(id != null, "no developable photo");
    await dp.eval(`location.hash = '#develop?id=${id}'`);
    const idle = () => dp.waitFor("(() => { const s = okDevelop.state; return s && s.mode === 'edit' && document.querySelector('.dev-canvas')?.dataset.seq && s.renderBusy === false; })()", {timeout: 60000, what: "renders idle"});
    await dp.waitFor("okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", {timeout: 60000, what: "first frame"});
    await idle();
    const mouse = (type, x, y) => dp.send("Input.dispatchMouseEvent", {type, x, y, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1});
    const runs = [];
    for (let r = 0; r < RUNS; r++) {
      await idle();
      const rect = await dp.eval("(() => { const n = document.querySelector('.dev-slider[data-param=exposure] input[type=range]'); n.scrollIntoView({block: 'center'}); const b = n.getBoundingClientRect(); return {x: b.x, y: b.y, w: b.width, h: b.height}; })()");
      const y = rect.y + rect.h / 2;
      const x0 = rect.x + rect.w / 2;
      const t0 = await dp.eval("performance.now()");
      await mouse("mousePressed", x0, y);
      const steps = 60;
      for (let i = 1; i <= steps; i++) {
        await mouse("mouseMoved", x0 + rect.w * 0.4 * Math.sin((i / steps) * Math.PI * 1.5), y);
        await dp.eval("new Promise((r) => requestAnimationFrame(() => r(true)))");
      }
      await mouse("mouseReleased", x0 + rect.w * 0.4 * Math.sin(Math.PI * 1.5), y);
      await idle();
      const t = await dp.eval(`okDevelop.timings.filter((x) => x.t0 >= ${t0} - 1)`);
      const drag = t.filter((x) => x.interactive);
      const fin = t.filter((x) => !x.interactive);
      if (drag.length < 3) { runs.push(null); continue; }
      const client = drag.map((x) => x.client);
      const server = drag.map((x) => x.server);
      runs.push({painted: drag.length, client95: pct(client, 95), client50: pct(client, 50), server50: pct(server, 50), server95: pct(server, 95),
        final: fin.at(-1) ? {client: fin.at(-1).client, server: fin.at(-1).server, w: fin.at(-1).w, h: fin.at(-1).h} : null, size: `${drag[0].w}×${drag[0].h}`});
    }
    const ok = runs.filter(Boolean);
    assert(ok.length, "no drag painted frames");
    const b = best(ok, "client95");
    report.develop = b;
    h.note(`drag frames ${b.size}: ${b.painted} painted; UI side p50 ${f1(b.client50)} ms, p95 ${f1(b.client95)} ms`);
    h.note(`daemon render (core, not budgeted here): p50 ${f1(b.server50)} ms, p95 ${f1(b.server95)} ms${b.final ? `; release frame ${b.final.w}×${b.final.h}: UI ${f1(b.final.client)} ms, render ${f1(b.final.server)} ms` : ""}`);
    assert(b.client95 <= 33, `UI side p95 ${f1(b.client95)} ms exceeds 33 ms`);
    await h.clean(dp, "perf Develop", {allow});
    await dp.close();
  });
} catch (err) {
  h.fail(err);
}
console.log(`perf report: ${JSON.stringify(report)}`);
await h.finish();
