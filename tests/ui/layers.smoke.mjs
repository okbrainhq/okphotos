// tests/ui/layers.smoke.mjs - browser smoke pass for non-destructive selective Develop editing
// in headless Chromium via CDP (tests/ui/lib/cdp.mjs). No npm dependencies.
//
//   node tests/ui/layers.smoke.mjs [--daemon build/okphotosd | --static] [--only mock|daemon] [--chrome PATH] [--shots DIR]
//
// Runs two passes when a daemon binary is available:
//   1. ?mock=1  Full UI interaction pass on the in-browser mock (?mock=1&mock_persist=1), plus
//               visual/contrast/focus audit across three viewports.
//   2. ?mock=0  Real-daemon end-to-end pass with NO mock on an isolated scratch library seeded
//               with synthetic DNGs (tests/ui/seedlib): create brush layer via UI, paint, layer-only
//               exposure, masked vs unmasked pixels, hide/show, long UTF-8/emoji layer names + undo
//               autosave, reload persistence, and real JPEG export.
// When --static is passed or no daemon binary is present, runs the mock pass against static files.
import {spawn, execFileSync} from "node:child_process";
import http from "node:http";
import {mkdtempSync, rmSync, mkdirSync, existsSync, readFileSync, writeFileSync, readdirSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve, dirname, extname} from "node:path";
import {fileURLToPath} from "node:url";
import {launch, findChromium} from "./lib/cdp.mjs";
import {AUDIT, Daemon, findGo, REPO, scratchBase} from "./lib/e2.mjs";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC_DIR = resolve(here, "../../internal/server/static");
const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (
  a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1] && !all[i + 1].startsWith("--") ? all[i + 1] : "1"]] : acc
), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotosd");
const useStatic = Boolean(args.static) || !existsSync(daemonPath);
const chrome = args.chrome || findChromium();
const shots = args.shots ? resolve(args.shots) : null;
if (!chrome) {
  console.log("layers smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
if (shots) mkdirSync(shots, {recursive: true});

const CSP = "default-src 'none'; script-src 'self'; style-src 'self'; font-src 'self'; "
  + "connect-src 'self'; img-src 'self' blob:; form-action 'none'; frame-ancestors 'none'; base-uri 'none'";
const MIME = {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".svg": "image/svg+xml",
  ".woff2": "font/woff2",
  ".txt": "text/plain; charset=utf-8",
};

const freePort = () => new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const assert = (cond, msg) => { if (!cond) throw new Error(msg); };

async function startStaticServer(port) {
  const srv = http.createServer((req, res) => {
    const pathname = new URL(req.url, "http://127.0.0.1").pathname;
    let rel;
    if (pathname === "/" || pathname === "/index.html") rel = "index.html";
    else if (pathname.startsWith("/static/")) rel = pathname.slice("/static/".length);
    else {
      res.writeHead(404, {"Content-Type": "text/plain", "Content-Security-Policy": CSP});
      res.end("not found");
      return;
    }
    const full = resolve(STATIC_DIR, rel);
    if (!full.startsWith(STATIC_DIR) || !existsSync(full)) {
      res.writeHead(404, {"Content-Type": "text/plain", "Content-Security-Policy": CSP});
      res.end("not found");
      return;
    }
    const data = readFileSync(full);
    res.writeHead(200, {
      "Content-Type": MIME[extname(full)] || "application/octet-stream",
      "Content-Security-Policy": CSP,
      "Cache-Control": "no-store",
      "X-Content-Type-Options": "nosniff",
    });
    res.end(data);
  });
  await new Promise((r) => srv.listen(port, "127.0.0.1", r));
  return srv;
}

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

const scratch = useStatic ? null : mkdtempSync(join(tmpdir(), "okphotos-ui-layers-"));
let realScratch = null;
let realDaemon = null;
const port = await freePort();
let daemon = null;
let staticSrv = null;
let daemonLog = "";
let browser = null;
const base = `http://127.0.0.1:${port}`;

// JPEG dimensions from the SOF marker.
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

const watchdog = setTimeout(async () => {
  console.log("  FAIL harness: the pass took longer than 240 s");
  try { await browser?.close(); } catch { /* ignore */ }
  daemon?.kill("SIGKILL");
  try { await realDaemon?.kill(); } catch { /* ignore */ }
  staticSrv?.close();
  if (scratch) rmSync(scratch, {recursive: true, force: true});
  if (realScratch) rmSync(realScratch, {recursive: true, force: true});
  process.exit(1);
}, 240000);

try {
  if (useStatic) {
    staticSrv = await startStaticServer(port);
  } else {
    daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
    daemon.stdout.on("data", (d) => { daemonLog += d; });
    daemon.stderr.on("data", (d) => { daemonLog += d; });
    const end = Date.now() + 15000;
    for (;;) {
      try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
      if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
      await sleep(100);
    }
  }

  browser = await launch(chrome);
  const MOD = process.platform === "darwin" ? "Meta" : "Control";
  const problemsOf = (page) => page.eval("window.__csp || []").then((csp) => [...page.problems.map((p) => `${p.kind}: ${p.text}`), ...csp.map((c) => `csp: ${c}`)]);

  const mouse = (page, type, x, y, extra = {}) => page.send("Input.dispatchMouseEvent", {
    type, x, y, button: type === "mouseMoved" && !extra.buttons ? "none" : "left",
    buttons: type === "mouseReleased" ? 0 : (extra.buttons ?? (type === "mouseMoved" ? 0 : 1)),
    clickCount: type === "mouseMoved" ? 0 : 1, ...extra,
  });
  const rectOf = (page, selector, {scroll = true} = {}) => page.eval(`(() => { const n = document.querySelector(${JSON.stringify(selector)}); if (!n) return null; if (${scroll}) n.scrollIntoView({block: "center"}); const r = n.getBoundingClientRect(); return {x: r.x, y: r.y, w: r.width, h: r.height}; })()`);
  const reload = async (page, hash = null) => {
    await page.eval(`window.__old = true; ${hash ? `history.replaceState(null, "", ${JSON.stringify(hash)});` : ""} setTimeout(() => location.reload(), 0); true`);
    await page.waitFor("!window.__old && document.readyState === 'complete'", {timeout: 20000, what: "page reloaded"});
  };
  const st = (page) => page.eval("okDevelop.state");
  const waitIdle = (page, what = "renders idle") => page.waitFor("(() => { const s = okDevelop.state; return s && s.mode === 'edit' && document.querySelector('.dev-canvas')?.dataset.seq && s.renderBusy === false; })()", {what, timeout: 15000});
  const waitSaved = (page) => page.waitFor("okDevelop.state?.saveState === 'saved'", {what: "edit saved", timeout: 10000});

  // Converts developed coordinates (dx, dy) in [0, 1]² to page CSS coordinates over .dev-stage.
  async function devToPage(page, dx, dy) {
    const s = await st(page);
    const c = await rectOf(page, ".dev-stage", {scroll: false});
    const dpr = await page.eval("devicePixelRatio");
    const px = s.view.C.w / 2 + (dx - s.view.cx) * s.view.D.w * s.view.s;
    const py = s.view.C.h / 2 + (dy - s.view.cy) * s.view.D.h * s.view.s;
    return {x: c.x + px / dpr, y: c.y + py / dpr};
  }

  // Reads RGBA pixel from the rendered photo canvas at developed (dx, dy).
  async function canvasRgbAt(page, dx, dy) {
    return page.eval(`(() => {
      const s = okDevelop.state;
      const cv = document.querySelector('.dev-canvas');
      const px = Math.round(s.view.C.w / 2 + (${dx} - s.view.cx) * s.view.D.w * s.view.s);
      const py = Math.round(s.view.C.h / 2 + (${dy} - s.view.cy) * s.view.D.h * s.view.s);
      const d = cv.getContext('2d').getImageData(px, py, 1, 1).data;
      return [d[0], d[1], d[2]];
    })()`);
  }

  async function dragStroke(page, pts) {
    assert(pts.length >= 1, "need points");
    const p0 = await devToPage(page, pts[0][0], pts[0][1]);
    await mouse(page, "mouseMoved", p0.x, p0.y, {buttons: 0});
    await mouse(page, "mousePressed", p0.x, p0.y, {buttons: 1});
    for (let i = 1; i < pts.length; i++) {
      const pi = await devToPage(page, pts[i][0], pts[i][1]);
      await mouse(page, "mouseMoved", pi.x, pi.y, {buttons: 1});
      await sleep(12);
    }
    const last = await devToPage(page, pts.at(-1)[0], pts.at(-1)[1]);
    await mouse(page, "mouseReleased", last.x, last.y, {buttons: 0});
  }

  const runMock = !args.only || args.only === "mock";
  const runReal = !useStatic && (!args.only || args.only === "daemon");

  if (runMock) {
  const SEL = [175, 638, 1595];
  const url = `${base}/?mock=1&mock_speed=10&mock_persist=1#develop?id=175&ids=${SEL.join(",")}`;
  console.log(`layers smoke: ${useStatic ? "static" : "daemon"} mock pass (${url})`);
  const page = await browser.newPage();
  await page.goto(url);

  await check("default open selects global Base with 0 layers and old unlayered docs work", async () => {
    await page.waitFor("okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", {timeout: 20000, what: "first frame"});
    await page.waitFor("!!document.querySelector('.filmstrip-cell[data-id=\"175\"]')", {timeout: 10000});
    // Collapse initial Library multi-selection to single photo 175 for single-photo layer editing.
    await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
    await waitIdle(page);
    const s = await st(page);
    assert(s.selectedLayer === -1, `expected Base (-1), got ${s.selectedLayer}`);
    assert(!("layers" in s.canonical), "canonical omits empty layers");
    assert(await page.eval("document.querySelector('[data-layer-select=\"-1\"]').getAttribute('aria-current') === 'true'"), "Base row active");
    assert(await page.eval("document.querySelector('.layer-target-bar').hidden === true"), "target banner hidden on Base");
    assert(await page.eval("document.querySelector('[data-panel=crop] .crop-toggle').disabled === false"), "global panels unlocked on Base");
    // Baseline global edit stays on Base.
    await page.eval("okDevelop.instance.setParam('contrast', 10)");
    await waitIdle(page);
    const s2 = await st(page);
    assert(s2.params.contrast === 10 && !("layers" in s2.canonical), "Base edit stays global");
  });

  await check("create brush layer immediately paints: live cursor, overlay, continuous drag, dab, Size/Feather, erase, finish to see result", async () => {
    const beforeMasked = await canvasRgbAt(page, 0.25, 0.35);
    const beforeOutside = await canvasRgbAt(page, 0.82, 0.72);

    // Click "+ Brush" button -> creates Layer 1 and enters brush paint mode immediately.
    await page.click('[data-action="add-layer"]');
    await page.waitFor("okDevelop.state.tool === 'brush' && okDevelop.state.selectedLayer === 0 && okDevelop.state.maskOverlayVisible === true", {what: "brush paint active"});
    assert(await page.eval("document.querySelector('.brush-overlay')?.classList.contains('interactive')"), "overlay interactive");
    assert(await page.eval("!document.querySelector('.brush-box').hidden"), "brush drawer visible");

    // Move mouse over canvas -> live circular cursor appears with expected radius & inner feather ring.
    const hoverPt = await devToPage(page, 0.25, 0.35);
    await mouse(page, "mouseMoved", hoverPt.x, hoverPt.y, {buttons: 0});
    await page.waitFor("okDevelop.state.cursor?.visible === true", {what: "live circular cursor"});
    const c1 = (await st(page)).cursor;
    assert(c1.radiusPx > 5 && c1.innerRadiusPx < c1.radiusPx, `cursor rings ${JSON.stringify(c1)}`);

    // Resize brush with ']' key and verify live cursor grows.
    await page.press("]");
    await page.waitFor("okDevelop.state.brush.size > 0.11", {what: "larger brush"});
    const c2 = (await st(page)).cursor;
    assert(c2.radiusPx > c1.radiusPx, `cursor radius grew: ${c1.radiusPx} -> ${c2.radiusPx}`);

    // Adjust Feather slider to 0.6 and check inner ring updates.
    await page.eval("(() => { const i = document.querySelector('[data-brush-control=feather] input'); i.value = '60'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
    await page.waitFor("Math.abs(okDevelop.state.brush.feather - 0.6) < 1e-6", {what: "feather slider"});

    // Real pointer drag: continuous stroke in upper-left sky.
    await dragStroke(page, [[0.18, 0.35], [0.22, 0.35], [0.26, 0.35], [0.30, 0.35], [0.34, 0.35]]);
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.strokes?.length === 1", {what: "first paint stroke"});
    const st1 = (await st(page)).canonical.layers[0].strokes[0];
    assert(st1.erase === false && st1.points.length >= 2 && Math.abs(st1.feather - 0.6) < 1e-5, `stroke 1 ${JSON.stringify(st1)}`);

    // Real single dab click.
    await dragStroke(page, [[0.25, 0.45]]);
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.strokes?.length === 2", {what: "single dab stroke"});
    assert((await st(page)).canonical.layers[0].strokes[1].points.length === 1, "dab has 1 point");

    // Switch to Erase mode with 'X' and erase a strip through the dab.
    await page.press("x");
    await page.waitFor("okDevelop.state.brush.erase === true", {what: "erase mode"});
    await dragStroke(page, [[0.25, 0.45]]);
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.strokes?.length === 3", {what: "erase stroke"});
    assert((await st(page)).canonical.layers[0].strokes[2].erase === true, "erase flag true");
    await page.press("x"); // back to Paint

    // Finish painting ("Done" button) -> overlay hides so user sees clean result.
    await page.click('[data-action="finish-brush"]');
    await page.waitFor("okDevelop.state.tool === null && okDevelop.state.maskOverlayVisible === false", {what: "finished painting"});

    // Adjust Exposure on selected Layer 1 only; verify Base untouched AND masked pixel changes while outside pixel stays unchanged!
    await page.eval("(() => { const i = document.querySelector('.dev-slider[data-param=exposure] input'); i.value = '2.2'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.adjustments?.exposure === 2.2", {what: "layer exposure"});
    await waitIdle(page);
    const s = await st(page);
    assert(s.params.exposure === 0, `Base exposure leaked: ${s.params.exposure}`);
    assert(s.canonical.exposure === undefined, "Base canonical exposure untouched");
    const afterMasked = await canvasRgbAt(page, 0.25, 0.35);
    const afterOutside = await canvasRgbAt(page, 0.82, 0.72);
    assert(afterMasked[0] > beforeMasked[0] + 15, `masked pixel brightened: ${beforeMasked} -> ${afterMasked}`);
    assert(Math.abs(afterOutside[0] - beforeOutside[0]) <= 2 && Math.abs(afterOutside[2] - beforeOutside[2]) <= 2, `outside pixel unchanged: ${beforeOutside} -> ${afterOutside}`);
  });

  await check("local adjustment panels edit selected layer only (WB, tone, curve, presence, HSL); global-only controls locked", async () => {
    // Check WB dropdown shows "Inherit (Base)" on a layer, and changing WB Temp sets custom on layer only.
    assert(await page.eval("document.querySelector('select[data-param=\"wb.mode\"] option[value=\"as_shot\"]').textContent.includes('Inherit')"), "as_shot labeled Inherit");
    await page.eval("okDevelop.instance.setParam('wb.temp', 7400)");
    await page.eval("okDevelop.instance.setParam('highlights', -35)");
    await page.eval("okDevelop.instance.setParam('shadows', 40)");
    await page.eval("okDevelop.instance.setParam('whites', 15)");
    await page.eval("okDevelop.instance.setParam('blacks', -10)");
    await page.eval("okDevelop.instance.setParam('texture', 30)");
    await page.eval("okDevelop.instance.setParam('clarity', -15)");
    await page.eval("okDevelop.instance.setParam('dehaze', 20)");
    await page.eval("okDevelop.instance.setParam('vibrance', 25)");
    await page.eval("okDevelop.instance.setParam('saturation', -20)");
    await page.eval("okDevelop.instance.setParam('curve.rgb', [[0, 0], [0.5, 0.62], [1, 1]])");
    await page.eval("okDevelop.instance.setParam('hsl.s', 30, {index: 5})");
    await waitIdle(page);

    const s = await st(page);
    const adj = s.canonical.layers[0].adjustments;
    assert(adj.wb?.mode === "custom" && adj.wb.temp === 7400, `layer wb ${JSON.stringify(adj.wb)}`);
    assert(adj.highlights === -35 && adj.shadows === 40 && adj.whites === 15 && adj.blacks === -10, "layer tone");
    assert(adj.texture === 30 && adj.clarity === -15 && adj.dehaze === 20, "layer presence texture/clarity/dehaze");
    assert(adj.vibrance === 25 && adj.saturation === -20, "layer color vibrance/saturation");
    assert(adj.curve?.rgb?.length === 3, "layer curve");
    assert(adj.hsl?.s?.[5] === 30, "layer hsl");
    assert(!("v" in adj), "no v in layer adjustments");
    assert(s.params.wb.mode === "as_shot" && s.params.highlights === 0 && s.params.texture === 0 && s.params.clarity === 0 && s.params.dehaze === 0 && s.params.vibrance === 0 && s.params.hsl.s[5] === 0, "Base adjustments completely untouched");

    // Global-only controls (Profile, Crop, Lens, Detail) are clearly marked Global and disabled while Layer 1 is selected!
    for (const panelId of ["crop", "lens", "detail"]) {
      const info = await page.eval(`(() => {
        const det = document.querySelector('[data-panel="${panelId}"]');
        return {
          locked: det.classList.contains('global-locked'),
          pillVisible: !det.querySelector('.global-pill').hidden,
          lockBarVisible: !det.querySelector('.global-lock-bar').hidden,
          resetDisabled: det.querySelector('[data-panel-reset="${panelId}"]').disabled,
        };
      })()`);
      assert(info.locked && info.pillVisible && info.lockBarVisible && info.resetDisabled, `panel ${panelId} lock state ${JSON.stringify(info)}`);
    }
    assert(await page.eval("!document.querySelector('[data-global-lock=profile]').hidden"), "profile lock visible");
    assert(await page.eval("document.querySelector('.dev-slider[data-param=\"sharpen.amount\"] input').disabled === true"), "sharpening locked on layer");
    assert(await page.eval("document.querySelector('.dev-slider[data-param=\"crop.angle\"] input').disabled === true"), "straighten locked on layer");

    // Pressing 'R' while on a layer does NOT accidentally open Crop on Base; shows info toast instead.
    await page.eval("document.activeElement?.blur()");
    await page.press("r");
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Crop is global/.test(t.textContent))", {what: "global crop toast"});
    assert((await st(page)).tool === null && (await st(page)).selectedLayer === 0, "did not accidentally edit Base");
  });

  await check("multiple layers, re-edit mask, hide/show, rename (with UTF-8 validation) and delete", async () => {
    // Add Layer 2 and paint a stroke on the right side.
    await page.click('[data-action="add-layer"]');
    await page.waitFor("okDevelop.state.selectedLayer === 1 && okDevelop.state.tool === 'brush'", {what: "Layer 2 active"});
    await dragStroke(page, [[0.72, 0.35], [0.80, 0.35]]);
    await page.waitFor("okDevelop.state.canonical.layers?.[1]?.strokes?.length === 1", {what: "Layer 2 stroke"});
    await page.press("Enter"); // finish painting with Enter
    await page.waitFor("okDevelop.state.tool === null", {what: "Enter finished painting"});
    await page.eval("okDevelop.instance.setParam('exposure', -1.8)");
    await waitIdle(page);

    // Switch back to Layer 1 -> panels show Layer 1's exposure (2.2), not Layer 2's (-1.8)!
    await page.click('[data-layer-select="0"]');
    await page.waitFor("okDevelop.state.selectedLayer === 0", {what: "Layer 1 selected"});
    assert(await page.eval("document.querySelector('.dev-slider[data-param=exposure]').get() === 2.2"), "panel shows Layer 1 exposure");

    // Re-edit mask on Layer 1 -> opens brush with overlay showing existing strokes, add another stroke, Esc finishes.
    await page.click('[data-action="edit-mask"]');
    await page.waitFor("okDevelop.state.tool === 'brush' && okDevelop.state.maskOverlayVisible === true", {what: "re-edit mask"});
    await dragStroke(page, [[0.18, 0.25], [0.28, 0.25]]);
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.strokes?.length === 4", {what: "added stroke during re-edit"});
    await page.press("Escape");
    await page.waitFor("okDevelop.state.tool === null && okDevelop.state.maskOverlayVisible === false", {what: "Esc finished re-edit"});

    // Hide Layer 1 -> visible becomes false and rendered pixel reverts to Base!
    const litPixel = await canvasRgbAt(page, 0.25, 0.35);
    await page.click('[data-layer-visible="0"]');
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.visible === false", {what: "Layer 1 hidden"});
    await waitIdle(page);
    const hiddenPixel = await canvasRgbAt(page, 0.25, 0.35);
    assert(hiddenPixel[0] < litPixel[0] - 10, `hiding layer reverted masked pixel: ${litPixel} -> ${hiddenPixel}`);
    // Show Layer 1 again.
    await page.click('[data-layer-visible="0"]');
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.visible === true", {what: "Layer 1 shown"});
    await waitIdle(page);

    // Rename Layer 1 (reject >63 UTF-8 bytes, then accept valid UTF-8 name).
    await page.click('[data-action="rename-layer"]');
    await page.waitFor("!!document.querySelector('dialog[open] input')", {what: "rename dialog"});
    await page.eval("(() => { const i = document.querySelector('dialog[open] input'); i.value = '空'.repeat(22); i.dispatchEvent(new Event('input', {bubbles: true})); })()");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog[open] .dialog-error').hidden", {what: "63-byte UTF-8 validation error"});
    await page.eval("(() => { const i = document.querySelector('dialog[open] input'); i.value = 'Sky glow ☀'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog[open]') && okDevelop.state.canonical.layers?.[0]?.name === 'Sky glow ☀'", {what: "renamed layer"});

    // Delete Layer 2 and verify Undo brings it back cleanly!
    await page.click('[data-layer-select="1"]');
    await page.waitFor("okDevelop.state.selectedLayer === 1");
    await page.click('[data-action="delete-layer"]');
    await page.waitFor("okDevelop.state.canonical.layers?.length === 1", {what: "Layer 2 deleted"});
    await page.eval("document.activeElement?.blur()");
    await page.press("z", {mods: [MOD]});
    await page.waitFor("okDevelop.state.canonical.layers?.length === 2", {what: "Undo restored Layer 2"});
    await page.press("z", {mods: [MOD, "Shift"]});
    await page.waitFor("okDevelop.state.canonical.layers?.length === 1", {what: "Redo re-deleted Layer 2"});
  });

  await check("undo/redo per stroke, zoom/pan preservation, and crop/straighten/rotate/flip alignment", async () => {
    await page.click('[data-layer-select="0"]');
    await page.click('[data-action="edit-mask"]');
    await page.waitFor("okDevelop.state.tool === 'brush'");

    // Zoom to 1:1 with Z while painting, pan with Space+drag, and paint a stroke while zoomed!
    await page.press("z");
    await page.waitFor("okDevelop.state.view.mode === '1:1' && okDevelop.state.view.s === 1", {what: "1:1 zoom during brush"});
    const cx0 = (await st(page)).view.cx;
    const stage = await rectOf(page, ".dev-stage", {scroll: false});
    await page.send("Input.dispatchKeyEvent", {type: "rawKeyDown", key: " ", code: "Space", windowsVirtualKeyCode: 32, nativeVirtualKeyCode: 32});
    await mouse(page, "mousePressed", stage.x + stage.w / 2, stage.y + stage.h / 2, {buttons: 1});
    for (let i = 1; i <= 4; i++) {
      await mouse(page, "mouseMoved", stage.x + stage.w / 2 + 30 * i, stage.y + stage.h / 2, {buttons: 1});
      await sleep(10);
    }
    await mouse(page, "mouseReleased", stage.x + stage.w / 2 + 120, stage.y + stage.h / 2, {buttons: 0});
    await page.send("Input.dispatchKeyEvent", {type: "keyUp", key: " ", code: "Space", windowsVirtualKeyCode: 32, nativeVirtualKeyCode: 32});
    await page.waitFor(`okDevelop.state.view.cx < ${cx0}`, {what: "Space+drag panned while in brush mode"});

    // Paint two individual strokes, then verify per-stroke Undo and Redo!
    const countBefore = (await st(page)).canonical.layers[0].strokes.length;
    await mouse(page, "mousePressed", stage.x + stage.w * 0.45, stage.y + stage.h * 0.45, {buttons: 1});
    await mouse(page, "mouseReleased", stage.x + stage.w * 0.45, stage.y + stage.h * 0.45, {buttons: 0});
    await page.waitFor(`okDevelop.state.canonical.layers[0].strokes.length === ${countBefore + 1}`, {what: "zoomed stroke A"});
    await mouse(page, "mousePressed", stage.x + stage.w * 0.55, stage.y + stage.h * 0.55, {buttons: 1});
    await mouse(page, "mouseReleased", stage.x + stage.w * 0.55, stage.y + stage.h * 0.55, {buttons: 0});
    await page.waitFor(`okDevelop.state.canonical.layers[0].strokes.length === ${countBefore + 2}`, {what: "zoomed stroke B"});

    // Undo stroke B only (stroke A stays, still in brush mode!).
    await page.eval("document.activeElement?.blur()");
    await page.press("z", {mods: [MOD]});
    await page.waitFor(`okDevelop.state.canonical.layers[0].strokes.length === ${countBefore + 1}`, {what: "undo stroke B"});
    assert((await st(page)).tool === "brush", "remained in brush mode after per-stroke undo");
    await page.press("z", {mods: [MOD]});
    await page.waitFor(`okDevelop.state.canonical.layers[0].strokes.length === ${countBefore}`, {what: "undo stroke A"});
    await page.press("z", {mods: [MOD, "Shift"]});
    await page.waitFor(`okDevelop.state.canonical.layers[0].strokes.length === ${countBefore + 1}`, {what: "redo stroke A"});

    // Return to fit & finish brush.
    await page.press("z");
    await page.waitFor("okDevelop.state.view.mode === 'fit'", {what: "fit zoom"});
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null");

    // Switch to Base using the "Edit Base" button in Crop panel -> apply Crop + Straighten + Rotate + Flip!
    await page.click('[data-panel="crop"] [data-action="switch-base"]');
    await page.waitFor("okDevelop.state.selectedLayer === -1", {what: "switched to Base"});
    await page.press("r");
    await page.waitFor("okDevelop.state.tool === 'crop'");
    await page.eval("(() => { const i = document.querySelector('.dev-slider[data-param=\"crop.angle\"] input'); i.value = '10'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null && okDevelop.state.params.crop.angle === 10", {what: "committed straighten"});
    await page.click(".crop-rotr");
    await page.waitFor("okDevelop.state.params.rotate === 90", {what: "rotated 90"});
    await page.click(".crop-flip");
    await page.waitFor("okDevelop.state.params.flip_h === true", {what: "flipped horizontally"});
    await waitIdle(page);

    // Re-edit layer mask after crop+straighten+rotate+flip and paint at developed (0.5, 0.5) ->
    // verify stored upright coordinates match exact developedToUpright(0.5, 0.5)!
    await page.click('[data-layer-select="0"]');
    await page.click('[data-action="edit-mask"]');
    await page.waitFor("okDevelop.state.tool === 'brush'");
    const prevN = (await st(page)).canonical.layers[0].strokes.length;
    await dragStroke(page, [[0.5, 0.5]]);
    await page.waitFor(`okDevelop.state.canonical.layers[0].strokes.length === ${prevN + 1}`, {what: "aligned dab after geometry"});
    const s = await st(page);
    const dab = s.canonical.layers[0].strokes.at(-1).points[0];
    const cx = s.params.crop.x + s.params.crop.w / 2;
    const cy = s.params.crop.y + s.params.crop.h / 2;
    assert(Math.abs(dab[0] - cx) < 0.015 && Math.abs(dab[1] - cy) < 0.015, `aligned center dab ${dab} vs crop center [${cx}, ${cy}]`);
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null");
  });

  await check("before/after, photo-local copy/paste/sync/presets, autosave, reopen and reload", async () => {
    // Before/after hides layers & global edits while keeping geometry.
    await page.eval("document.activeElement?.blur()");
    await page.press("\\");
    await page.waitFor("okDevelop.state.before === true", {what: "before on"});
    await page.waitFor("okDevelop.requests.at(-1)?.body.params.layers === undefined && okDevelop.requests.at(-1)?.body.params.rotate === 90", {what: "before omits layers, keeps geometry"});
    await page.press("\\");
    await page.waitFor("okDevelop.state.before === false", {what: "before off"});

    // Save preset from photo with layers -> preset omits layers.
    await page.press("n", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.preset-dialog[open]')");
    assert(await page.eval("document.querySelector('dialog.preset-dialog .dialog-note')?.textContent.includes('photo-local')"), "preset dialog notes photo-local layers");
    await page.type("No layers preset");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog.preset-dialog[open]')");
    const presets = await page.eval("okphotosMock.fetch('/api/presets').then((r) => r.json())");
    const pr = presets.presets.find((x) => x.name === "No layers preset");
    assert(pr && !("layers" in pr.params), `preset must not store layers: ${JSON.stringify(pr)}`);

    // Copy settings from photo 175 -> clipboard omits layers.
    await page.press("c", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.copy-dialog[open]')");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("!document.querySelector('dialog.copy-dialog[open]') && !!okDevelop.state.clipboard");
    assert(!("layers" in (await st(page)).clipboard.params), "clipboard omits layers");

    // Save photo 175, switch to photo 638, create a target layer on 638, paste from 175 -> 638 keeps its own layer!
    await waitSaved(page);
    await page.press("ArrowRight");
    await page.waitFor("okDevelop.state.id === 638 && okDevelop.state.mode === 'edit'", {what: "photo 638"});
    await waitIdle(page);
    await page.click('[data-action="add-layer"]');
    await page.waitFor("okDevelop.state.tool === 'brush'");
    await dragStroke(page, [[0.5, 0.5]]);
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.strokes?.length === 1");
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null");
    await page.eval("document.activeElement?.blur()");
    await page.press("v", {mods: [MOD, "Shift"]});
    await page.waitFor("okDevelop.state.params.contrast === 10", {what: "pasted Base contrast"});
    const s638 = await st(page);
    assert(s638.canonical.layers?.length === 1 && s638.canonical.layers[0].name === "Layer 1", `target layer preserved on paste: ${JSON.stringify(s638.canonical.layers)}`);
    await waitSaved(page);

    // Return to photo 175 and full page reload -> layers persist cleanly and Base is selected by default!
    await page.press("ArrowLeft");
    await page.waitFor("okDevelop.state.id === 175 && okDevelop.state.mode === 'edit'", {what: "back to photo 175"});
    await waitIdle(page);
    const beforeReload = (await st(page)).canonical;
    assert(beforeReload.layers?.length === 1 && beforeReload.layers[0].name === "Sky glow ☀", `reopened 175 layers: ${JSON.stringify(beforeReload.layers)}`);
    assert((await st(page)).selectedLayer === -1, "Base selected by default on reopen");

    await reload(page);
    await page.waitFor("okDevelop.state?.id === 175 && okDevelop.state.mode === 'edit'", {timeout: 20000, what: "reloaded photo 175"});
    await page.waitFor("!!document.querySelector('.filmstrip-cell[data-id=\"175\"]')", {timeout: 10000});
    await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
    await waitIdle(page);
    const afterReload = await st(page);
    assert(afterReload.selectedLayer === -1, "Base selected by default after reload");
    assert(JSON.stringify(afterReload.canonical) === JSON.stringify(beforeReload), `reload roundtrip mismatch:\n${JSON.stringify(afterReload.canonical)}\nvs\n${JSON.stringify(beforeReload)}`);
    // Selecting saved layer restores its local adjustments in panels!
    await page.click('[data-layer-select="0"]');
    await page.waitFor("okDevelop.state.selectedLayer === 0");
    assert(await page.eval("document.querySelector('.dev-slider[data-param=exposure]').get() === 2.2"), "reloaded layer exposure restored");

    // Select all 3 photos (Mod+A) and Sync from 175 (which has "Sky glow ☀") to [638, 1595]: 638 keeps its own "Layer 1", 1595 gets no layers!
    await page.eval("document.activeElement?.blur()");
    await page.press("a", {mods: [MOD]});
    await page.waitFor("okDevelop.state.selection.length === 3 && okDevelop.state.multiDisabled === true");
    await page.press("s", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')");
    assert(await page.eval("document.querySelector('dialog.sync-dialog .dialog-note')?.textContent.includes('photo-local')"), "sync dialog notes photo-local layers");
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=tone]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied|No photos updated/.test(t.textContent))", {what: "sync toast"});
    const e638 = await page.eval("okphotosMock.fetch('/api/assets/638/edit').then((r) => r.json())");
    const e1595 = await page.eval("okphotosMock.fetch('/api/assets/1595/edit').then((r) => r.json())");
    assert(e638.params?.layers?.length === 1 && e638.params.layers[0].name === "Layer 1", `sync preserved 638 layer: ${JSON.stringify(e638.params)}`);
    assert(!("layers" in (e1595.params || {})), `sync did not copy layers to 1595: ${JSON.stringify(e1595.params)}`);
    // Collapse back to single photo 175 for the 8-layer limit test.
    await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled");
  });

  await check("graceful 8-layer max limit in UI and cheat sheet lists new brush shortcuts", async () => {
    // Photo 175 currently has 1 layer; add 7 more to hit the 8-layer maximum.
    for (let k = 2; k <= 8; k++) {
      await page.click('[data-action="add-layer"]');
      await page.waitFor(`okDevelop.state.canonical.layers?.length === ${k}`, {what: `layer ${k} added`});
    }
    assert(await page.eval("document.querySelector('[data-action=\"add-layer\"]').disabled === true"), "Add Brush button disabled at 8 layers");
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null");
    // Delete the 7 extra layers via Undo so photo 175 stays clean with its 1 layer.
    await page.eval("document.activeElement?.blur()");
    for (let k = 0; k < 7; k++) await page.press("z", {mods: [MOD]});
    await page.waitFor("okDevelop.state.canonical.layers?.length === 1", {what: "undid 7 extra layers"});
    assert(await page.eval("document.querySelector('[data-action=\"add-layer\"]').disabled === false"), "Add Brush button re-enabled");

    // Cheat sheet lists brush shortcuts alongside existing Develop keys.
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
    const text = await page.eval("[...document.querySelectorAll('dialog.cheat-dialog .keys-section')].find((s) => s.querySelector('h3').textContent.startsWith('Develop')).textContent");
    for (const want of ["Before and after", "Crop tool", "Brush layer", "Show or hide mask overlay"]) {
      assert(text.includes(want), `cheat sheet lacks ${want}`);
    }
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog.cheat-dialog[open]')");
  });

  await check("visual, contrast, focus and layout audit across 1280×800, 1920×1080 and narrow 900×640 with layers & brush drawer open", async () => {
    await page.eval(AUDIT);
    await page.click('[data-layer-select="0"]');
    // Open brush drawer so we audit BOTH layers list, brush controls, target banner, AND locked global panels!
    await page.click('[data-action="edit-mask"]');
    await page.waitFor("okDevelop.state.tool === 'brush'");

    for (const sz of [{w: 1280, h: 800, id: "1280"}, {w: 1920, h: 1080, id: "1920"}, {w: 900, h: 640, id: "narrow"}]) {
      await page.setViewport(sz.w, sz.h);
      await sleep(250);
      if (shots) await page.screenshot(join(shots, `layers-brush-${sz.id}.png`));
      const a = await page.eval("window.__e2.audit('#main', {ellipsis: false})");
      const top = await page.eval("window.__e2.audit('header.app-topbar')");
      const issues = [...a.issues, ...top.issues];
      assert(!issues.length, `layout/contrast issues at ${sz.id}:\n${issues.map((i) => `${i.kind}: ${i.at} ${i.what} – ${i.detail}`).slice(0, 10).join("\n")}`);
      if (sz.id === "1280") {
        await page.eval("document.querySelector('#dev-panel-layers summary')?.focus(); true");
        const focusBad = [];
        for (let k = 0; k < 14; k++) {
          await page.press("Tab");
          const f = await page.eval("window.__e2.focusInfo()");
          if (f.tag && (!f.onScreen || f.hidden || !f.ring)) focusBad.push(f);
        }
        await page.eval("document.activeElement?.blur?.(); true");
        assert(!focusBad.length, `focus ring issues in layers panel: ${JSON.stringify(focusBad)}`);
      }
    }
    await page.eval("document.activeElement?.blur?.(); true");
    await page.press("Enter");
    await page.waitFor("okDevelop.state.tool === null");
    if (shots) {
      await page.setViewport(1280, 800);
      await sleep(200);
      await page.screenshot(join(shots, "layers-selected-1280.png"));
    }
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const p = await problemsOf(page);
    assert(!p.length, p.join("\n"));
  });

  await page.close();
  }

  // ---- real-daemon pass (?mock=0, synthetic DNGs, NO mock) ------------------------------------
  if (runReal) {
    const go = findGo();
    if (!go) {
      console.log("layers smoke: SKIPPED real-daemon pass (no Go toolchain for tests/ui/seedlib)");
    } else {
      const sb = scratchBase();
      mkdirSync(sb, {recursive: true});
      realScratch = mkdtempSync(join(sb, "okphotos-ui-layers-real-"));
      const seedBin = join(realScratch, "seedlib");
      const cgoEnv = {
        ...process.env,
        CGO_ENABLED: "1",
        CGO_CFLAGS: process.env.CGO_CFLAGS || `-g -O2 -I${join(REPO, "core", "include")}`,
        CGO_LDFLAGS: process.env.CGO_LDFLAGS || `-L${join(REPO, "build")}${process.platform === "darwin" ? " -framework Metal -framework Foundation" : ""}`,
      };
      execFileSync(go, ["build", "-o", seedBin, "./tests/ui/seedlib"], {cwd: REPO, env: cgoEnv, stdio: ["ignore", "pipe", "pipe"]});
      const rState = join(realScratch, "state");
      const rCache = join(realScratch, "cache");
      mkdirSync(rState, {recursive: true});
      execFileSync(seedBin, ["-state", rState, "-cache", rCache, "-assets", "6", "-seed", "7"], {stdio: ["ignore", "pipe", "pipe"]});
      writeFileSync(join(rState, "config.json"), JSON.stringify({
        version: 1,
        roots: {working: null, picked: null, backup: null},
        settings: {
          apply: {policy: "manual", at: "02:00", idle_minutes: 15},
          auto_demote: false,
          verify: "hash",
          transfers_per_root: 2,
          watchdog_seconds: 30,
          cache: {
            originals_cap_bytes: 500000000,
            previews_cap_bytes: 1000000000,
            embedded_cap_bytes: 0,
            proxies_cap_bytes: 1000000000,
            inbox_min_free_bytes: 1073741824,
          },
          backup: {schedule: {mode: "daily", at: "03:00"}, retention: {daily: 7, weekly: 4, monthly: 12}},
          deep_verify: {mode: "off", at: "01:00", slice_minutes: 60},
        },
      }));
      realDaemon = new Daemon(daemonPath, {state: rState, cache: rCache, port: await freePort()});
      await realDaemon.start();

      const statusRes = await realDaemon.api("GET", "/api/status");
      const caps = statusRes.data?.core?.caps || [];
      const listRes = await realDaemon.api("GET", "/api/assets?kind=raw&sort=name:asc&limit=20");
      const raw = (listRes.data?.items || []).find((a) => a.develop?.ok !== false);
      assert(raw, `no developable synthetic RAW found: ${JSON.stringify(listRes.data)}`);

      const realUrl = `${realDaemon.base}/?mock=0#develop?id=${raw.id}`;
      console.log(`layers smoke: real-daemon pass (${realUrl})`);
      const rpage = await browser.newPage();
      const failedReqs = [];
      await rpage.send("Network.enable", {});
      rpage.onEvent((msg) => {
        if (msg.method === "Network.responseReceived") {
          const r = msg.params.response;
          if (r.status >= 400) failedReqs.push({url: r.url.replace(/^https?:\/\/[^/]+/, ""), status: r.status});
        } else if (msg.method === "Network.loadingFailed" && !msg.params.canceled) {
          failedReqs.push({url: msg.params.requestId, status: 0, error: msg.params.errorText});
        }
      });
      await rpage.goto(realUrl);

      let baseMasked = null;
      let baseUnmasked = null;

      await check("real daemon: create brush layer via UI, paint, change layer-only exposure, verify masked vs unmasked pixels", async () => {
        await rpage.waitFor("document.documentElement.dataset.backend === 'real' && okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", {timeout: 25000, what: "real daemon first frame"});
        await waitIdle(rpage);
        // Synthetic DNG bottom half (y >= 0.5) is a smooth grey ramp from dark (left) to bright (right).
        baseMasked = await canvasRgbAt(rpage, 0.25, 0.75);
        baseUnmasked = await canvasRgbAt(rpage, 0.75, 0.75);
        assert(baseMasked[0] > 10 && baseMasked[0] < 180, `unexpected baseline masked grey ${baseMasked}`);

        await rpage.click('[data-action="add-layer"]');
        await rpage.waitFor("okDevelop.state.tool === 'brush' && okDevelop.state.selectedLayer === 0", {what: "real brush layer created"});
        await dragStroke(rpage, [[0.20, 0.75], [0.25, 0.75], [0.30, 0.75]]);
        await rpage.waitFor("okDevelop.state.canonical.layers?.[0]?.strokes?.length === 1", {what: "real brush stroke recorded"});
        await rpage.click('[data-action="finish-brush"]');
        await rpage.waitFor("okDevelop.state.tool === null && okDevelop.state.maskOverlayVisible === false", {what: "finished real brush"});

        await rpage.eval("(() => { const i = document.querySelector('.dev-slider[data-param=exposure] input'); i.value = '2'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
        await rpage.waitFor("okDevelop.state.canonical.layers?.[0]?.adjustments?.exposure === 2", {what: "layer exposure set"});
        await waitIdle(rpage);

        const s = await st(rpage);
        assert(s.params.exposure === 0 && s.canonical.exposure === undefined, `Base exposure leaked: ${JSON.stringify(s.canonical)}`);
        const litMasked = await canvasRgbAt(rpage, 0.25, 0.75);
        const litUnmasked = await canvasRgbAt(rpage, 0.75, 0.75);
        assert(litMasked[0] > baseMasked[0] + 25 && litMasked[1] > baseMasked[1] + 25 && litMasked[2] > baseMasked[2] + 25,
          `real masked pixel did not brighten: ${baseMasked} -> ${litMasked}`);
        assert(Math.abs(litUnmasked[0] - baseUnmasked[0]) <= 2 && Math.abs(litUnmasked[1] - baseUnmasked[1]) <= 2 && Math.abs(litUnmasked[2] - baseUnmasked[2]) <= 2,
          `real unmasked pixel changed: ${baseUnmasked} -> ${litUnmasked}`);
      });

      await check("real daemon: hide and show brush layer toggles rendered masked pixels", async () => {
        await rpage.click('[data-layer-visible="0"]');
        await rpage.waitFor("okDevelop.state.canonical.layers?.[0]?.visible === false", {what: "layer hidden"});
        await waitIdle(rpage);
        const hiddenPx = await canvasRgbAt(rpage, 0.25, 0.75);
        assert(Math.abs(hiddenPx[0] - baseMasked[0]) <= 2 && Math.abs(hiddenPx[1] - baseMasked[1]) <= 2,
          `hidden layer did not revert to Base: ${hiddenPx} vs ${baseMasked}`);

        await rpage.click('[data-layer-visible="0"]');
        await rpage.waitFor("okDevelop.state.canonical.layers?.[0]?.visible === true", {what: "layer shown"});
        await waitIdle(rpage);
        const shownPx = await canvasRgbAt(rpage, 0.25, 0.75);
        assert(shownPx[0] > baseMasked[0] + 25, `re-shown layer did not brighten: ${baseMasked} -> ${shownPx}`);
      });

      await check("real daemon: long/emoji layer names and undo/redo autosave without save errors", async () => {
        const emojiBoundary = "a".repeat(45) + "🎨"; // "Rename layer: " + name = 60 code points / 61 UTF-16 units
        const maxBytesName = "L".repeat(63);         // 63 UTF-8 bytes (> 60-rune edit label cap)

        const renameTo = async (name) => {
          await rpage.click('[data-action="rename-layer"]');
          await rpage.waitFor("!!document.querySelector('dialog[open] input')", {what: "rename dialog"});
          await rpage.eval(`(() => { const i = document.querySelector('dialog[open] input'); i.value = ${JSON.stringify(name)}; i.dispatchEvent(new Event('input', {bubbles: true})); })()`);
          await rpage.press("Enter");
          await rpage.waitFor(`!document.querySelector('dialog[open]') && okDevelop.state.canonical.layers?.[0]?.name === ${JSON.stringify(name)}`, {what: `renamed to ${name.slice(0, 20)}`});
          await waitSaved(rpage);
        };

        await renameTo(emojiBoundary);
        await renameTo(maxBytesName);

        // Undo back to emojiBoundary, then back to Layer 1, then Redo to emojiBoundary — each must save cleanly.
        await rpage.eval("document.activeElement?.blur()");
        await rpage.press("z", {mods: [MOD]});
        await rpage.waitFor(`okDevelop.state.canonical.layers?.[0]?.name === ${JSON.stringify(emojiBoundary)}`, {what: "undo to emoji name"});
        await waitSaved(rpage);
        await rpage.press("z", {mods: [MOD]});
        await rpage.waitFor("okDevelop.state.canonical.layers?.[0]?.name === 'Layer 1'", {what: "undo to Layer 1"});
        await waitSaved(rpage);
        await rpage.press("z", {mods: [MOD, "Shift"]});
        await rpage.waitFor(`okDevelop.state.canonical.layers?.[0]?.name === ${JSON.stringify(emojiBoundary)}`, {what: "redo to emoji name"});
        await waitSaved(rpage);

        const saveErrors = await rpage.eval("okDevelop.errors.filter((e) => e.where === 'save')");
        assert(saveErrors.length === 0, `save errors on layer names/undo: ${JSON.stringify(saveErrors)}`);
        const stored = await realDaemon.api("GET", `/api/assets/${raw.id}/edit`);
        assert(stored.status === 200 && stored.data.params?.layers?.[0]?.name === emojiBoundary, `stored edit mismatch: ${JSON.stringify(stored.data)}`);
        const hist = await realDaemon.api("GET", `/api/assets/${raw.id}/edit/history`);
        assert(hist.status === 200 && hist.data.items.length >= 4, `edit history missing: ${JSON.stringify(hist.data)}`);
      });

      await check("real daemon: autosave + reopen (reload) persists layers and masked rendering", async () => {
        await waitSaved(rpage);
        const beforeReload = (await st(rpage)).canonical;
        await reload(rpage);
        await rpage.waitFor(`document.documentElement.dataset.backend === 'real' && okDevelop.state?.id === ${raw.id} && okDevelop.state.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1`, {timeout: 25000, what: "reopened real photo"});
        await waitIdle(rpage);
        const afterReload = await st(rpage);
        assert(afterReload.selectedLayer === -1, `expected Base (-1) after reopen, got ${afterReload.selectedLayer}`);
        assert(JSON.stringify(afterReload.canonical) === JSON.stringify(beforeReload),
          `real reload mismatch:\n${JSON.stringify(afterReload.canonical)}\nvs\n${JSON.stringify(beforeReload)}`);
        const reopenedMasked = await canvasRgbAt(rpage, 0.25, 0.75);
        const reopenedUnmasked = await canvasRgbAt(rpage, 0.75, 0.75);
        assert(reopenedMasked[0] > baseMasked[0] + 25, `reopened masked pixel not brightened: ${baseMasked} -> ${reopenedMasked}`);
        assert(Math.abs(reopenedUnmasked[0] - baseUnmasked[0]) <= 2, `reopened unmasked pixel drifted: ${baseUnmasked} -> ${reopenedUnmasked}`);
        await rpage.click('[data-layer-select="0"]');
        await rpage.waitFor("okDevelop.state.selectedLayer === 0");
        assert(await rpage.eval("document.querySelector('.dev-slider[data-param=exposure]').get() === 2"), "reopened layer exposure restored");
      });

      await check("real daemon: export with saved brush layer writes a valid JPEG", async () => {
        if (!caps.includes("jpeg")) return;
        const exportDir = join(realScratch, "export");
        mkdirSync(exportDir, {recursive: true});
        await rpage.eval("document.activeElement?.blur()");
        await rpage.press("E", {mods: [MOD, "Shift"]});
        await rpage.waitFor("document.querySelector('dialog.exp-dialog[open]')?.dataset.phase === 'form'", {timeout: 15000, what: "export dialog"});
        await rpage.eval(`(() => { const set = (sel, v) => { const n = document.querySelector('dialog.exp-dialog[open] ' + sel); n.value = v; n.dispatchEvent(new Event('input', {bubbles: true})); n.dispatchEvent(new Event('change', {bubbles: true})); };
          set('.exp-dest', ${JSON.stringify(exportDir)}); set('.exp-field[data-field=format] select', 'jpeg'); set('.exp-quality', '90'); set('.exp-field[data-field=size] select', 'long_edge'); set('.exp-long-edge', '600'); return true; })()`);
        await rpage.press("Enter", {mods: [MOD]});
        await rpage.waitFor("document.querySelector('dialog.exp-dialog[open]')?.dataset.phase === 'result'", {timeout: 60000, what: "export done"});
        const files = readdirSync(exportDir).filter((f) => /\.jpe?g$/i.test(f));
        assert(files.length === 1, `exported files: ${files}`);
        const size = jpegSize(readFileSync(join(exportDir, files[0])));
        assert(size && Math.max(size.w, size.h) === 600, `exported JPEG size: ${JSON.stringify(size)}`);
        await rpage.press("Escape");
        await rpage.waitFor("!document.querySelector('dialog[open]')");
      });

      await check("real daemon: no exceptions, console errors, CSP violations or unexpected HTTP errors", async () => {
        const p = await problemsOf(rpage);
        const bad = failedReqs.filter((f) => !(/^\/img\/(thumb|preview)\//.test(f.url) && f.status === 503));
        assert(!p.length && !bad.length, [...p, ...bad.map((f) => `http ${f.status || f.error} ${f.url}`)].join("\n"));
      });

      await rpage.close();
    }
  }
} catch (err) {
  failures.push(`harness: ${err.message}`);
  console.log(`  FAIL harness\n       ${err.message}`);
} finally {
  clearTimeout(watchdog);
  try { await browser?.close(); } catch { /* ignore */ }
  daemon?.kill("SIGTERM");
  try { await realDaemon?.stop(); } catch { /* ignore */ }
  staticSrv?.close();
  if (scratch) rmSync(scratch, {recursive: true, force: true});
  if (realScratch) rmSync(realScratch, {recursive: true, force: true});
}

console.log(`layers smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
