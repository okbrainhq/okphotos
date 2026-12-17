// tests/ui/library.smoke.mjs - browser pass over the Library module (WP-D2), headless Chromium
// through the DevTools protocol (tests/ui/lib/cdp.mjs), against the in-browser mock (?mock=1) with
// its 100,000-asset catalog, plus a mount check against the daemon (?mock=0).
//
//   node tests/ui/library.smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR]
//
// Measures and prints: grid scrolling (frame times, long tasks, cells in the DOM), the time from
// a key press to the pick flag on the cell, and filter-change repaint times. Fails on a missed
// budget, on any JavaScript exception, console.error or CSP violation.
import {spawn} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir, loadavg} from "node:os";
import {join, resolve} from "node:path";
import {launch, findChromium} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const chrome = args.chrome || findChromium();
const shots = args.shots ? resolve(args.shots) : null;
if (!chrome) {
  console.log("library smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
if (shots) mkdirSync(shots, {recursive: true});

const BUDGET = {filterMs: 100, longFrameMs: 50};
const freePort = () => new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });
const failures = [];
const report = [];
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
const assert = (cond, msg) => { if (!cond) throw new Error(msg); };
const note = (s) => { report.push(s); console.log(`       ${s}`); };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-lib-"));
const port = await freePort();
const daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
let daemonLog = "";
daemon.stdout.on("data", (d) => { daemonLog += d; });
daemon.stderr.on("data", (d) => { daemonLog += d; });
const base = `http://127.0.0.1:${port}`;
let browser = null;
const MOD = process.platform === "darwin" ? "Meta" : "Control";

// In-page helpers, installed after each load.
const HELPERS = `(() => {
  const L = () => globalThis.okphotosLibrary;
  window.__lib = {
    L,
    ready: () => !!L() && !!document.querySelector('.lib')?.dataset.ready,
    view: () => L().state.view,
    active: () => L().selection.active,
    activeIndex: () => L().source.indexOf(L().selection.active),
    asset: (id) => L().source.get(id),
    cell: (id) => L().grid.cellFor(id),
    cellAt: (i) => L().grid.cellFor(L().source.ids[i]),
    click(node, opts = {}) { node.dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true, ...opts})); },
    clickIndex(i, opts = {}) { if (!this.cellAt(i)) L().grid.scrollToIndex(i); const c = this.cellAt(i); if (!c) throw new Error('no cell at ' + i); this.click(c.querySelector('.lib-cell-img'), opts); return L().source.ids[i]; },
    key(key, code, opts = {}) { window.dispatchEvent(new KeyboardEvent('keydown', {key, code, bubbles: true, cancelable: true, ...opts})); },
    async settle() { await L().markQueue(); await new Promise((r) => requestAnimationFrame(r)); },
    async server(id) { return (await (await okphotosMock.fetch('/api/assets/' + id)).json()).asset; },
    async marks(body) { return (await okphotosMock.fetch('/api/assets/marks', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify(body)})).json(); },
    // A photo in view to mark: working tier, unflagged, unstarred, nothing pending, not stacked.
    plainIndex(from = 0) {
      const ids = L().source.ids;
      for (let i = from; i < Math.min(ids.length, from + 400); i++) {
        const a = L().source.get(ids[i]);
        if (a && a.tier === 'working' && a.flag === 'none' && a.rating === 0 && !a.pending && !a.stack && !a.damaged && a.label === 'none') return i;
      }
      return -1;
    },
    // Runs an action that changes the filter; resolves with the module's repaint time and the
    // end-to-end time (action to the frame after the cells in view are painted with data).
    async timeFilter(action) {
      const m = L().metrics.filter;
      const n = m.length;
      const t0 = performance.now();
      action();
      const end = t0 + 5000;
      while (m.length === n && performance.now() < end) await new Promise((r) => requestAnimationFrame(r));
      if (m.length === n) throw new Error('no repaint after the filter change');
      return {endToEnd: performance.now() - t0, module: m.at(-1).ms, matched: m.at(-1).matched, query: m.at(-1).query};
    },
    async scroll(frames, step) {
      const g = document.querySelector('.lib-grid');
      const times = [];
      const cells = [];
      let long = 0;
      let longMax = 0;
      let obs = null;
      try {
        obs = new PerformanceObserver((list) => { for (const e of list.getEntries()) { long++; longMax = Math.max(longMax, e.duration); } });
        obs.observe({type: 'longtask'});
      } catch { obs = null; }
      let last = performance.now();
      for (let i = 0; i < frames; i++) {
        await new Promise((r) => requestAnimationFrame(r));
        const now = performance.now();
        times.push(now - last);
        last = now;
        g.scrollTop = typeof step === 'function' ? step(i, g) : g.scrollTop + step;
        cells.push(g.querySelectorAll('.lib-cell').length);
      }
      await new Promise((r) => setTimeout(r, 60));
      obs?.disconnect();
      times.shift();
      const sorted = [...times].sort((a, b) => a - b);
      return {frames: times.length, max: sorted.at(-1), p95: sorted[Math.floor(sorted.length * 0.95)], median: sorted[Math.floor(sorted.length / 2)],
        over50: times.filter((t) => t > 50).length, long, longMax, cellsMin: Math.min(...cells), cellsMax: Math.max(...cells), top: g.scrollTop, height: g.scrollHeight};
    },
  };
  return true;
})()`;

async function openLibrary(page, url) {
  await page.goto(url);
  await page.waitFor("document.documentElement.dataset.backend === 'mock' && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready", {timeout: 30000, what: "library ready"});
  await page.eval(HELPERS);
  if (await page.eval("window.__lib.view() === 'grid'")) {
    await page.waitFor("!!document.querySelector('.lib-cell.loaded')", {what: "a thumbnail"});
  } else {
    await page.waitFor("!!document.querySelector('.lib-viewer .lib-photo.full')", {what: "loupe preview"});
  }
}

