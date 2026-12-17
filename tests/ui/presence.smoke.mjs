// tests/ui/presence.smoke.mjs - focused browser UI smoke pass for Basic > Presence
// (Texture, Clarity, Dehaze before Vibrance), global & local brush controls, separate
// presence vs color groups in Copy/Paste/Sync/Presets, mock preview rendering, persistence,
// and concrete editing UX/WB/crop control fixes. No external dependencies.
//
//   node tests/ui/presence.smoke.mjs [--static | --daemon build/okphotos-native] [--chrome PATH] [--shots DIR]
import {spawn} from "node:child_process";
import http from "node:http";
import {mkdtempSync, rmSync, mkdirSync, existsSync, readFileSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve, dirname, extname} from "node:path";
import {fileURLToPath} from "node:url";
import {launch, findChromium} from "./lib/cdp.mjs";

const here = dirname(fileURLToPath(import.meta.url));
const STATIC_DIR = resolve(here, "../../internal/server/static");
const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (
  a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1] && !all[i + 1].startsWith("--") ? all[i + 1] : "1"]] : acc
), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const useStatic = Boolean(args.static) || !existsSync(daemonPath);
const chrome = args.chrome || findChromium();
const shots = args.shots ? resolve(args.shots) : null;
if (!chrome) {
  console.log("presence smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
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
    else { res.writeHead(404, {"Content-Type": "text/plain", "Content-Security-Policy": CSP}); res.end("not found"); return; }
    const full = resolve(STATIC_DIR, rel);
    if (!full.startsWith(STATIC_DIR) || !existsSync(full)) {
      res.writeHead(404, {"Content-Type": "text/plain", "Content-Security-Policy": CSP});
      res.end("not found");
      return;
    }
    res.writeHead(200, {
      "Content-Type": MIME[extname(full)] || "application/octet-stream",
      "Content-Security-Policy": CSP,
      "Cache-Control": "no-store",
      "X-Content-Type-Options": "nosniff",
    });
    res.end(readFileSync(full));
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

const scratch = useStatic ? null : mkdtempSync(join(tmpdir(), "okphotos-ui-presence-"));
const port = await freePort();
let daemon = null;
let staticSrv = null;
let browser = null;
const base = `http://127.0.0.1:${port}`;
const watchdog = setTimeout(async () => {
  console.log("  FAIL harness: the pass took longer than 180 s");
  try { await browser?.close(); } catch { /* ignore */ }
  daemon?.kill("SIGKILL");
  staticSrv?.close();
  if (scratch) rmSync(scratch, {recursive: true, force: true});
  process.exit(1);
}, 180000);

try {
  if (useStatic) {
    staticSrv = await startStaticServer(port);
  } else {
    daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
    const end = Date.now() + 15000;
    for (;;) {
      try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
      if (Date.now() > end) throw new Error("daemon did not start");
      await sleep(100);
    }
  }

  browser = await launch(chrome);
  const MOD = process.platform === "darwin" ? "Meta" : "Control";
  const problemsOf = (page) => page.eval("window.__csp || []").then((csp) => [...page.problems.map((p) => `${p.kind}: ${p.text}`), ...csp.map((c) => `csp: ${c}`)]);
  const mouse = (page, type, x, y, extra = {}) => page.send("Input.dispatchMouseEvent", {type, x, y, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1, ...extra});
  const st = (page) => page.eval("okDevelop.state");
  const waitIdle = (page, what = "renders idle") => page.waitFor("(() => { const s = okDevelop.state; return s && s.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1 && s.renderBusy === false; })()", {what, timeout: 15000});
  const waitSaved = (page) => page.waitFor("okDevelop.state?.saveState === 'saved'", {what: "edit saved", timeout: 10000});
  const reload = async (page) => {
    await page.eval("window.__old = true; setTimeout(() => location.reload(), 0); true");
    await page.waitFor("!window.__old && document.readyState === 'complete'", {timeout: 20000, what: "page reloaded"});
  };
  const canvasBoxMean = (page, x0, y0, x1, y1) => page.eval(`(() => {
    const s = okDevelop.state;
    const c = document.querySelector(".dev-canvas");
    const ctx = c.getContext("2d");
    const ix0 = Math.max(0, Math.floor(s.view.C.w / 2 + (${x0} - s.view.cx) * s.view.D.w * s.view.s));
    const iy0 = Math.max(0, Math.floor(s.view.C.h / 2 + (${y0} - s.view.cy) * s.view.D.h * s.view.s));
    const ix1 = Math.min(c.width - 1, Math.ceil(s.view.C.w / 2 + (${x1} - s.view.cx) * s.view.D.w * s.view.s));
    const iy1 = Math.min(c.height - 1, Math.ceil(s.view.C.h / 2 + (${y1} - s.view.cy) * s.view.D.h * s.view.s));
    const w = Math.max(1, ix1 - ix0);
    const h = Math.max(1, iy1 - iy0);
    const d = ctx.getImageData(ix0, iy0, w, h).data;
    let r = 0, g = 0, b = 0, v = 0, edge = 0, ec = 0;
    const n = d.length / 4;
    for (let i = 0; i < d.length; i += 4) { r += d[i]; g += d[i + 1]; b += d[i + 2]; }
    const mr = r / n, mg = g / n, mb = b / n;
    for (let i = 0; i < d.length; i += 4) v += Math.abs(d[i] - mr) + Math.abs(d[i + 1] - mg) + Math.abs(d[i + 2] - mb);
    for (let y = 0; y < h; y++) {
      for (let x = 1; x < w; x++) {
        const a = (y * w + x) * 4;
        const p = a - 4;
        edge += Math.abs(d[a] - d[p]) + Math.abs(d[a + 1] - d[p + 1]) + Math.abs(d[a + 2] - d[p + 2]);
        ec += 3;
      }
    }
    return {r: mr, g: mg, b: mb, spread: v / (n * 3), edge: ec ? edge / ec : 0};
  })()`);
  const devToPage = (page, dx, dy) => page.eval(`(() => {
    const s = okDevelop.state;
    const c = document.querySelector(".dev-canvas").getBoundingClientRect();
    const dpr = devicePixelRatio;
    const px = s.view.C.w / 2 + (${dx} - s.view.cx) * s.view.D.w * s.view.s;
    const py = s.view.C.h / 2 + (${dy} - s.view.cy) * s.view.D.h * s.view.s;
    return {x: c.x + px / dpr, y: c.y + py / dpr};
  })()`);
  const dragStroke = async (page, pts) => {
    const screen = [];
    for (const [dx, dy] of pts) screen.push(await devToPage(page, dx, dy));
    await mouse(page, "mousePressed", screen[0].x, screen[0].y, {buttons: 1});
    for (let i = 1; i < screen.length; i++) {
      await mouse(page, "mouseMoved", screen[i].x, screen[i].y, {buttons: 1});
      await sleep(12);
    }
    await mouse(page, "mouseReleased", screen.at(-1).x, screen.at(-1).y, {buttons: 0});
  };

  const SEL = [175, 638, 1595];
  const url = `${base}/?mock=1&mock_speed=10&mock_persist=1#develop?id=175&ids=${SEL.join(",")}`;
  console.log(`presence smoke: mock pass (${url})`);
  const page = await browser.newPage();
  await page.setViewport(1280, 800);
  await page.goto(url);
  await waitIdle(page, "first frame");
  await page.waitFor("!!document.querySelector('.filmstrip-cell[data-id=\"175\"]')", {timeout: 10000});
  // Collapse initial Library multi-selection to single photo 175 for single-photo editing checks.
  await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
  await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled", {what: "single selection for editing"});

  await check("Basic > Presence renders Texture, Clarity, Dehaze in order before Vibrance and Saturation (-100..100, step 1, default 0)", async () => {
    const info = await page.eval(`(() => {
      const subs = [...document.querySelectorAll('#dev-panel-basic .dev-subsection')];
      const presence = subs.find((s) => s.querySelector('.dev-subtitle')?.textContent.trim() === 'Presence');
      if (!presence) return null;
      const sliders = [...presence.querySelectorAll('.dev-slider')];
      return sliders.map((n) => ({
        param: n.dataset.param,
        label: n.querySelector('.slider-label')?.textContent.trim(),
        output: n.querySelector('.slider-value')?.textContent.trim(),
        min: Number(n.dataset.min),
        max: Number(n.dataset.max),
        def: Number(n.dataset.default),
        step: Number(n.querySelector('input')?.step),
        centered: n.classList.contains('centered'),
        val: n.get(),
      }));
    })()`);
    assert(info, "Presence subsection not found");
    assert(JSON.stringify(info.map((x) => x.param)) === JSON.stringify(["texture", "clarity", "dehaze", "vibrance", "saturation"]), `slider order: ${JSON.stringify(info)}`);
    assert(JSON.stringify(info.map((x) => x.label)) === JSON.stringify(["Texture", "Clarity", "Dehaze", "Vibrance", "Saturation"]), `labels: ${JSON.stringify(info)}`);
    for (const s of info.slice(0, 3)) {
      assert(s.min === -100 && s.max === 100 && s.def === 0 && s.step === 1 && s.centered && s.val === 0 && s.output === "0", `bad slider config ${JSON.stringify(s)}`);
    }
  });

  await check("global Texture, Clarity, Dehaze: nudge, type, signed readout, double-click reset, Basic reset, undo/redo, mock rendering & reload persistence", async () => {
    const baseGround = await canvasBoxMean(page, 0.1, 0.62, 0.9, 0.9);
    const baseSky = await canvasBoxMean(page, 0.1, 0.1, 0.6, 0.45);

    // Keyboard nudge (+1, Shift +10) and signed readout on Texture.
    await page.eval("document.querySelector('.dev-slider[data-param=texture] input').focus()");
    await page.press("ArrowRight");
    await page.press("ArrowUp", {mods: ["Shift"]});
    await page.waitFor("okDevelop.state.params.texture === 11", {what: "texture nudged to +11"});
    assert(await page.eval("document.querySelector('.dev-slider[data-param=texture] .slider-value').textContent") === "+11", "signed +11 readout");
    // Double-click resets Texture back to 0.
    await page.eval("document.querySelector('.dev-slider[data-param=texture] input').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))");
    await page.waitFor("okDevelop.state.params.texture === 0", {what: "texture double-click reset"});

    // Type numeric values for Texture, Clarity, Dehaze and verify non-no-op rendering.
    await page.eval("okDevelop.instance.setParam('texture', 85)");
    await waitIdle(page);
    const texGround = await canvasBoxMean(page, 0.1, 0.62, 0.9, 0.9);
    assert(texGround.edge > baseGround.edge + 0.5 && texGround.spread > baseGround.spread + 0.2, `texture increased fine detail: edge ${baseGround.edge} -> ${texGround.edge}, spread ${baseGround.spread} -> ${texGround.spread}`);

    await page.eval("okDevelop.instance.setParam('clarity', 80)");
    await waitIdle(page);
    const clrGround = await canvasBoxMean(page, 0.1, 0.62, 0.9, 0.9);
    assert(clrGround.spread > texGround.spread + 0.5, `clarity increased midtone local contrast: ${texGround.spread} -> ${clrGround.spread}`);

    await page.eval("okDevelop.instance.setParam('dehaze', -70)");
    await waitIdle(page);
    const hazySky = await canvasBoxMean(page, 0.1, 0.1, 0.6, 0.45);
    assert(hazySky.r > baseSky.r + 12, `negative dehaze lifted sky veil: ${baseSky.r} -> ${hazySky.r}`);

    await page.eval("okDevelop.instance.setParam('dehaze', 65)");
    await waitIdle(page);
    const clearSky = await canvasBoxMean(page, 0.1, 0.1, 0.6, 0.45);
    assert(clearSky.r < baseSky.r - 8, `positive dehaze deepened sky: ${baseSky.r} -> ${clearSky.r}`);

    // Consecutive changes to the same control coalesce into one step: Undo steps dehaze back to 0 (keeping clarity/texture), Redo restores 65.
    await page.eval("document.activeElement?.blur()");
    await page.press("z", {mods: [MOD]});
    await page.waitFor("okDevelop.state.params.dehaze === 0 && okDevelop.state.params.clarity === 80 && okDevelop.state.params.texture === 85", {what: "undo dehaze"});
    await page.press("z", {mods: [MOD, "Shift"]});
    await page.waitFor("okDevelop.state.params.dehaze === 65", {what: "redo dehaze"});

    // Save & reload preserves texture, clarity, dehaze in exact canonical key order.
    await waitSaved(page);
    const keysBefore = Object.keys((await st(page)).canonical);
    assert(JSON.stringify(keysBefore) === JSON.stringify(["v", "texture", "clarity", "dehaze"]), `canonical key order: ${JSON.stringify(keysBefore)}`);
    await reload(page);
    await waitIdle(page, "reloaded frame");
    await page.waitFor("!!document.querySelector('.filmstrip-cell[data-id=\"175\"]')", {timeout: 10000});
    await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled", {what: "single selection after reload"});
    const afterReload = await st(page);
    assert(afterReload.params.texture === 85 && afterReload.params.clarity === 80 && afterReload.params.dehaze === 65, `reloaded presence: ${JSON.stringify(afterReload.canonical)}`);

    // Basic panel reset resets Texture, Clarity, Dehaze back to 0.
    await page.click('[data-panel-reset="basic"]');
    await page.waitFor("okDevelop.state.params.texture === 0 && okDevelop.state.params.clarity === 0 && okDevelop.state.params.dehaze === 0", {what: "Basic reset cleared presence"});
    await waitSaved(page);
  });

  await check("local brush layer Texture, Clarity, Dehaze: masked rendering, Base untouched, double-click reset, hide/show & reload persistence", async () => {
    await waitIdle(page);
    const baseSky = await canvasBoxMean(page, 0.15, 0.15, 0.35, 0.35);
    const baseRight = await canvasBoxMean(page, 0.72, 0.12, 0.90, 0.30);

    await page.click('[data-action="add-layer"]');
    await page.waitFor("okDevelop.state.tool === 'brush' && okDevelop.state.selectedLayer === 0", {what: "brush layer added"});
    await page.eval("(() => { const i = document.querySelector('[data-brush-control=size] input'); i.value = '750'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
    await dragStroke(page, [[0.20, 0.25], [0.30, 0.25]]);
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.strokes?.length === 1", {what: "mask stroke added"});
    await page.click('[data-action="finish-brush"]');
    await page.waitFor("okDevelop.state.tool === null", {what: "finished brush"});

    // Adjust Texture, Clarity, Dehaze on Layer 1 only.
    await page.eval("okDevelop.instance.setParam('texture', 45)");
    await page.eval("okDevelop.instance.setParam('clarity', -35)");
    await page.eval("okDevelop.instance.setParam('dehaze', -80)");
    await waitIdle(page);

    const s = await st(page);
    assert(s.params.texture === 0 && s.params.clarity === 0 && s.params.dehaze === 0, "Base presence remained 0");
    assert(JSON.stringify(Object.keys(s.canonical.layers[0].adjustments)) === JSON.stringify(["texture", "clarity", "dehaze"]), `layer adj order: ${JSON.stringify(s.canonical.layers[0].adjustments)}`);
    assert(s.canonical.layers[0].adjustments.dehaze === -80, "layer dehaze saved");

    // Masked area visibly lifted by negative dehaze; unmasked area unchanged.
    const maskedSky = await canvasBoxMean(page, 0.15, 0.15, 0.35, 0.35);
    const unmaskedRight = await canvasBoxMean(page, 0.72, 0.12, 0.90, 0.30);
    assert(maskedSky.r > baseSky.r + 10, `masked sky lifted by layer dehaze: ${baseSky.r} -> ${maskedSky.r}`);
    assert(Math.abs(unmaskedRight.r - baseRight.r) < 1.5, `unmasked sky untouched: ${baseRight.r} -> ${unmaskedRight.r}`);

    // Double-click reset on layer resets Clarity to 0 only on layer.
    await page.eval("document.querySelector('.dev-slider[data-param=clarity] input').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))");
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.adjustments?.clarity === undefined", {what: "layer clarity reset to neutral"});
    assert((await st(page)).canonical.layers[0].adjustments.texture === 45, "other layer presence preserved");

    // Hide layer reverts masked pixels; show restores them.
    await page.click('[data-layer-visible="0"]');
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.visible === false", {what: "layer hidden"});
    await waitIdle(page);
    const hiddenSky = await canvasBoxMean(page, 0.15, 0.15, 0.35, 0.35);
    assert(Math.abs(hiddenSky.r - baseSky.r) < 2, `hidden layer reverted masked sky: ${hiddenSky.r} vs ${baseSky.r}`);
    await page.click('[data-layer-visible="0"]');
    await page.waitFor("okDevelop.state.canonical.layers?.[0]?.visible === true", {what: "layer shown"});
    await waitSaved(page);

    // Reload restores local layer presence controls when layer is re-selected.
    await reload(page);
    await waitIdle(page);
    await page.waitFor("!!document.querySelector('.filmstrip-cell[data-id=\"175\"]')", {timeout: 10000});
    await page.eval("document.querySelector('.filmstrip-cell[data-id=\"175\"]').click()");
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled", {what: "single selection after layer reload"});
    await page.click('[data-layer-select="0"]');
    await page.waitFor("okDevelop.state.selectedLayer === 0", {what: "layer 0 selected after reload"});
    assert(await page.eval("document.querySelector('.dev-slider[data-param=texture]').get() === 45"), "reloaded layer texture");
    assert(await page.eval("document.querySelector('.dev-slider[data-param=dehaze]').get() === -80"), "reloaded layer dehaze");
    await page.click('[data-layer-select="-1"]');
    await page.waitFor("okDevelop.state.selectedLayer === -1", {what: "back to Base"});
  });

  await check("Copy/Paste/Sync/Presets expose separate presence and color groups with consistent labels", async () => {
    await page.eval("okDevelop.instance.setParam('texture', 30)");
    await page.eval("okDevelop.instance.setParam('clarity', 20)");
    await page.eval("okDevelop.instance.setParam('dehaze', -15)");
    await page.eval("okDevelop.instance.setParam('vibrance', 40)");
    await page.eval("okDevelop.instance.setParam('saturation', -10)");
    await waitSaved(page);

    // Verify existing preset tooltip uses consistent human-readable group labels (Color, Tone).
    const monoTip = await page.eval("[...document.querySelectorAll('.preset-list .dev-item')].find((b) => b.textContent.includes('Mono soft'))?.dataset.tip || ''");
    assert(monoTip.includes("Color") && monoTip.includes("Tone") && !monoTip.includes("(color"), `preset tooltip labels: ${monoTip}`);

    // Open Copy dialog: verify 10 groups, exact order, presence between curve and color, default checked groups include presence, and clear labels/hints.
    await page.eval("document.activeElement?.blur()");
    await page.press("c", {mods: [MOD, "Shift"]});
    await page.waitFor("document.querySelectorAll('dialog.copy-dialog[open] input[data-group]').length === 10", {what: "10 groups in copy dialog"});
    const groupInfo = await page.eval("[...document.querySelectorAll('dialog.copy-dialog[open] .group-picker label')].map((l) => ({g: l.querySelector('input').dataset.group, checked: l.querySelector('input').checked, text: l.textContent.trim()}))");
    assert(JSON.stringify(groupInfo.map((x) => x.g)) === JSON.stringify(["profile", "wb", "tone", "curve", "presence", "color", "hsl", "crop", "lens", "sharpen"]), `group order: ${JSON.stringify(groupInfo)}`);
    const defaultChecked = groupInfo.filter((x) => x.checked).map((x) => x.g);
    assert(JSON.stringify(defaultChecked) === JSON.stringify(["profile", "wb", "tone", "curve", "presence", "color", "hsl", "lens", "sharpen"]), `default copy groups must include presence and exclude crop: ${JSON.stringify(defaultChecked)}`);
    assert(groupInfo[4].text.includes("Presence") && groupInfo[4].text.includes("Texture, Clarity, Dehaze") && groupInfo[4].text.includes("changed"), `presence label: ${groupInfo[4].text}`);
    assert(groupInfo[5].text.includes("Color") && groupInfo[5].text.includes("Vibrance, Saturation") && groupInfo[5].text.includes("changed"), `color label: ${groupInfo[5].text}`);

    // Copy ONLY presence group, paste onto photo 638 -> vibrance/saturation untouched!
    await page.eval("[...document.querySelectorAll('dialog.copy-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.copy-dialog input[data-group=presence]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("okDevelop.state.clipboard?.groups.join() === 'presence'", {what: "presence copied"});

    await page.press("ArrowRight");
    await page.waitFor("okDevelop.state.id === 638 && okDevelop.state.mode === 'edit'", {what: "photo 638"});
    await waitIdle(page);
    await page.eval("okDevelop.instance.setParam('vibrance', -25)");
    await page.press("v", {mods: [MOD, "Shift"]});
    await page.waitFor("okDevelop.state.params.texture === 30 && okDevelop.state.params.clarity === 20 && okDevelop.state.params.dehaze === -15", {what: "pasted presence"});
    assert((await st(page)).params.vibrance === -25, "pasting presence kept target vibrance untouched");
    await waitSaved(page);

    // Save preset with ONLY presence group -> preset stores texture/clarity/dehaze only.
    await page.eval("document.activeElement?.blur()");
    await page.press("n", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.preset-dialog[open]')");
    await page.type("Presence test");
    await page.eval("[...document.querySelectorAll('dialog.preset-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.preset-dialog input[data-group=presence]').click()");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog.preset-dialog[open]')");
    const presets = await page.eval("okphotosMock.fetch('/api/presets').then((r) => r.json())");
    const pr = presets.presets.find((x) => x.name === "Presence test");
    assert(pr && JSON.stringify(pr.groups) === JSON.stringify(["presence"]) && pr.params.texture === 30 && pr.params.vibrance === undefined, `saved presence preset: ${JSON.stringify(pr)}`);

    // Sync presence group to photo 1595 (select all 3 photos via Mod+A first).
    await page.eval("document.activeElement?.blur()");
    await page.press("a", {mods: [MOD]});
    await page.waitFor("okDevelop.state.selection.length === 3 && okDevelop.state.multiDisabled === true", {what: "all 3 selected for sync"});
    await page.press("s", {mods: [MOD, "Shift"]});
    await page.waitFor("!!document.querySelector('dialog.sync-dialog[open]')");
    await page.eval("[...document.querySelectorAll('dialog.sync-dialog button')].find((b) => b.textContent === 'None').click()");
    await page.eval("document.querySelector('dialog.sync-dialog input[data-group=presence]').click()");
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("[...document.querySelectorAll('.toast')].some((t) => /Settings applied/.test(t.textContent))", {what: "sync presence toast"});
    const e1595 = await page.eval("okphotosMock.fetch('/api/assets/1595/edit').then((r) => r.json())");
    assert(e1595.params?.texture === 30 && e1595.params?.clarity === 20 && e1595.params?.dehaze === -15 && e1595.params?.vibrance === undefined, `synced 1595: ${JSON.stringify(e1595.params)}`);
    // Collapse back to single photo 638 for single-photo UX bug-fix checks.
    await page.eval("document.querySelector('.filmstrip-cell[data-id=\"638\"]').click()");
    await page.waitFor("okDevelop.state.selection.length === 1 && !okDevelop.state.multiDisabled", {what: "single selection 638"});
  });

  await check("concrete editing UX bug fixes: WB reset/blur, Crop draft reset angle sync, Before exit on preset/reset", async () => {
    // Reset photo 638 so wb.mode is as_shot (asShot = 5150 K, +6).
    await page.click('[data-action="reset"]');
    await page.waitFor("okDevelop.state.reset === true && okDevelop.state.params.wb.mode === 'as_shot'", {what: "reset 638"});

    // Bug fix 1: double-clicking Temp when already as_shot must NOT flip wb.mode to custom 5500 K.
    await page.eval("document.querySelector('.dev-slider[data-param=\"wb.temp\"] input').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))");
    await sleep(60);
    assert((await st(page)).params.wb.mode === "as_shot", "double-click Temp at as_shot stayed as_shot");

    // Bug fix 2: clicking Temp numeric readout and blurring without typing must NOT flip wb.mode to custom.
    await page.eval("document.querySelector('.dev-slider[data-param=\"wb.temp\"] .slider-value').click()");
    await page.waitFor("!!document.querySelector('.dev-slider[data-param=\"wb.temp\"] input.slider-edit')");
    await page.eval("document.querySelector('.dev-slider[data-param=\"wb.temp\"] input.slider-edit').blur()");
    await sleep(60);
    assert((await st(page)).params.wb.mode === "as_shot", "blurring unmodified Temp edit stayed as_shot");

    // And double-clicking Temp after custom edit resets to photo as-shot (5150 K), not placeholder 5500 K.
    await page.eval("okDevelop.instance.setParam('wb.temp', 7200)");
    await page.waitFor("okDevelop.state.params.wb.mode === 'custom' && okDevelop.state.params.wb.temp === 7200");
    await page.eval("document.querySelector('.dev-slider[data-param=\"wb.temp\"] input').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))");
    await page.waitFor("okDevelop.state.params.wb.temp === 5150", {what: "Temp double-click reset to as-shot 5150 K"});

    // Bug fix 3: resetting crop while crop tool is open resets the Straighten angle slider back to 0.
    await page.eval("document.activeElement?.blur()");
    await page.press("r");
    await page.waitFor("okDevelop.state.tool === 'crop'");
    await page.eval("(() => { const i = document.querySelector('.dev-slider[data-param=\"crop.angle\"] input'); i.value = '9'; i.dispatchEvent(new Event('input', {bubbles: true})); })()");
    await page.waitFor("okDevelop.state.draft.crop.angle === 9");
    await page.click(".crop-reset");
    await page.waitFor("okDevelop.state.draft.crop.angle === 0 && document.querySelector('.dev-slider[data-param=\"crop.angle\"]').get() === 0", {what: "crop draft reset synced angle slider"});
    await page.press("Escape");
    await page.waitFor("okDevelop.state.tool === null");

    // Bug fix 4: applying a preset while Before (\) is active exits Before view.
    await page.press("\\");
    await page.waitFor("okDevelop.state.before === true");
    await page.eval("[...document.querySelectorAll('.preset-list .dev-item')].find((b) => b.textContent.includes('Warm contrast')).click()");
    await page.waitFor("okDevelop.state.before === false && okDevelop.state.params.contrast === 25", {what: "preset exited before mode"});
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const p = await problemsOf(page);
    assert(!p.length, p.join("\n"));
  });

  if (shots) await page.screenshot(join(shots, "presence-mock.png"));
  await page.close();
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness\n       ${err.stack || err.message}`);
} finally {
  clearTimeout(watchdog);
  try { await browser?.close(); } catch { /* ignore */ }
  daemon?.kill("SIGTERM");
  staticSrv?.close();
  if (scratch) rmSync(scratch, {recursive: true, force: true});
}

console.log(`presence smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
