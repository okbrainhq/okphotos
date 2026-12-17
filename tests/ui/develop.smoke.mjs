// tests/ui/develop.smoke.mjs - browser pass over the Develop module (WP-D3) in headless Chromium,
// driven through the DevTools protocol (tests/ui/lib/cdp.mjs). No npm dependencies.
//
//   node tests/ui/develop.smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR] [--only mock|daemon]
//
// Starts the daemon (which serves the UI) on a spare port with scratch directories, then:
//   1. ?mock=1   Develop on the in-browser mock: every slider of docs/PARAMS.md with its range and
//                default and its effect on the render request; the slider-drag budget (33 ms on the
//                UI side, measured with real mouse input); latest wins (a slow older frame never
//                replaces a newer one); crop commit and cancel; before/after; WB picker; copy, paste
//                and sync; presets; history undo/redo; save, module switch and reload keep the
//                edit; every Develop key; no exceptions, console errors or CSP violations.
//   2. ?mock=0   Develop on the daemon itself while C3's endpoints are not there: the module mounts
//                and degrades cleanly, the start page still shows the chart through cgo.
import {spawn} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync, readFileSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve, dirname} from "node:path";
import {fileURLToPath} from "node:url";
import {launch, findChromium} from "./lib/cdp.mjs";

const here = dirname(fileURLToPath(import.meta.url));
const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const chrome = args.chrome || findChromium();
const shots = args.shots ? resolve(args.shots) : null;
if (!chrome) {
  console.log("develop smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
if (shots) mkdirSync(shots, {recursive: true});

// The numeric fields of PARAMS.md section 2, parsed here so the page is checked against the
// contract itself and not against the module's own copy of it.
function paramsTable() {
  const doc = readFileSync(join(here, "..", "..", "docs", "PARAMS.md"), "utf8");
  const sec = /## 2\. Fields([\s\S]*?)\n(?:### 2\.1\b|## 3\.)/.exec(doc)[1];
  const out = {};
  for (const line of sec.split("\n")) {
    if (!line.startsWith("| `")) continue;
    const cells = line.split("|").slice(1, -1).map((c) => c.trim());
    const range = /(−?[\d.]+) to (−?[\d.]+)/.exec(cells[1]);
    if (!range) continue;
    const n = (s) => Number(s.replace("−", "-"));
    for (const [, key] of cells[0].matchAll(/`([^`]+)`/g)) {
      out[key] = {min: n(range[1]), max: n(range[2]), def: cells[2] === "all 0" ? 0 : n(cells[2].replace(/`/g, "")), bands: /arrays of exactly 8/.test(cells[1])};
    }
  }
  return out;
}
const TABLE = paramsTable();
// Fields edited by the crop tool's handles rather than a slider.
const NOT_SLIDERS = new Set(["crop.x", "crop.y", "crop.w", "crop.h"]);

const freePort = () => new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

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
const assert = (cond, msg) => { if (!cond) throw new Error(msg); };
const pct = (list, p) => { if (!list.length) return NaN; const s = [...list].sort((a, b) => a - b); return s[Math.min(s.length - 1, Math.floor((p / 100) * s.length))]; };
const fmt = (v) => (Number.isFinite(v) ? v.toFixed(2) : "–");

const scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-dev-"));
const port = await freePort();
const daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
let daemonLog = "";
daemon.stdout.on("data", (d) => { daemonLog += d; });
daemon.stderr.on("data", (d) => { daemonLog += d; });
const base = `http://127.0.0.1:${port}`;
let browser = null;
const report = {};
// Never leave a daemon or a browser behind, even if a step hangs.
const watchdog = setTimeout(async () => {
  console.log("  FAIL harness: the pass took longer than 240 s");
  try { await browser?.close(); } catch { /* ignore */ }
  daemon.kill("SIGKILL");
  rmSync(scratch, {recursive: true, force: true});
  process.exit(1);
}, 240000);