try {
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
    await sleep(100);
  }
  browser = await launch(chrome);
  const page = await browser.newPage();
  await page.setViewport(1440, 900);
  const problemsOf = async (p) => [...p.problems.map((x) => `${x.kind}: ${x.text}`), ...(await p.eval("window.__csp || []")).map((c) => `csp: ${c}`)];
  const lib = (expr) => page.eval(`(async () => { const T = window.__lib, L = T.L(); return ${expr}; })()`);

  console.log(`library smoke: mock pass (${base}/?mock=1#library)`);
  const t0 = Date.now();
  await openLibrary(page, `${base}/?mock=1#library`);
  await check("the Library mounts on the 100,000-photo mock catalog", async () => {
    const c = await page.eval("({shown: Number(document.querySelector('.lib-count').dataset.shown), total: Number(document.querySelector('.lib-count').dataset.total), folders: document.querySelectorAll('.lib-tree-row[data-folder]').length})");
    assert(c.total > 95000 && c.total <= 100000 && c.shown === c.total, `count ${JSON.stringify(c)}`);
    assert(c.folders > 5, `${c.folders} folder rows`);
    note(`ready in ${Date.now() - t0} ms; ${c.shown.toLocaleString("en-US")} of ${c.total.toLocaleString("en-US")} shown (stacks collapsed)`);
  });

  await check("grid scrolls through 100,000 photos with a bounded DOM and no long frames", async () => {
    // Best of up to 3 runs (docs/GATES.md): the machine is shared, and one frame lost to another
    // process is not the grid's. A run within budget ends the retries.
    const bestOf = async (expr, reset = null) => {
      let best = null;
      // Up to 3 runs, then (docs/GATES.md "Confirmation") up to 5 more while it is still over
      // budget, so a machine loaded by other work does not fail it; a real regression fails all 8.
      for (let k = 0; k < 8; k++) {
        if (k === 3) note(`scroll over budget after 3 runs (load ${loadavg()[0].toFixed(1)}): confirming`);
        if (reset) await lib(reset);
        const r = await lib(expr);
        if (!best || r.long < best.long || (r.long === best.long && r.max < best.max)) best = r;
        if (best.long === 0 && best.max < BUDGET.longFrameMs) break;
      }
      return best;
    };
    const smooth = await bestOf("T.scroll(300, 60)", "(document.querySelector('.lib-grid').scrollTop = 0, true)");
    const loads0 = await lib("L.grid.stats().loads");
    const fling = await lib("T.scroll(120, 2400)");
    const flingLoads = (await lib("L.grid.stats().loads")) - loads0;
    const flingBest = fling.long === 0 && fling.max < BUDGET.longFrameMs ? fling : await bestOf("T.scroll(120, 2400)", "(document.querySelector('.lib-grid').scrollTop = 0, true)");
    const jumps = await bestOf("T.scroll(60, (i, g) => (i % 2 ? g.scrollHeight * ((i * 37) % 100) / 100 : g.scrollHeight - g.clientHeight))");
    const back = await bestOf("T.scroll(40, (i, g) => Math.max(0, g.scrollTop - 9000))", "(document.querySelector('.lib-grid').scrollTop = document.querySelector('.lib-grid').scrollHeight, true)");
    const stats = await lib("L.grid.stats()");
    for (const [name, r] of Object.entries({smooth, fling: flingBest, jumps, back})) {
      note(`${name}: ${r.frames} frames, median ${r.median.toFixed(1)} ms, p95 ${r.p95.toFixed(1)} ms, max ${r.max.toFixed(1)} ms, long tasks ${r.long}${r.long ? ` (max ${r.longMax.toFixed(0)} ms)` : ""}, cells in DOM ${r.cellsMin}–${r.cellsMax}`);
      assert(r.long === 0, `${name}: ${r.long} long tasks (max ${r.longMax} ms)`);
      assert(r.max < BUDGET.longFrameMs, `${name}: a ${r.max.toFixed(0)} ms frame`);
      assert(r.cellsMax <= 120, `${name}: ${r.cellsMax} cells in the DOM`);
    }
    note(`grid height ${(smooth.height / 1e6).toFixed(2)} Mpx; ${stats.cells} cells ever created; ${stats.cancelled} thumbnail loads cancelled by recycling`);
    note(`fling over ${(120 * 2400 / 1000).toFixed(0)}k px: ${flingLoads} thumbnail requests (cells passed: ~${Math.round(120 * 2400 / (smooth.height / (await lib("L.grid.geometry.rows")))) * (await lib("L.grid.cols"))})`);
    assert(flingLoads < 200, `${flingLoads} thumbnails requested while flinging: they should wait for the scroll to settle`);
    await lib("(document.querySelector('.lib-grid').scrollTop = 0, true)");
    await sleep(200);
  });

  await check("starring shows the pick flag and 'promote pending' on the cell within one frame", async () => {
    const i = await lib("T.plainIndex(0)");
    assert(i >= 0, "no unflagged working-tier photo in view");
    const r = await lib(`(async () => {
      const id = T.clickIndex(${i});
      const cell = T.cell(id);
      const marks = cell.querySelector('.lib-marks');
      const flagNode = cell.querySelector('.lib-flag');
      const before = [marks.dataset.flag, cell.querySelector('.lib-tier').dataset.state];
      const t0 = performance.now();
      T.key('3', 'Digit3');
      const inHandler = performance.now() - t0;
      const sync = [marks.dataset.flag, cell.querySelector('.lib-tier').dataset.state, getComputedStyle(flagNode).visibility, getComputedStyle(flagNode).color];
      const frame = await new Promise((res) => requestAnimationFrame((ts) => res(performance.now() - t0)));
      await T.settle();
      const server = await T.server(id);
      return {id, before, sync, inHandler, frame, after: [marks.dataset.flag, cell.querySelector('.lib-tier').dataset.state], server: [server.rating, server.flag, server.want_tier, server.pending && server.pending.kind]};
    })()`);
    assert(r.before[0] === "none" && r.before[1] === "working", `before: ${r.before}`);
    assert(r.sync[0] === "pick" && r.sync[1] === "promote" && r.sync[2] === "visible", `not painted in the key handler: ${r.sync}`);
    assert(r.server.join() === "3,pick,picked,promote", `server: ${r.server}`);
    assert(r.after.join() === "pick,promote", `after reconcile: ${r.after}`);
    note(`marks painted ${r.inHandler.toFixed(2)} ms after the key event, before the next frame (${r.frame.toFixed(1)} ms later)`);
    // The same through a real key press of the DevTools protocol.
    const j = await lib(`T.plainIndex(${i + 1})`);
    const id = await lib(`T.clickIndex(${j})`);
    await page.press("4");
    const now = await lib(`[T.cell(${id}).querySelector('.lib-marks').dataset.flag, T.cell(${id}).querySelector('.lib-marks').dataset.rating, T.cell(${id}).querySelector('.lib-tier').dataset.state]`);
    assert(now.join() === "pick,4,promote", `after a real key press: ${now}`);
    await lib("T.settle()");
  });

  await check("every Library key works", async () => {
    const i = await lib("T.plainIndex(0)");
    const id = await lib(`T.clickIndex(${i})`);
    const marks = async () => { await lib("T.settle()"); return lib(`(() => { const a = T.asset(${id}); return [a.rating, a.flag, a.label].join(); })()`); };
    const server = async () => lib(`T.server(${id}).then((a) => [a.rating, a.flag, a.label].join())`);
    await page.press("2"); assert(await marks() === "2,pick,none", `2: ${await marks()}`);
    await page.press("0"); assert(await marks() === "0,pick,none", `0 keeps the pick: ${await marks()}`);
    await page.press("u"); assert(await marks() === "0,none,none", `U: ${await marks()}`);
    await page.press("]"); assert(await marks() === "1,pick,none", `]: ${await marks()}`);
    await page.press("u"); await page.press("]"); assert(await marks() === "2,pick,none", `] picks again: ${await marks()}`);
    await page.press("u"); await page.press("["); assert(await marks() === "1,none,none", `[ leaves unpicked: ${await marks()}`);
    await page.press("x"); assert(await marks() === "1,reject,none", `X: ${await marks()}`);
    await page.press("5"); assert(await marks() === "5,pick,none", `5 on a reject: ${await marks()}`);
    await page.press("p"); assert(await marks() === "5,pick,none", `P: ${await marks()}`);
    for (const [k, l] of [["6", "red"], ["7", "yellow"], ["8", "green"], ["9", "blue"]]) { await page.press(k); assert(await marks() === `5,pick,${l}`, `${k}: ${await marks()}`); }
    await page.press("9"); assert(await marks() === "5,pick,none", `9 again clears: ${await marks()}`);
    assert(await server() === "5,pick,none", `server: ${await server()}`);
    // Mod+Z: undo, step by step.
    await page.press("9");
    await page.press("1");
    await lib("T.settle()");
    await page.press("z", {mods: [MOD]}); assert(await marks() === "5,pick,blue", `undo 1: ${await marks()}`);
    await page.press("z", {mods: [MOD]}); assert(await marks() === "5,pick,none", `undo 2: ${await marks()}`);
    await page.press("z", {mods: [MOD]}); assert(await marks() === "5,pick,blue", `undo 3 (the label clear): ${await marks()}`);
    await lib("T.settle()");
    assert(await server() === "5,pick,blue", `server after undo: ${await server()}`);
    // Arrows.
    const cols = await lib("L.grid.cols");
    await page.press("ArrowRight"); assert(await lib("T.activeIndex()") === i + 1, "Right");
    await page.press("ArrowDown"); assert(await lib("T.activeIndex()") === i + 1 + cols, "Down");
    await page.press("ArrowUp"); await page.press("ArrowLeft"); assert(await lib("T.activeIndex()") === i, "Up, Left");
    await page.press("ArrowRight", {mods: ["Shift"]}); await page.press("ArrowRight", {mods: ["Shift"]});
    assert(await lib("L.selection.size") === 3, "Shift+Right extends");
    await page.press("End"); assert(await lib("T.activeIndex() === L.source.count - 1"), "End");
    await page.press("Home"); assert(await lib("T.activeIndex()") === 0, "Home");
    await page.press("PageDown"); assert(await lib("T.activeIndex()") > cols, "PageDown");
    await page.press("PageUp"); assert(await lib("T.activeIndex()") === 0, "PageUp");
    // Views.
    for (const [k, v] of [["e", "loupe"], ["c", "compare"], ["n", "survey"], ["g", "grid"], ["Enter", "loupe"], ["Escape", "grid"]]) {
      await page.press(k);
      await page.waitFor(`window.__lib.view() === '${v}' && document.querySelector('.lib').dataset.view === '${v}' && location.hash.startsWith('#library/${v}')`, {what: `${k} → ${v}`});
    }
    // Filter keys.
    const barHidden = () => lib("document.querySelector('.lib-filterbar').hidden");
    const was = await barHidden();
    await page.press("\\"); assert(await barHidden() === !was, "\\ toggles the filter bar");
    await page.press("\\"); assert(await barHidden() === was, "\\ again");
    await page.press("f", {mods: [MOD]});
    assert(await lib("document.activeElement === document.querySelector('.lib-fb-q') && !document.querySelector('.lib-filterbar').hidden"), "Mod+F focuses the text filter");
    await page.press("l", {mods: [MOD]});
    assert(await lib("L.state.off === true && location.hash.includes('filters=off')"), "Mod+L switches filters off (from the text field too)");
    await page.press("l", {mods: [MOD]});
    assert(await lib("L.state.off === false && !location.hash.includes('filters=off')"), "Mod+L switches them on");
    await page.press("Escape"); // leaves the text field
    await lib("document.querySelector('.lib-grid').focus()");
    // Select all and none.
    await page.press("a", {mods: [MOD]}); assert(await lib("L.selection.size === L.source.count"), "Mod+A");
    assert(await page.eval("getSelection().isCollapsed"), "Mod+A should select photos, not text");
    await page.press("d", {mods: [MOD]}); assert(await lib("L.selection.size === 1"), "Mod+D");
    // Thumbnail size and panels.
    const s0 = await lib("L.grid.size");
    await page.press("="); assert(await lib("L.grid.size") > s0, "= enlarges");
    await page.press("-"); assert(await lib("L.grid.size") === s0, "- shrinks");
    await page.press("F7"); assert(await lib("document.querySelector('.side-panel[data-side=left]').hidden"), "F7 hides the left panel");
    await page.press("F7"); assert(await lib("!document.querySelector('.side-panel[data-side=left]').hidden"), "F7 shows it");
    await page.press("F8"); await page.press("F8");
    // Caps Lock auto-advance (the protocol cannot set Caps Lock: a KeyboardEvent can).
    const k = await lib("T.plainIndex(T.activeIndex() + 1)");
    const kid = await lib(`T.clickIndex(${k})`);
    await lib("(T.key('P', 'KeyP', {modifierCapsLock: true}), true)");
    await lib("T.settle()");
    assert(await lib(`T.asset(${kid}).flag === 'pick' && T.activeIndex() === ${k + 1}`), "Caps Lock + P picks and moves to the next photo");
    await lib("(T.key('u', 'KeyU'), true)");
    assert(await lib(`T.activeIndex() === ${k + 1}`), "without Caps Lock it stays");
    // D opens Develop with the photo.
    const aid = await lib("T.active()");
    await page.press("d");
    await page.waitFor(`location.hash.startsWith('#develop?') && new URLSearchParams(location.hash.split('?')[1]).get('id') === '${aid}'`, {what: "D → #develop?id="});
    await page.waitFor("okphotos.keyboard.module === 'develop'", {what: "Develop mounted"});
    await page.press("g");
    await page.waitFor("location.hash.startsWith('#library/grid') && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready", {what: "G from Develop back to the Library"});
    await page.eval(HELPERS);
    assert(await lib(`T.active() === ${aid}`), "the active photo survives the round trip through Develop");
  });

  await check("selection: click, Shift-click, Mod-click", async () => {
    await lib("T.clickIndex(2)");
    assert(await lib("L.selection.size === 1 && T.activeIndex() === 2"), "click");
    await lib("T.clickIndex(5, {shiftKey: true})");
    assert(await lib("L.selection.size === 4 && T.activeIndex() === 5"), "shift-click range");
    await lib(`T.clickIndex(7, {${MOD === "Meta" ? "metaKey" : "ctrlKey"}: true})`);
    assert(await lib("L.selection.size === 5"), "mod-click adds");
    await lib(`T.clickIndex(3, {${MOD === "Meta" ? "metaKey" : "ctrlKey"}: true})`);
    assert(await lib("L.selection.size === 4 && !L.selection.has(L.source.ids[3])"), "mod-click removes");
    const painted = await lib("[...document.querySelectorAll('.lib-cell.selected')].length");
    assert(painted === 4, `${painted} cells painted selected`);
    // Clicking a star or the flag on a cell marks that photo only.
    const i = await lib("T.plainIndex(8)");
    const r = await lib(`(async () => { const c = T.cellAt(${i}); T.click(c.querySelector('.lib-star[data-star="2"]')); await T.settle(); const a = T.asset(L.source.ids[${i}]); const one = [a.rating, a.flag].join(); T.click(c.querySelector('.lib-flag')); await T.settle(); const b = T.asset(L.source.ids[${i}]); return [one, [b.rating, b.flag].join(), L.selection.size]; })()`);
    assert(r[0] === "2,pick" && r[1] === "2,none" && r[2] === 4, `cell clicks: ${r}`);
  });

  await check("dragging across a photo caption does not select text", async () => {
    await page.press("e");
    const {x, y, width, height} = await page.eval(`document.querySelector('.lib-info-name').getBoundingClientRect().toJSON()`);
    assert(width > 10 && height > 0, "visible filename");
    const mouse = (type, x) => page.send("Input.dispatchMouseEvent", {type, x, y: y + height / 2, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1});
    await mouse("mousePressed", x + 2);
    await mouse("mouseMoved", x + width - 2);
    await mouse("mouseReleased", x + width - 2);
    const selected = await page.eval("getSelection().toString()");
    await page.press("g");
    assert(!selected, `drag selected caption text: ${selected}`);
  });

  await check("loupe, compare and survey: arrows navigate", async () => {
    await lib("T.clickIndex(10)");
    await page.press("e");
    const shown = () => lib("[...document.querySelectorAll('.lib-viewer .lib-pane:not([hidden]) .lib-photo')].map((n) => Number(n.dataset.id))");
    const idAt = (k) => lib(`L.source.ids[${k}]`);
    assert((await shown()).join() === String(await idAt(10)), `loupe shows the active photo: ${await shown()}`);
    await page.press("ArrowRight");
    assert((await shown()).join() === String(await idAt(11)), "Right in loupe");
    await page.press("ArrowLeft");
    assert((await shown()).join() === String(await idAt(10)), "Left in loupe");
    assert(await lib("!!document.querySelector('.lib-film .lib-fcell.active')"), "filmstrip shows the active photo");
    await page.waitFor("!!document.querySelector('.lib-photo.full')", {what: "preview loaded in the loupe"});
    await page.press("c");
    assert((await shown()).join() === [await idAt(10), await idAt(11)].join(), `compare: select and candidate ${await shown()}`);
    await page.press("ArrowRight");
    assert((await shown()).join() === [await idAt(10), await idAt(12)].join(), `Right moves the candidate: ${await shown()}`);
    await page.press("ArrowUp");
    assert((await shown()).join() === [await idAt(12), await idAt(13)].join(), `Up: candidate becomes select: ${await shown()}`);
    await page.press("ArrowDown");
    assert((await shown()).join() === [await idAt(13), await idAt(12)].join(), `Down swaps: ${await shown()}`);
    await page.press("g");
    await lib("T.clickIndex(20)");
    await lib("T.clickIndex(23, {shiftKey: true})");
    await page.press("n");
    const sv = await shown();
    assert(sv.length === 4 && sv[0] === await idAt(20), `survey shows the selection: ${sv}`);
    const activePane = () => lib("Number(document.querySelector('.lib-survey .lib-pane.active .lib-photo')?.dataset.id)");
    assert(await activePane() === await idAt(23), "survey: the active photo is marked");
    await page.press("ArrowLeft");
    assert(await activePane() === await idAt(22), "Left in survey");
    await page.press("ArrowRight");
    assert(await activePane() === await idAt(23), "Right in survey");
    await page.press("p");
    await lib("T.settle()");
    assert(await lib(`T.asset(L.source.ids[23]).flag === 'pick' && L.selection.size === 4`), "a mark in survey goes to the active photo only");
    if (shots) await page.screenshot(join(shots, "library-survey.png"));
    await page.press("g");
    assert(await lib("!!T.cellAt(23)"), "G returns to the grid with the active photo in view");
  });

  await check("metadata and keyword panels follow the active photo", async () => {
    const i = await lib("T.plainIndex(30)");
    const id = await lib(`T.clickIndex(${i})`);
    const name = await lib(`T.asset(${id}).name`);
    await page.waitFor(`document.querySelector('.lib-meta')?.textContent.includes(${JSON.stringify(name)})`, {what: "metadata of the active photo"});
    await lib("(() => { const q = document.querySelector('.lib-kw-input'); q.focus(); return true; })()");
    await page.type("d2-smoke");
    await page.press("Enter");
    await page.waitFor("[...document.querySelectorAll('.lib-chip')].some((c) => c.textContent.includes('d2-smoke')) && [...document.querySelectorAll('.lib-kw-item')].some((c) => c.textContent.includes('d2-smoke'))", {what: "keyword chip and list entry"});
    await lib("(document.activeElement.blur(), [...document.querySelectorAll('.lib-kw-item')].find((c) => c.textContent.includes('d2-smoke')).click(), true)");
    await page.waitFor(`window.__lib.L().source.matched === 1 && window.__lib.L().source.ids[0] === ${id}`, {what: "keyword filter shows the one photo"});
    await lib("([...document.querySelectorAll('.lib-kw-item')].find((c) => c.textContent.includes('d2-smoke')).click(), true)");
    await page.waitFor("window.__lib.L().source.matched > 1000");
    await lib(`T.clickIndex(L.source.indexOf(${id}))`);
    await page.waitFor("[...document.querySelectorAll('.lib-chip')].some((c) => c.textContent.includes('d2-smoke'))");
    await lib("([...document.querySelectorAll('.lib-chip')].find((c) => c.textContent.includes('d2-smoke')).querySelector('button').click(), true)");
    await page.waitFor("![...document.querySelectorAll('.lib-chip')].some((c) => c.textContent.includes('d2-smoke'))", {what: "keyword removed"});
    await lib("document.querySelector('.lib-grid').focus()");
  });

  const fb = (sel) => `document.querySelector(${JSON.stringify(sel)})`;
  await check(`a filter change repaints the grid in under ${BUDGET.filterMs} ms`, async () => {
    if (await lib("document.querySelector('.lib-filterbar').hidden")) await page.press("\\");
    await page.waitFor("[...document.querySelectorAll('.lib-fb-list[data-column=camera] .lib-fb-item')].length > 2", {what: "facet columns"});
    const runs = [
      ["flag = picked", `${fb(".lib-fb-btn[data-kind=flag][data-value=pick]")}.click()`],
      ["stars ≥ 3", `${fb(".lib-fb-btn[data-kind=rating][data-value='3']")}.click()`],
      ["camera LEICA Q2", `[...document.querySelectorAll('.lib-fb-list[data-column=camera] .lib-fb-item')].find((b) => b.textContent.startsWith('LEICA Q2')).click()`],
      ["label red", `${fb(".lib-fb-btn[data-kind=label][data-value=red]")}.click()`],
      ["clear", `[...document.querySelectorAll('.lib-fb-head button')].find((b) => b.textContent === 'Clear').click()`],
      ["text 'Harbour'", `(() => { const q = ${fb(".lib-fb-q")}; q.value = 'Harbour'; q.dispatchEvent(new KeyboardEvent('keydown', {key: 'Enter', bubbles: true})); })()`],
      ["kind JPEG (stacks expanded)", `${fb(".lib-fb-btn[data-kind=kind][data-value=jpeg]")}.click()`],
      ["ISO 1600", `[...document.querySelectorAll('.lib-fb-list[data-column=iso] .lib-fb-item')].find((b) => b.textContent.startsWith('1600')).click()`],
      ["clear", `[...document.querySelectorAll('.lib-fb-head button')].find((b) => b.textContent === 'Clear').click()`],
      ["sort by name", `(() => { const s = document.querySelector('.lib-sort'); s.value = 'name:asc'; s.dispatchEvent(new Event('change')); })()`],
      ["sort by capture time", `(() => { const s = document.querySelector('.lib-sort'); s.value = 'captured_at:asc'; s.dispatchEvent(new Event('change')); })()`],
    ];
    // The sequence ends where it started (cleared, by capture time), so it can run again: best of
    // up to 3 runs per change (docs/GATES.md), stopping once every change was within budget.
    const best = new Map();
    // Over budget after 3 passes, up to 5 more confirm it (docs/GATES.md), the load logged.
    for (let pass = 0; pass < 8 && (pass === 0 || [...best.values()].some((r) => r.endToEnd >= BUDGET.filterMs)); pass++) {
      if (pass >= 3) note(`filter pass ${pass + 1}: ${[...best].filter(([, r]) => r.endToEnd >= BUDGET.filterMs).map(([k]) => k).join(", ")} over budget (load ${loadavg()[0].toFixed(1)}): confirming`);
      for (const [name, js] of runs) {
        // The mock computes facet counts on the page's own thread (the daemon does it elsewhere):
        // let the previous change's facets finish so they are not timed as part of this repaint.
        await sleep(350);
        const r = await lib(`T.timeFilter(() => ${js})`);
        const visible = await lib("(() => { const g = document.querySelector('.lib-grid').getBoundingClientRect(); return [...document.querySelectorAll('.lib-cell:not([hidden])')].filter((c) => { const r = c.getBoundingClientRect(); return r.bottom > g.top && r.top < g.bottom; }).every((c) => !c.classList.contains('pending-data')); })()");
        assert(visible, `${name}: cells still without data after the repaint`);
        const key = `${runs.findIndex((x) => x[1] === js)} ${name}`;
        if (!best.has(key) || r.endToEnd < best.get(key).endToEnd) best.set(key, r);
      }
    }
    const times = [];
    for (const [key, r] of best) {
      const name = key.slice(key.indexOf(" ") + 1);
      times.push(r.endToEnd);
      note(`${name.padEnd(28)} ${r.endToEnd.toFixed(1).padStart(6)} ms end to end (module ${r.module.toFixed(1)} ms), ${r.matched.toLocaleString("en-US")} shown`);
      assert(r.endToEnd < BUDGET.filterMs, `${name}: ${r.endToEnd.toFixed(1)} ms (best of the runs)`);
    }
    const sorted = [...times].sort((a, b) => a - b);
    note(`filter repaint: median ${sorted[Math.floor(sorted.length / 2)].toFixed(1)} ms, max ${sorted.at(-1).toFixed(1)} ms over ${times.length} changes`);
    assert(await lib("Number(document.querySelector('.lib-count').dataset.shown) === L.source.matched"), "the shown count follows");
  });

  await check("facet counts: a facet ignores its own field", async () => {
    await lib(`(${fb(".lib-fb-btn[data-kind=flag][data-value=pick]")}.click(), true)`);
    await page.waitFor("document.querySelector('.lib-fb-btn[data-kind=flag][data-value=none] .lib-fb-count').textContent !== '' && window.__lib.L().source.matched > 0");
    await sleep(400);
    const r = await lib("(async () => { const q = await (await okphotosMock.fetch('/api/assets/facets?flag=pick&fields=flag,kind')).json(); const txt = (sel) => Number(document.querySelector(sel).textContent.replace(/,/g, '')); return {none: txt('.lib-fb-btn[data-kind=flag][data-value=none] .lib-fb-count'), raw: txt('.lib-fb-btn[data-kind=kind][data-value=raw] .lib-fb-count'), want: q.facets}; })()");
    assert(r.none === r.want.flag.none && r.raw === r.want.kind.raw, `bar ${JSON.stringify(r)}`);
    assert(await lib("document.querySelector('.lib-filter-badge').textContent === '1'"), "the filter button shows the number of conditions");
  });

  await check("filter lock: a folder change clears the filter unless locked", async () => {
    await lib("document.querySelector('.lib-tree-row[data-folder]').click()");
    await page.waitFor("window.__lib.L().state.folder != null && document.querySelector('.lib').dataset.ready");
    assert(await lib("L.state.filter.flag.length === 0 && !location.hash.includes('flag=')"), "unlocked: the filter was cleared");
    await lib("(document.querySelector('.lib-fb-lock').click(), true)");
    await lib(`(${fb(".lib-fb-btn[data-kind=flag][data-value=pick]")}.click(), true)`);
    const second = await lib("document.querySelectorAll('.lib-tree-row[data-folder]')[1].dataset.folder");
    await lib("document.querySelectorAll('.lib-tree-row[data-folder]')[1].click()");
    await page.waitFor(`window.__lib.L().state.folder === ${second}`);
    assert(await lib(`L.state.filter.flag.join() === 'pick' && location.hash.includes('folder=${second}') && location.hash.includes('flag=pick') && location.hash.includes('lock=1')`), `locked: the filter stays (${await page.eval("location.hash")})`);
    const c = await lib("[Number(document.querySelector('.lib-count').dataset.shown), Number(document.querySelector('.lib-count').dataset.total)]");
    assert(c[0] < c[1] && c[0] > 0, `shown/total ${c}`);
    await lib("(document.querySelector('.lib-fb-lock').click(), document.querySelector('.lib-all').click(), true)");
    await page.waitFor("window.__lib.L().state.folder == null && !window.__lib.L().state.lock");
  });

  await check("saved filters: save, apply, rename, delete", async () => {
    await lib(`(${fb(".lib-fb-btn[data-kind=rating][data-value='4']")}.click(), true)`);
    await page.waitFor("window.__lib.L().state.filter.rating?.n === 4");
    await lib("(document.querySelector('#lib-saved .panel-actions button').click(), true)");
    await page.waitFor("!!document.querySelector('dialog[open] input')", {what: "save prompt"});
    await page.type("D2 smoke");
    await page.press("Enter");
    await page.waitFor("[...document.querySelectorAll('[data-saved]')].some((r) => r.textContent.includes('D2 smoke') && r.getAttribute('aria-current'))", {what: "saved filter listed and current"});
    await lib("([...document.querySelectorAll('.lib-fb-head button')].find((b) => b.textContent === 'Clear').click(), true)");
    await page.waitFor("!window.__lib.L().state.filter.rating");
    await lib("([...document.querySelectorAll('[data-saved]')].find((r) => r.textContent.includes('D2 smoke')).click(), true)");
    await page.waitFor("window.__lib.L().state.filter.rating?.n === 4 && location.hash.includes('rating=ge:4')", {what: "saved filter applied"});
    await lib("([...document.querySelectorAll('[data-saved]')].find((r) => r.textContent.includes('D2 smoke')).querySelector('[data-menu]').click(), true)");
    await page.waitFor("!!document.querySelector('.context-menu')");
    await lib("([...document.querySelectorAll('.context-menu button')].find((b) => b.textContent.includes('Rename')).click(), true)");
    await page.waitFor("!!document.querySelector('dialog[open] input')");
    await page.eval("document.querySelector('dialog[open] input').select()");
    await page.type("D2 renamed");
    await page.press("Enter");
    await page.waitFor("[...document.querySelectorAll('[data-saved]')].some((r) => r.textContent.includes('D2 renamed'))", {what: "renamed"});
    await lib("([...document.querySelectorAll('[data-saved]')].find((r) => r.textContent.includes('D2 renamed')).querySelector('[data-menu]').click(), true)");
    await page.waitFor("!!document.querySelector('.context-menu')");
    await lib("([...document.querySelectorAll('.context-menu button')].find((b) => b.textContent.includes('Delete')).click(), true)");
    await page.waitFor("!!document.querySelector('dialog[open] button.destructive')");
    await lib("(document.querySelector('dialog[open] button.destructive').click(), true)");
    await page.waitFor("![...document.querySelectorAll('[data-saved]')].some((r) => r.textContent.includes('D2 renamed'))", {what: "deleted"});
    const server = await lib("okphotosMock.fetch('/api/filters').then((r) => r.json()).then((j) => j.filters.map((f) => f.name))");
    assert(!server.includes("D2 renamed") && !server.includes("D2 smoke"), `server list ${server}`);
  });

  await check("SSE: changes elsewhere repaint without losing scroll position or selection", async () => {
    await lib("([...document.querySelectorAll('.lib-fb-head button')].find((b) => b.textContent === 'Clear').click(), true)");
    await page.waitFor("!window.__lib.L().state.filter.rating && document.querySelector('.lib').dataset.ready");
    await lib("(() => { const g = document.querySelector('.lib-grid'); g.scrollTop = Math.round(g.scrollHeight * 0.43); return true; })()");
    await sleep(300);
    const before = await lib(`(() => { const g = document.querySelector('.lib-grid'); const cells = [...document.querySelectorAll('.lib-cell:not([hidden])')].sort((a, b) => a._index - b._index); const c = cells[Math.floor(cells.length / 2)]; T.click(c.querySelector('.lib-cell-img')); T.click(cells[Math.floor(cells.length / 2) + 2].querySelector('.lib-cell-img'), {shiftKey: true}); return {top: g.scrollTop, sel: [...L.selection.ids].sort().join(), active: L.selection.active, target: cells[Math.floor(cells.length / 2) + 1]._id}; })()`);
    const ready0 = await page.eval("document.querySelector('.lib').dataset.ready");
    await lib(`T.marks({ids: [${before.target}], rating: 5, label: 'purple'})`);
    await page.waitFor(`window.__lib.cell(${before.target})?.querySelector('.lib-marks')?.dataset.rating === '5' && window.__lib.cell(${before.target})?.querySelector('.lib-label-chip')?.dataset.label === 'purple' && window.__lib.L().source.fresh(${before.target})`, {what: "the event's change painted"});
    assert(await page.eval("document.querySelector('.lib').dataset.ready") === ready0, "marks SSE repainted in place without reloading the id list");
    let after = await lib("({top: document.querySelector('.lib-grid').scrollTop, sel: [...L.selection.ids].sort().join(), active: L.selection.active})");
    assert(Math.abs(after.top - before.top) < 2 && after.sel === before.sel && after.active === before.active, `marks event: ${JSON.stringify({before, after})}`);
    // "Many changed" (summary-only when no tier/pending filter is active) and a reconnect: refetch and keep the place.
    const batches1 = await lib("L.source.stats.batches");
    await lib("(okphotosMock.control.emit('assets', {reason: 'storage', ids: null, folder_ids: []}), okphotosMock.control.emit('folders', {reason: 'counts'}), true)");
    await page.waitFor(`window.__lib.L().source.stats.batches > ${batches1} && window.__lib.L().source.fresh(${before.target})`, {what: "refetch after ids: null"});
    after = await lib("({top: document.querySelector('.lib-grid').scrollTop, sel: [...L.selection.ids].sort().join(), active: L.selection.active})");
    assert(Math.abs(after.top - before.top) < 2 && after.sel === before.sel, `ids:null event: ${JSON.stringify({before, after})}`);
    const ready2 = await page.eval("document.querySelector('.lib').dataset.ready");
    await lib("(okphotosMock.control.disconnectEvents(200), true)");
    await page.waitFor(`document.querySelector('.lib').dataset.ready !== '${ready2}'`, {timeout: 10000, what: "refetch after a reconnect"});
    after = await lib("({top: document.querySelector('.lib-grid').scrollTop, sel: [...L.selection.ids].sort().join(), active: L.selection.active})");
    assert(Math.abs(after.top - before.top) < 2 && after.sel === before.sel, `reconnect: ${JSON.stringify({before, after})}`);
  });

  await check("the URL round-trips: reload keeps view, filter, sort, lock and the active photo", async () => {
    await lib("document.querySelector('.lib-grid').scrollTop = 0");
    await lib(`(${fb(".lib-fb-btn[data-kind=flag][data-value=pick]")}.click(), true)`);
    await page.waitFor("window.__lib.L().state.filter.flag.join() === 'pick' && document.querySelector('.lib').dataset.ready");
    await lib("(() => { const s = document.querySelector('.lib-sort'); s.value = 'name:desc'; s.dispatchEvent(new Event('change')); return true; })()");
    await lib("(document.querySelector('.lib-fb-lock').click(), true)");
    await page.waitFor("window.__lib.L().state.sort === 'name:desc' && document.querySelector('.lib').dataset.ready");
    await sleep(200);
    await lib("T.clickIndex(3)");
    await page.press("e");
    await sleep(300);
    const before = await lib("({hash: location.hash, view: L.state.view, active: L.selection.active, filter: JSON.stringify(L.state.filter), sort: L.state.sort, lock: L.state.lock})");
    assert(/^#library\/loupe\?/.test(before.hash) && before.hash.includes("flag=pick") && before.hash.includes("sort=name:desc") && before.hash.includes(`id=${before.active}`), `hash ${before.hash}`);
    const url = await page.eval("location.href");
    await page.goto("about:blank");
    await openLibrary(page, url);
    const after = await lib("({hash: location.hash, view: L.state.view, active: L.selection.active, filter: JSON.stringify(L.state.filter), sort: L.state.sort, lock: L.state.lock})");
    assert(JSON.stringify(after) === JSON.stringify(before), `after reload ${JSON.stringify({before, after})}`);
    // The reloaded mock starts from its seed again (earlier marks are gone): compare with its answer.
    const count = await lib("(async () => [Number(document.querySelector('.lib-count').dataset.shown), (await (await okphotosMock.fetch('/api/assets/ids?flag=pick&sort=name:desc')).json()).matched])()");
    assert(count[0] === count[1], `shown ${count}`);
    assert(await lib(`Number(document.querySelector('.lib-viewer .lib-photo').dataset.id) === ${before.active}`), "the loupe shows the same photo");
    // Back: the view change was a history entry.
    await page.press("g");
    await page.waitFor("window.__lib.view() === 'grid'");
    await page.eval("history.back()");
    await page.waitFor("window.__lib.view() === 'loupe'", {what: "Back returns to the loupe"});
    if (shots) await page.screenshot(join(shots, "library-loupe.png"));
    await page.press("g");
  });

  if (shots) {
    await page.press("\\");
    await sleep(500);
    await page.screenshot(join(shots, "library-grid.png"));
  }

  await check("cheat sheet lists the Library keys as implemented (no reservations left)", async () => {
    const r = await page.eval("okphotos.keyboard.list().filter((e) => e.scope === 'module:library' && e.reserved && !e.shadowed).map((e) => e.label)");
    assert(!r.length, `still reserved: ${r}`);
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
    const text = await page.eval("document.querySelector('dialog.cheat-dialog').textContent");
    for (const want of ["Flag as pick", "Set 1–5 stars", "Undo the last mark", "Survey view", "Filters on or off", "Text search", "Previous photo"]) assert(text.includes(want), `cheat sheet lacks "${want}"`);
    assert(!/reserved, D2/.test(text), "a D2 reservation is still shown");
    await page.press("Escape");
  });

  await check("mock pass: no exceptions, console errors or CSP violations", async () => {
    const p = await problemsOf(page);
    assert(!p.length, p.join("\n"));
  });

  console.log(`library smoke: daemon pass (${base}/?mock=0#library)`);
  const dpage = await browser.newPage();
  await dpage.goto(`${base}/?mock=0#library`);
  await check("on the daemon the Library mounts and explains a missing library or missing endpoints", async () => {
    await dpage.waitFor("document.documentElement.dataset.backend === 'real' && !!document.querySelector('.lib')", {timeout: 15000});
    const folders = await fetch(`${base}/api/folders`).then((r) => r.status);
    // 501: before WP-C2. 409 no_library: WP-C2 on a fresh STATE (a library is created by the
    // first PUT /api/storage/roots, WP-C4), which is what this scratch daemon starts with.
    if (folders === 501) await dpage.waitFor("!document.querySelector('.lib-error').hidden && /not available yet/.test(document.querySelector('.lib-error').textContent)", {what: "the 501 explanation"});
    else if (folders === 409) await dpage.waitFor("!document.querySelector('.lib-error').hidden && /No library yet/.test(document.querySelector('.lib-error').textContent)", {what: "the no_library explanation"});
    else await dpage.waitFor("!!document.querySelector('.lib')?.dataset.ready", {what: "library ready on the daemon"});
    await dpage.press("e");
    await dpage.press("g");
    const p = await problemsOf(dpage);
    assert(!p.length, p.join("\n"));
  });
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.stack || err.message}`);
} finally {
  if (browser) await browser.close();
  daemon.kill("SIGTERM");
  await new Promise((r) => { const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000); daemon.once("exit", () => { clearTimeout(t); r(); }); });
  rmSync(scratch, {recursive: true, force: true});
}

console.log(`library smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