try {
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
    await sleep(100);
  }
  browser = await launch(chrome);
  const MOD = process.platform === "darwin" ? "Meta" : "Control";
  const problemsOf = (page) => page.eval("window.__csp || []").then((csp) => [...page.problems.map((p) => `${p.kind}: ${p.text}`), ...csp.map((c) => `csp: ${c}`)]);

  // Mouse input through CDP (real pointer events, as a user's).
  const mouse = (page, type, x, y, extra = {}) => page.send("Input.dispatchMouseEvent", {type, x, y, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1, ...extra});
  // scroll: bring a panel control into view first (never for things on the stage, whose
  // overflow-hidden box must not be scrolled).
  const rectOf = (page, selector, {scroll = true} = {}) => page.eval(`(() => { const n = document.querySelector(${JSON.stringify(selector)}); if (!n) return null; if (${scroll}) n.scrollIntoView({block: "center"}); const r = n.getBoundingClientRect(); return {x: r.x, y: r.y, w: r.width, h: r.height}; })()`);
  // A real reload (Page.navigate to the same URL with a fragment is a same-document navigation).
  const reload = async (page, hash = null) => {
    await page.eval(`window.__old = true; ${hash ? `history.replaceState(null, "", ${JSON.stringify(hash)});` : ""} setTimeout(() => location.reload(), 0); true`);
    await page.waitFor("!window.__old && document.readyState === 'complete'", {timeout: 20000, what: "page reloaded"});
  };
  const st = (page) => page.eval("okDevelop.state");
  const waitIdle = (page, what = "renders idle") => page.waitFor("(() => { const s = okDevelop.state; return s && s.mode === 'edit' && document.querySelector('.dev-canvas')?.dataset.seq && s.renderBusy === false; })()", {what, timeout: 15000});
  const lastRequest = (page) => page.eval("okDevelop.requests.at(-1)?.body");
  const waitSaved = (page) => page.waitFor("okDevelop.state?.saveState === 'saved'", {what: "edit saved", timeout: 10000});

  // ---- pass 1: mock ---------------------------------------------------------------------------
  if (!args.only || args.only === "mock") {
    const SEL = [175, 638, 1595, 1619, 2146];
    const url = `${base}/?mock=1&mock_speed=10&mock_persist=1#develop?id=175&ids=${SEL.join(",")}`;
    console.log(`develop smoke: mock pass (${url})`);
    const page = await browser.newPage();
    await page.goto(url);

    await check("Develop opens a photo of the selection and paints a frame", async () => {
      await page.waitFor("okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", {timeout: 20000, what: "first frame"});
      const s = await st(page);
      assert(s.id === 175 && s.session, `state ${JSON.stringify({id: s.id, session: s.session})}`);
      assert(JSON.stringify(s.selection) === JSON.stringify(SEL), `selection ${s.selection}`);
      assert(s.multiDisabled === true, "multi-selection disables right sidebar");
      await page.waitFor(`document.querySelectorAll('.filmstrip-cell').length === ${SEL.length}`, {what: "filmstrip of the selection"});
      // Click active photo 175 to collapse to single selection before single-photo slider checks.
      await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
      await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled", {what: "single selection for editing"});
      await page.waitFor("document.querySelector('.histogram')?.dataset.state === 'ready'", {what: "histogram"});
      const req = await lastRequest(page);
      assert(req.fmt === "rgba8" && req.view.out_w > 100 && req.view.x === 0 && req.view.w === 1, `request ${JSON.stringify(req.view)}`);
      const text = await page.eval("document.querySelector('.dev-title').textContent");
      assert(/\.ARW$/.test(text), `title ${text}`);
    });

    await check("every slider of PARAMS.md is present with its range and default, and changes the render request", async () => {
      await waitIdle(page);
      const res = await page.eval(`(async () => {
        const table = ${JSON.stringify(TABLE)};
        const notSliders = ${JSON.stringify([...NOT_SLIDERS])};
        const out = {checked: 0, problems: []};
        const wait = async (fn, ms = 3000) => { const end = performance.now() + ms; while (performance.now() < end) { const v = fn(); if (v) return v; await new Promise((r) => setTimeout(r, 5)); } return null; };
        const get = (o, path) => path.split(".").reduce((a, k) => a?.[k], o);
        for (const [key, row] of Object.entries(table)) {
          if (notSliders.includes(key)) continue;
          const nodes = [...document.querySelectorAll('.dev-slider[data-param="' + key + '"]')];
          const want = row.bands ? 8 : 1;
          if (nodes.length !== want) { out.problems.push(key + ": " + nodes.length + " sliders, want " + want); continue; }
          for (const node of nodes) {
            const idx = node.dataset.index === undefined ? null : Number(node.dataset.index);
            const name = key + (idx === null ? "" : "[" + idx + "]");
            if (Number(node.dataset.min) !== row.min || Number(node.dataset.max) !== row.max || Number(node.dataset.default) !== row.def) out.problems.push(name + ": range/default " + [node.dataset.min, node.dataset.max, node.dataset.default] + " want " + [row.min, row.max, row.def]);
            const input = node.querySelector("input[type=range]");
            const mired = key === "wb.temp";
            if (!mired && (Number(input.min) !== row.min || Number(input.max) !== row.max)) out.problems.push(name + ": input range " + input.min + ".." + input.max);
            // At the image defaults (no stored edit) each slider shows the generic default, except
            // temperature and tint, which show the as-shot values while wb.mode is as_shot.
            if (!key.startsWith("wb.") && Math.abs(node.get() - row.def) > 1e-9) out.problems.push(name + ": shows " + node.get() + ", default " + row.def);
            const before = okDevelop.requests.length;
            const pos = Number(input.min) + (Number(input.max) - Number(input.min)) * (0.62 + 0.03 * (idx ?? 0));
            input.value = String(pos);
            input.dispatchEvent(new Event("input", {bubbles: true}));
            const v = node.get();
            const hit = await wait(() => okDevelop.requests.slice(before).find((r) => { const p = r.body.params; const got = get(p, key); return (idx === null ? got : got?.[idx]) !== undefined && Math.abs((idx === null ? got : got[idx]) - Math.fround(v)) < 1e-3 * Math.max(1, Math.abs(v)); }));
            if (!hit) out.problems.push(name + ": no render request carried " + key + " = " + v);
            out.checked++;
          }
        }
        return out;
      })()`);
      assert(!res.problems.length, res.problems.join("\n"));
      report.sliders = res.checked;
      const expected = Object.entries(TABLE).filter(([k]) => !NOT_SLIDERS.has(k)).reduce((n, [, r]) => n + (r.bands ? 8 : 1), 0);
      assert(res.checked === expected, `${res.checked} sliders checked, PARAMS.md has ${expected}`);
      console.log(`       (${res.checked} sliders: Basic, HSL 3 × 8, Crop angle, Detail)`);
      const s = await st(page);
      assert(s.params.wb.mode === "custom", "moving Temp switched WB to custom");
      await page.eval("document.querySelector('[data-action=reset]').click()");
      await page.waitFor("okDevelop.state.reset === true && okDevelop.state.canonical && Object.keys(okDevelop.state.canonical).length === 1", {what: "global reset"});
      await waitSaved(page);
    });

    await check("double-click resets a slider, the number can be typed, arrow keys nudge", async () => {
      const sel = '.dev-slider[data-param="contrast"]';
      const r = await rectOf(page, `${sel} input`);
      await mouse(page, "mousePressed", r.x + r.w * 0.8, r.y + r.h / 2);
      await mouse(page, "mouseReleased", r.x + r.w * 0.8, r.y + r.h / 2);
      await page.waitFor("okDevelop.state.params.contrast > 40", {what: "click on the track"});
      await page.eval(`document.querySelector('${sel} input').dispatchEvent(new MouseEvent("dblclick", {bubbles: true}))`);
      await page.waitFor("okDevelop.state.params.contrast === 0", {what: "double-click reset"});
      await page.eval(`document.querySelector('${sel} input').focus()`);
      await page.press("ArrowRight");
      await page.press("ArrowRight");
      await page.press("ArrowUp", {mods: ["Shift"]});
      await page.waitFor("okDevelop.state.params.contrast === 12", {what: "nudges 1 + 1 + 10"});
      await page.eval(`document.querySelector('${sel} .slider-value').click()`);
      await page.waitFor(`!!document.querySelector('${sel} input.slider-edit')`, {what: "number editor"});
      await page.eval(`document.querySelector('${sel} input.slider-edit').select()`);
      await page.type("-37");
      await page.press("Enter");
      await page.waitFor("okDevelop.state.params.contrast === -37", {what: "typed value"});
      const labels = (await st(page)).history.labels;
      assert(labels.at(-1) === "Contrast", `history ${labels.slice(-3)}`);
    });

    await check("slider drag: low-resolution frames while dragging, full quality on release, within 33 ms on the UI side", async () => {
      await waitIdle(page);
      await page.eval("okDevelop.reset()");
      const r = await rectOf(page, '.dev-slider[data-param="exposure"] input');
      const y = r.y + r.h / 2;
      const x0 = r.x + r.w / 2;
      await mouse(page, "mousePressed", x0, y);
      const t0 = await page.eval("performance.now()");
      const steps = 90;
      for (let i = 1; i <= steps; i++) {
        await mouse(page, "mouseMoved", x0 + (r.w * 0.45) * Math.sin((i / steps) * Math.PI * 1.5), y);
        await sleep(16);
      }
      await mouse(page, "mouseReleased", x0 + (r.w * 0.45) * Math.sin(Math.PI * 1.5), y);
      await waitIdle(page, "the release frame");
      await sleep(300);
      const t = await page.eval(`okDevelop.timings.filter((x) => x.t0 >= ${t0} - 1)`);
      const reqs = await page.eval(`okDevelop.requests.filter((x) => x.t >= ${t0} - 1).map((x) => ({i: x.interactive, w: x.body.view.out_w}))`);
      const drag = t.filter((x) => x.interactive);
      const fin = t.filter((x) => !x.interactive);
      assert(drag.length >= 5, `only ${drag.length} frames painted during the drag`);
      assert(fin.length >= 1, "no full-quality frame after the release");
      const full = reqs.find((q) => !q.i)?.w;
      assert(reqs.filter((q) => q.i).every((q) => q.w <= Math.ceil(full / 2) + 1), `drag frames are not reduced: ${JSON.stringify(reqs.slice(0, 5))} full ${full}`);
      const sent = reqs.length;
      const issue = drag.map((x) => x.issue);
      const paint = drag.map((x) => x.paint);
      const client = drag.map((x) => x.client);
      const server = drag.map((x) => x.server);
      const delay = drag.map((x) => x.eventDelay);
      const toFrame = drag.filter((x) => x.tFrame).map((x) => x.tFrame - x.tPainted);
      report.drag = {events: steps, sent, painted: drag.length, size: `${drag[0].w}×${drag[0].h}`, final: `${fin.at(-1).w}×${fin.at(-1).h}`,
        issue: [pct(issue, 50), pct(issue, 95), Math.max(...issue)], paint: [pct(paint, 50), pct(paint, 95), Math.max(...paint)],
        client: [pct(client, 50), pct(client, 95), Math.max(...client)], server: [pct(server, 50), pct(server, 95)], eventDelay: [pct(delay, 50), pct(delay, 95)],
        toFrame: [pct(toFrame, 50), pct(toFrame, 95)], finalClient: fin.at(-1).client};
      const d = report.drag;
      console.log(`       (${steps} mouse moves → ${sent} requests, ${drag.length} drag frames ${d.size}, release frame ${d.final})`);
      console.log(`       (UI side per frame, ms: handler→request p50 ${fmt(d.issue[0])} p95 ${fmt(d.issue[1])} max ${fmt(d.issue[2])}; response→painted p50 ${fmt(d.paint[0])} p95 ${fmt(d.paint[1])} max ${fmt(d.paint[2])}; total p50 ${fmt(d.client[0])} p95 ${fmt(d.client[1])} max ${fmt(d.client[2])})`);
      console.log(`       (excluded: mock render p50 ${fmt(d.server[0])} p95 ${fmt(d.server[1])}; event-loop delay p50 ${fmt(d.eventDelay[0])} p95 ${fmt(d.eventDelay[1])} (the mock renders on the page's main thread); painted→next frame p50 ${fmt(d.toFrame[0])})`);
      assert(d.client[1] <= 33, `UI-side p95 ${fmt(d.client[1])} ms exceeds the 33 ms budget`);
    });

    await check("slider drag with the CPU slowed down 4× (informational: a slower machine)", async () => {
      await waitIdle(page);
      await page.send("Emulation.setCPUThrottlingRate", {rate: 4});
      try {
        const r = await rectOf(page, '.dev-slider[data-param="contrast"] input');
        const y = r.y + r.h / 2;
        const x0 = r.x + r.w / 2;
        await mouse(page, "mousePressed", x0, y);
        const t0 = await page.eval("performance.now()");
        for (let i = 1; i <= 60; i++) { await mouse(page, "mouseMoved", x0 + r.w * 0.4 * Math.sin((i / 60) * Math.PI), y); await sleep(16); }
        await mouse(page, "mouseReleased", x0, y);
        await waitIdle(page, "the release frame");
        const drag = (await page.eval(`okDevelop.timings.filter((x) => x.t0 >= ${t0} - 1 && x.interactive)`));
        assert(drag.length >= 3, `only ${drag.length} frames`);
        const client = drag.map((x) => x.client);
        const server = drag.map((x) => x.server);
        report.drag4x = {painted: drag.length, client: [pct(client, 50), pct(client, 95), Math.max(...client)], server: [pct(server, 50), pct(server, 95)]};
        console.log(`       (4× slower CPU: ${drag.length} frames; UI side p50 ${fmt(report.drag4x.client[0])} p95 ${fmt(report.drag4x.client[1])} max ${fmt(report.drag4x.client[2])} ms; mock render p50 ${fmt(report.drag4x.server[0])} ms)`);
      } finally {
        await page.send("Emulation.setCPUThrottlingRate", {rate: 1});
      }
      await page.eval("okDevelop.instance.setParam('contrast', 0)");
    });

    await check("latest wins: a slow older frame never replaces a newer one", async () => {
      await waitIdle(page);
      // Make renders with exposure 1.11 slow (700 ms) and deaf to the abort, as a server that
      // ignores cancellation or a late network answer would be.
      await page.eval(`(async () => {
        const api = await import("/static/api.js");
        const m = globalThis.okphotosMock;
        globalThis.__slow = 0;
        api.setBackend({mode: "mock", EventSource: m.EventSource, imageURL: m.imageURL, fetch: async (path, init) => {
          if (path === "/api/develop/render" && JSON.parse(init.body).params.exposure === 1.11) {
            globalThis.__slow++;
            const res = await m.fetch(path, {...init, signal: undefined});
            await new Promise((r) => setTimeout(r, 700));
            return res;
          }
          return m.fetch(path, init);
        }});
      })()`);
      const mark = await page.eval("okDevelop.paints.length");
      await page.eval("okDevelop.instance.setParam('exposure', 1.11)");
      await sleep(30);
      await page.eval("okDevelop.instance.setParam('exposure', 2.22)");
      await page.waitFor("okDevelop.paints.at(-1)?.params.exposure === 2.22", {timeout: 5000, what: "the newer frame"});
      await sleep(900);
      const paints = await page.eval(`okDevelop.paints.slice(${mark})`);
      assert(await page.eval("globalThis.__slow") >= 1, "the slow request was not sent");
      assert(!paints.some((p) => p.params.exposure === 1.11), "the slow, older frame was painted");
      assert(paints.at(-1).params.exposure === 2.22, `last painted ${paints.at(-1).params.exposure}`);
      const all = await page.eval("okDevelop.paints.map((p) => p.seq)");
      assert(all.every((s, i) => !i || s > all[i - 1]), "painted seq went backwards");
      const stats = (await st(page)).render;
      assert(stats.cancelled >= 1 && stats.dropped >= 1, `cancel/drop not counted: ${JSON.stringify(stats)}`);
      await page.eval(`(async () => { const api = await import("/static/api.js"); const m = globalThis.okphotosMock; api.setBackend({mode: "mock", fetch: m.fetch, EventSource: m.EventSource, imageURL: m.imageURL}); })()`);
    });

    await check("history: Mod+Z undoes, Mod+Shift+Z redoes, a click goes back to a step", async () => {
      await page.eval("document.activeElement?.blur()");
      await waitIdle(page);
      const s0 = await st(page);
      await page.eval("okDevelop.instance.setParam('whites', 21)");
      await page.eval("okDevelop.instance.setParam('blacks', -13)");
      const n = (await st(page)).history.labels.length;
      await page.press("z", {mods: [MOD]});
      await page.waitFor("okDevelop.state.params.blacks === " + s0.params.blacks + " && okDevelop.state.params.whites === 21", {what: "undo"});
      await page.press("z", {mods: [MOD]});
      await page.waitFor("okDevelop.state.params.whites === " + s0.params.whites, {what: "second undo"});
      await page.press("z", {mods: [MOD, "Shift"]});
      await page.waitFor("okDevelop.state.params.whites === 21 && okDevelop.state.params.blacks === " + s0.params.blacks, {what: "redo"});
      await page.waitFor("[...document.querySelectorAll('.history-list .dev-item')].some((b) => b.classList.contains('undone'))", {what: "undone step shown"});
      await page.waitFor("okDevelop.requests.at(-1)?.body.params.whites === 21", {what: "a render of the redone state"});
      await page.eval(`document.querySelector('.history-list .dev-item[data-step="0"]').click()`);
      await page.waitFor("okDevelop.state.history.index === 0 && okDevelop.state.reset === true", {what: "back to Open"});
      await page.waitFor("okDevelop.paints.at(-1)?.params && JSON.stringify(okDevelop.paints.at(-1).params) === '{\"v\":1}'", {what: "frame of the opened state"});
      await page.eval(`document.querySelector('.history-list .dev-item[data-step="${n - 1}"]').click()`);
      await page.waitFor("okDevelop.state.params.blacks === -13 && okDevelop.state.params.whites === 21", {what: "forward to the last step"});
      await waitSaved(page);
    });

    await check("before/after (\\) shows the image defaults with the current crop", async () => {
      await page.eval("okDevelop.instance.setParam('exposure', 1.5)");
      await waitIdle(page);
      await page.press("\\");
      await page.waitFor("okDevelop.state.before === true && !document.querySelector('.dev-before-badge').hidden", {what: "before"});
      await page.waitFor("okDevelop.requests.at(-1)?.body.params.exposure === undefined", {what: "a render without the edit"});
      await waitIdle(page);
      await page.press("\\");
      await page.waitFor("okDevelop.state.before === false && okDevelop.requests.at(-1)?.body.params.exposure === 1.5", {what: "after"});
    });

    await check("crop tool (R): handles drag a draft, Esc cancels, Enter commits; rotate and flip", async () => {
      await waitIdle(page);
      // Start uncropped, so the handles have room and the sizes compare simply.
      await page.eval("document.querySelector('[data-panel-reset=crop]').click()");
      await page.waitFor("okDevelop.state.params.crop.w === 1 && okDevelop.state.params.crop.angle === 0 && okDevelop.state.params.rotate === 0 && !okDevelop.state.params.flip_h", {what: "crop reset"});
      await waitIdle(page);
      const crop0 = (await st(page)).params.crop;
      const d0 = (await st(page)).view.D;
      await page.press("r");
      await page.waitFor("okDevelop.state.tool === 'crop' && !document.querySelector('.crop-overlay').hidden", {what: "crop tool"});
      await page.waitFor("okDevelop.requests.at(-1)?.body.view.flags.includes('no_crop')", {what: "a no_crop render"});
      const drag = async (cls, dx, dy) => {
        const h = await rectOf(page, `.crop-handle.${cls}`, {scroll: false});
        const x = h.x + h.w / 2;
        const y = h.y + h.h / 2;
        await mouse(page, "mousePressed", x, y);
        for (let i = 1; i <= 6; i++) { await mouse(page, "mouseMoved", x + (dx * i) / 6, y + (dy * i) / 6); await sleep(10); }
        await mouse(page, "mouseReleased", x + dx, y + dy);
      };
      await drag("h-1-1", 120, 80);
      await page.waitFor(`okDevelop.state.draft.crop.x > ${crop0.x} + 0.02 && okDevelop.state.draft.crop.y > ${crop0.y} + 0.02`, {what: "the draft moved"});
      assert(JSON.stringify((await st(page)).params.crop) === JSON.stringify(crop0), "the draft leaked into the params");
      await page.press("Escape");
      await page.waitFor(`okDevelop.state.tool === null && JSON.stringify(okDevelop.state.params.crop) === ${JSON.stringify(JSON.stringify(crop0))}`, {what: "cancel"});
      await page.press("r");
      await page.waitFor("okDevelop.state.tool === 'crop'");
      await drag("h11", -150, -60);
      await page.waitFor("okDevelop.state.draft.crop.w < 0.95", {what: "the draft shrank"});
      // Keys that do not apply in the crop tool are passed on, not answered with a "reserved" toast.
      await page.press("ArrowRight");
      await page.press("z");
      await sleep(150);
      assert((await st(page)).id === 175 && !(await page.eval("[...document.querySelectorAll('.toast')].some((t) => /reserved/i.test(t.textContent))")), "a key fell back to its reservation");
      // straighten inside the tool: the frame turns and stays in the image
      await page.eval("(() => { const i = document.querySelector('.dev-slider[data-param=\"crop.angle\"] input'); i.value = '8'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
      await page.waitFor("okDevelop.state.draft.crop.angle === 8", {what: "draft angle"});
      await page.press("Enter");
      await page.waitFor("okDevelop.state.tool === null && okDevelop.state.params.crop.w < 0.95 && okDevelop.state.params.crop.angle === 8", {what: "commit"});
      const s = await st(page);
      assert(s.history.labels.at(-1) === "Crop", `history ${s.history.labels.at(-1)}`);
      assert(s.view.D.w < d0.w, `developed size did not shrink: ${JSON.stringify(s.view.D)} vs ${JSON.stringify(d0)}`);
      await page.waitFor("okDevelop.requests.at(-1)?.body.view.flags.length === 0 && okDevelop.requests.at(-1)?.body.params.crop?.angle === 8", {what: "a cropped render"});
      await page.eval("document.querySelector('.crop-rotr').click()");
      await page.waitFor("okDevelop.state.params.rotate === 90", {what: "rotate right"});
      const s2 = await st(page);
      assert(Math.abs(s2.view.D.w - s.view.D.h) <= 1, "rotate swaps the developed size");
      await page.eval("document.querySelector('.crop-flip').click()");
      await page.waitFor("okDevelop.state.params.flip_h === true", {what: "flip"});
      await page.press("z", {mods: [MOD]});
      await page.press("z", {mods: [MOD]});
      await page.press("z", {mods: [MOD]});
      await page.waitFor(`JSON.stringify(okDevelop.state.params.crop) === ${JSON.stringify(JSON.stringify(crop0))} && okDevelop.state.params.rotate === 0 && !okDevelop.state.params.flip_h`, {what: "undo crop, rotate, flip"});
      await waitIdle(page);
      await page.waitFor("okDevelop.state.frameCurrent", {what: "the canvas shows a frame of the current geometry"});
      // A reset that changes the geometry repaints (it once left the canvas empty).
      await page.press("Enter");
      await page.press("r");
      await page.waitFor("okDevelop.state.tool === 'crop'");
      await drag("h11", -200, -100);
      await page.press("Enter");
      await page.waitFor("okDevelop.state.tool === null && okDevelop.state.params.crop.w < 0.95", {what: "second crop"});
      await page.eval("document.querySelector('[data-panel-reset=crop]').click()");
      await page.waitFor("okDevelop.state.params.crop.w === 1", {what: "crop reset"});
      await waitIdle(page);
      await page.waitFor("okDevelop.state.frameCurrent", {what: "a frame after the reset"});
    });

    await check("WB picker (W): a neutral point sets a custom white balance; a clipped one is refused", async () => {
      await waitIdle(page);
      const clickAt = async (dx, dy) => {
        const s = await st(page);
        const c = await rectOf(page, ".dev-canvas", {scroll: false});
        const dpr = await page.eval("devicePixelRatio");
        const px = s.view.C.w / 2 + (dx - s.view.cx) * s.view.D.w * s.view.s;
        const py = s.view.C.h / 2 + (dy - s.view.cy) * s.view.D.h * s.view.s;
        const x = c.x + px / dpr;
        const y = c.y + py / dpr;
        await mouse(page, "mousePressed", x, y);
        await mouse(page, "mouseReleased", x, y);
      };
      await page.press("w");
      await page.waitFor("okDevelop.state.tool === 'wb' && document.querySelector('.dev-stage').dataset.tool === 'wb'", {what: "picker on"});
      await clickAt(0.74, 0.24); // the sun: clipped
      await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Pick another point/.test(t.textContent))", {what: "clipped toast"});
      assert((await st(page)).tool === "wb", "the picker closed on a refused point");
      await clickAt(0.62, 0.86); // the grey ramp
      await page.waitFor("okDevelop.state.tool === null && okDevelop.state.params.wb.mode === 'custom'", {what: "custom white balance"});
      const s = await st(page);
      assert(s.history.labels.at(-1) === "White balance picker", s.history.labels.at(-1));
      await page.waitFor("document.querySelector('select[data-param=\"wb.mode\"]').value === 'custom'", {what: "WB select shows custom"});
      await page.press("w");
      await page.press("Escape");
      await page.waitFor("okDevelop.state.tool === null", {what: "Esc stops the picker"});
    });

    await check("J toggles the clipping overlay and the histogram indicators; Z toggles fit and 1:1", async () => {
      await page.press("j");
      await page.waitFor("okDevelop.state.clipping && document.querySelector('.clip-indicator').getAttribute('aria-pressed') === 'true' && document.querySelector('.dev-stage').classList.contains('clipping')", {what: "clipping on"});
      await page.press("j");
      await page.waitFor("!okDevelop.state.clipping", {what: "clipping off"});
      await page.press("z");
      await page.waitFor("okDevelop.state.view.mode === '1:1' && okDevelop.state.view.s === 1", {what: "1:1"});
      await page.waitFor("okDevelop.requests.at(-1)?.body.view.w < 1", {what: "a 1:1 render covers part of the photo"});
      const req = await lastRequest(page);
      const s = await st(page);
      assert(Math.abs(req.view.out_w - Math.min(s.view.C.w, s.view.D.w)) <= 1, `1:1 out_w ${req.view.out_w} canvas ${s.view.C.w}`);
      // pan by drag
      const c = await rectOf(page, ".dev-canvas", {scroll: false});
      const cx0 = s.view.cx;
      await mouse(page, "mousePressed", c.x + c.w / 2, c.y + c.h / 2);
      for (let i = 1; i <= 5; i++) { await mouse(page, "mouseMoved", c.x + c.w / 2 + 40 * i, c.y + c.h / 2); await sleep(10); }
      await mouse(page, "mouseReleased", c.x + c.w / 2 + 200, c.y + c.h / 2);
      await page.waitFor(`okDevelop.state.view.cx < ${cx0}`, {what: "pan"});
      // wheel zoom around the cursor
      const s1 = await st(page);
      await page.send("Input.dispatchMouseEvent", {type: "mouseWheel", x: c.x + 100, y: c.y + 100, deltaX: 0, deltaY: 240});
      await page.waitFor(`okDevelop.state.view.s < ${s1.view.s}`, {what: "wheel zoom out"});
      await page.press("z");
      await page.waitFor("okDevelop.state.view.mode === 'fit'", {what: "back to fit"});
      await waitIdle(page);
      const r2 = await lastRequest(page);
      assert(r2.view.w === 1 && r2.view.h === 1, "fit renders the whole photo");
    });

    await check("presets: apply, save (Mod+Shift+N), delete", async () => {
      await page.waitFor("document.querySelectorAll('.preset-list .dev-item').length >= 2", {what: "preset list"});
      await page.eval("[...document.querySelectorAll('.preset-list .dev-item')].find((b) => b.textContent.includes('Warm contrast')).click()");
      await page.waitFor("okDevelop.state.params.contrast === 25 && okDevelop.state.params.wb.temp === 6200", {what: "preset applied"});
      assert((await st(page)).history.labels.at(-1) === "Preset: Warm contrast", "history label");
      await page.press("n", {mods: [MOD, "Shift"]});
      await page.waitFor("!!document.querySelector('dialog.preset-dialog[open] input[type=text]')", {what: "preset dialog"});
      await page.type("Smoke look");
      await page.press("Enter");
      await page.waitFor("[...document.querySelectorAll('.preset-list .dev-item')].some((b) => b.textContent.includes('Smoke look'))", {what: "new preset listed"});
      const list = await page.eval("okphotosMock.fetch('/api/presets').then((r) => r.json())");
      const mine = list.presets.find((p) => p.name === "Smoke look");
      assert(mine && mine.params.contrast === 25, `saved preset ${JSON.stringify(mine)}`);
      await page.eval("[...document.querySelectorAll('.preset-list li')].find((li) => li.textContent.includes('Smoke look')).querySelector('.dev-item-more').click()");
      await page.waitFor("!!document.querySelector('.context-menu')", {what: "preset menu"});
      await page.eval("[...document.querySelectorAll('.context-menu [role=menuitem]')].find((b) => b.textContent.includes('Delete')).click()");
      await page.waitFor("!!document.querySelector('dialog[open] button.destructive')", {what: "confirm"});
      await page.eval("document.querySelector('dialog[open] button.destructive').click()");
      await page.waitFor("![...document.querySelectorAll('.preset-list .dev-item')].some((b) => b.textContent.includes('Smoke look'))", {what: "preset deleted"});
    });

    await check("copy (Mod+Shift+C, groups dialog), paste (Mod+Shift+V) on the next photo, sync (Mod+Shift+S)", async () => {
      await page.eval("okDevelop.instance.setParam('exposure', 0.85)");
      await waitSaved(page);
      await page.press("c", {mods: [MOD, "Shift"]});
      await page.waitFor("document.querySelectorAll('dialog.copy-dialog[open] input[data-group]').length === 10", {what: "copy dialog with 10 groups"});
      await page.eval("[...document.querySelectorAll('dialog.copy-dialog button')].find((b) => b.textContent === 'None').click()");
      await page.eval("document.querySelector('dialog.copy-dialog input[data-group=tone]').click()");
      await page.press("Enter", {mods: [MOD]});
      await page.waitFor("okDevelop.state.clipboard?.groups.join() === 'tone'", {what: "clipboard"});
      await page.press("ArrowRight");
      await page.waitFor("okDevelop.state.id === 638 && okDevelop.state.mode === 'edit'", {what: "next photo (Right)"});
      await page.waitFor("location.hash.includes('id=638') && location.hash.includes('ids=')", {what: "route keeps the selection"});
      await waitIdle(page);
      const before = await st(page);
      await page.press("v", {mods: [MOD, "Shift"]});
      await page.waitFor("okDevelop.state.params.exposure === 0.85 && okDevelop.state.params.contrast === 25", {what: "pasted tone"});
      const after = await st(page);
      assert(JSON.stringify(after.params.wb) === JSON.stringify(before.params.wb), "paste changed a group that was not copied");
      assert(after.history.labels.at(-1) === "Paste settings", after.history.labels.at(-1));
      await waitSaved(page);
      // Select all 5 photos in the filmstrip (Mod+A) to sync tone from 638 to the other 4.
      await page.press("a", {mods: [MOD]});
      await page.waitFor(`okDevelop.state.selection.length === ${SEL.length} && okDevelop.state.multiDisabled === true`, {what: "all 5 selected for sync"});
      await page.press("s", {mods: [MOD, "Shift"]});
      await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')", {what: "sync dialog"});
      await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
      await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
      await page.press("Enter", {mods: [MOD]});
      await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied to \\d+ photo/.test(t.textContent))", {what: "sync toast"});
      for (const id of [175, 1595, 1619, 2146]) {
        const e = await page.eval(`okphotosMock.fetch('/api/assets/${id}/edit').then((r) => r.json())`);
        assert(e.params?.exposure === 0.85, `asset ${id} edit ${JSON.stringify(e.params)}`);
      }
      await page.press("ArrowLeft");
      await page.waitFor("okDevelop.state.id === 175 && okDevelop.state.mode === 'edit'", {what: "previous photo (Left)"});
      // Collapse back to single photo 175 for single-photo persistence checks.
      await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
      await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
    });

    await check("the edit is saved: module switch and page reload bring it back", async () => {
      await waitIdle(page);
      await page.eval("okDevelop.instance.setParam('shadows', 33)");
      // leave at once, without waiting for the debounce: unmount must flush
      await page.press("1", {mods: [MOD, "Alt"]});
      await page.waitFor("location.hash.startsWith('#library') && okphotos.keyboard.module === 'library'", {what: "Library"});
      const e = await page.eval("okphotosMock.fetch('/api/assets/175/edit').then((r) => r.json())");
      assert(e.params?.shadows === 33, `stored after the switch: ${JSON.stringify(e.params)}; saves ${JSON.stringify(await page.eval("okDevelop.saves.slice(-3).map((s) => s.body)"))}; errors ${JSON.stringify(await page.eval("okDevelop.errors.slice(-3)"))}`);
      // Back to Develop by its tab key (in the Library, D opens the Library's own selection):
      // #develop without an id returns to the photo developed last.
      await page.press("2", {mods: [MOD, "Alt"]});
      await page.waitFor("okDevelop.state?.id === 175 && okDevelop.state.mode === 'edit' && okDevelop.state.params.shadows === 33", {what: "Develop returns to the photo with the edit"});
      await page.waitFor("!!document.querySelector('.filmstrip-cell[data-id=\"175\"]')", {timeout: 10000});
      await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
      await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
      await page.eval("okDevelop.instance.setParam('highlights', -44)");
      await waitSaved(page);
      await reload(page);
      await page.waitFor("okDevelop.state?.id === 175 && okDevelop.state.mode === 'edit'", {timeout: 20000, what: "reloaded"});
      await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]')?.click()");
      await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
      const s = await st(page);
      assert(s.params.highlights === -44 && s.params.shadows === 33 && s.params.exposure === 0.85, `after reload ${JSON.stringify(s.canonical)}`);
      await page.waitFor("document.querySelectorAll('.history-saved .dev-item').length >= 3", {what: "saved history listed"});
      const v = await page.eval("document.querySelector('.dev-slider[data-param=highlights]').get()");
      assert(v === -44, `slider shows ${v}`);
    });

    await check("Library → D opens the Library's photo in Develop (WP-D2 integration)", async () => {
      await page.press("1", {mods: [MOD, "Alt"]});
      await page.waitFor("okphotos.keyboard.module === 'library'", {what: "Library"});
      const has = await page.waitFor("okphotos.keyboard.list().some((b) => b.scope === 'module:library' && !b.reserved) ? (okphotos.keyboard.list().some((b) => b.scope === 'module:library' && !b.reserved && b.combos.includes('d')) ? 'yes' : 'no') : false", {what: "Library keys"});
      if (has !== "yes") { console.log("       (the Library has no D binding yet: skipped)"); await page.press("2", {mods: [MOD, "Alt"]}); return; }
      await page.press("e");
      await page.waitFor("location.hash.startsWith('#library/loupe')", {what: "loupe"});
      await sleep(300);
      await page.press("d");
      await page.waitFor("/^#develop\\?id=\\d+/.test(location.hash) && okDevelop.state?.mode === 'edit' && okDevelop.state.id === Number(new URLSearchParams(location.hash.split('?')[1]).get('id'))", {timeout: 15000, what: "Develop opened the Library's photo"});
      await page.waitFor("Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", {what: "a frame"});
      const s = await st(page);
      console.log(`       (opened asset ${s.id}; filmstrip: ${await page.eval("document.querySelectorAll('.filmstrip-cell').length")} photos of its folder)`);
    });

    await check("the cheat sheet lists the Develop keys as implemented", async () => {
      await page.press("?", {mods: ["Shift"]});
      await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
      const text = await page.eval("[...document.querySelectorAll('dialog.cheat-dialog .keys-section')].find((s) => s.querySelector('h3').textContent.startsWith('Develop')).textContent");
      for (const want of ["Before and after", "Crop tool", "White-balance picker", "Show clipping", "Copy settings", "Paste settings", "Sync settings", "Undo the last edit", "Redo", "New preset", "Zoom: fit or 1:1", "Previous photo"]) assert(text.includes(want), `cheat sheet lacks ${want}`);
      assert(!/reserved, D3/.test(text), "Develop keys still shown as reserved");
      await page.press("Escape");
    });

    if (shots) {
      await page.screenshot(join(shots, "develop-mock.png"));
      await page.press("r");
      await page.waitFor("okDevelop.state.tool === 'crop'");
      await sleep(400);
      await page.screenshot(join(shots, "develop-crop.png"));
      await page.press("Escape");
    }

    await check("mock pass: no exceptions, console errors or CSP violations", async () => {
      const p = await problemsOf(page);
      assert(!p.length, p.join("\n"));
    });
  }

  // ---- pass 2: the daemon -------------------------------------------------------------------------
  if (!args.only || args.only === "daemon") {
    console.log(`develop smoke: daemon pass (${base}/?mock=0)`);
    const page = await browser.newPage();
    await page.goto(`${base}/?mock=0#develop?id=1`);
    await check("Develop mounts on the daemon and explains that C3's endpoints are not there", async () => {
      await page.waitFor("document.documentElement.dataset.backend === 'real'", {what: "real backend"});
      await page.waitFor("okDevelop.state && okDevelop.state.mode === 'error' && !document.querySelector('.dev-stage-msg').hidden", {timeout: 10000, what: "error state"});
      const msg = await page.eval("document.querySelector('.dev-stage-msg').textContent");
      assert(/not available|could not be opened/.test(msg), msg);
      const disabled = await page.eval("document.querySelector('.dev-slider[data-param=exposure] input').disabled");
      assert(disabled, "sliders stay enabled without a session");
      await page.press("r");
      await page.press("\\");
      await page.press("z", {mods: [MOD]});
      assert((await st(page)).tool === null, "a tool opened without a photo");
      console.log(`       (${msg.replace(/\s+/g, " ").trim().slice(0, 140)})`);
    });
    await check("Develop start page on the daemon: degrades cleanly without a library", async () => {
      // The last photo is remembered within a page: a reloaded page opens the start page.
      await reload(page, "#develop");
      await page.waitFor("!!document.querySelector('section.module[data-module=develop] .page-head')", {what: "start page"});
      await page.waitFor("['rendered through cgo', 'failed'].includes(document.querySelector('[data-chart-badge]')?.textContent || '')", {timeout: 10000, what: "chart badge settled"});
      await page.waitFor("/cannot be listed/.test(document.querySelector('.dev-pick-grid')?.textContent || '')", {what: "photo list degrades"});
    });
    if (shots) await page.screenshot(join(shots, "develop-daemon.png"));
    await check("daemon pass: no exceptions, console errors or CSP violations", async () => {
      const p = await problemsOf(page);
      assert(!p.length, p.join("\n"));
      if (page.network.length) console.log(`       (${page.network.length} failed loads, expected while C3 has not landed: ${[...new Set(page.network.map((t) => t.replace(/^.*status of /, "")))].join("; ")})`);
    });
  }
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.stack || err.message}`);
} finally {
  if (browser) await browser.close();
  daemon.kill("SIGTERM");
  await new Promise((r) => { const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000); daemon.once("exit", () => { clearTimeout(t); r(); }); });
  rmSync(scratch, {recursive: true, force: true});
  clearTimeout(watchdog);
}

const round = (k, v) => (typeof v === "number" ? Number(v.toFixed(2)) : v);
if (report.drag) console.log(`develop smoke: drag budget ${JSON.stringify(report.drag, round)}`);
if (report.drag4x) console.log(`develop smoke: drag at 4× CPU throttling ${JSON.stringify(report.drag4x, round)}`);
console.log(`develop smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
