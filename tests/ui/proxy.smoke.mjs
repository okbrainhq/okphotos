// tests/ui/proxy.smoke.mjs - the Develop "Preview only · original offline" badge (WP-E3) on the
// in-browser mock, in headless Chromium through the DevTools protocol (tests/ui/lib/cdp.mjs).
//
//   node tests/ui/proxy.smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR]
//
// The daemon only serves the UI here (?mock=1). The pass opens a photo whose original is not on
// this machine while its working root is online (the mock builds its proxy), then:
//   1. root offline, a new session opened from the proxy: `capabilities.full_res` is false
//      (docs/API.md 6.2), the photo still renders and edits, and the badge shows;
//   2. root online again: the next render reports `full_res: true` in a `develop` event (API.md
//      2.2) and the badge goes;
//   3. a `develop` event with `full_res: false`, then `true`, shows and hides it again;
//   and no exceptions, console errors or CSP violations.
import {spawn} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve} from "node:path";
import {launch, findChromium} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const chrome = args.chrome || findChromium();
const shots = args.shots ? resolve(args.shots) : null;
if (!chrome) {
  console.log("proxy smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
if (shots) mkdirSync(shots, {recursive: true});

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

const scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-proxy-"));
const port = await freePort();
const daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
let daemonLog = "";
daemon.stdout.on("data", (d) => { daemonLog += d; });
daemon.stderr.on("data", (d) => { daemonLog += d; });
const base = `http://127.0.0.1:${port}`;
let browser = null;
const watchdog = setTimeout(async () => {
  console.log("  FAIL harness: the pass took longer than 120 s");
  try { await browser?.close(); } catch { /* ignore */ }
  daemon.kill("SIGKILL");
  rmSync(scratch, {recursive: true, force: true});
  process.exit(1);
}, 120000);

const BADGE = "document.querySelector('.dev-offline-badge')";
const badgeShown = `(() => { const b = ${BADGE}; return !!b && !b.hidden && b.getBoundingClientRect().width > 0; })()`;
const badgeHidden = `(() => { const b = ${BADGE}; return !!b && b.hidden; })()`;
const MOCK = "okphotosMock.control.state";

try {
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
    await sleep(100);
  }
  browser = await launch(chrome);
  const url = `${base}/?mock=1&mock_speed=10#library/grid`;
  console.log(`proxy smoke: mock pass (${url})`);
  const page = await browser.newPage();
  await page.goto(url);
  await page.waitFor("!!globalThis.okphotosMock", {what: "the mock"});

  // A RAW whose original is on the working root only (local "none"), so offline means no original.
  const id = await page.eval(`(() => { const l = ${MOCK}.lib;
    for (const i of l.live()) if (l.tier[i] === 0 && l.local[i] === 0 && !l.trashed[i] && l.developOf(i).ok) return i + 1;
    return null; })()`);
  const frames = () => page.eval("Number(document.querySelector('.dev-canvas')?.dataset.frames || 0)");
  const open = async () => {
    await page.eval(`location.hash = "#develop?id=${id}"; true`);
    await page.waitFor(`okDevelop.state?.mode === 'edit' && okDevelop.state.id === ${id} && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1`, {timeout: 20000, what: "first frame"});
  };

  await check("root online: Develop fetches the original, builds the proxy, no badge", async () => {
    assert(id, "the mock has no RAW with its original on the working root only");
    await open();
    await page.waitFor(`${MOCK}.develop.proxies.has(${id})`, {timeout: 15000, what: "the proxy built"});
    assert(await page.eval(badgeHidden), "badge shown while the original is reachable");
  });

  await check("root offline, session opened from the proxy: capabilities.full_res false, badge shown, editing works", async () => {
    await page.eval(`${MOCK}.develop.sessions.clear(); okphotosMock.control.setRootState('working', 'offline', 'marker missing'); location.hash = "#library/grid?sort=captured_at:asc"; true`);
    await page.waitFor("!okDevelop.state", {what: "Develop left"});
    const opened = await page.eval(`(async () => { const r = await okphotosMock.fetch("/api/develop/open", {method: "POST", headers: {"X-OKPhotos": "1", "Content-Type": "application/json"}, body: JSON.stringify({id: ${id}})}); return r.json(); })()`);
    assert(opened.capabilities?.develop === true && opened.capabilities.full_res === false && opened.base?.state === "ready",
      `open from the proxy: ${JSON.stringify({caps: opened.capabilities, base: opened.base})}`);
    await page.eval(`${MOCK}.develop.sessions.clear(); true`);
    await open();
    await page.waitFor(badgeShown, {what: "badge shown"});
    const text = await page.eval(`${BADGE}.textContent`);
    assert(text === "Preview only · original offline", `badge text ${JSON.stringify(text)}`);
    const before = await frames();
    await page.eval("okDevelop.instance.setParam('exposure', 0.5); true");
    await page.waitFor(`Number(document.querySelector('.dev-canvas')?.dataset.frames) > ${before} && okDevelop.paints.at(-1)?.params.exposure === 0.5`, {timeout: 10000, what: "a render from the proxy"});
    assert(await page.eval(badgeShown), "badge gone after a render while the root is still offline");
    if (shots) await page.screenshot(join(shots, "develop-proxy-offline.png"));
  });

  await check("root online again: the develop event's full_res true hides the badge", async () => {
    await page.eval("okphotosMock.control.setRootState('working', 'online'); okDevelop.instance.setParam('exposure', 0.75); true");
    await page.waitFor(badgeHidden, {timeout: 10000, what: "badge hidden"});
  });

  await check("develop events with full_res false, then true, show and hide the badge", async () => {
    const emit = (v) => page.eval(`okphotosMock.control.emit("develop", {session: okDevelop.state.session, state: "ready", error: null, full_res: ${v}}); true`);
    await emit(false);
    await page.waitFor(badgeShown, {what: "badge shown by the event"});
    await emit(true);
    await page.waitFor(badgeHidden, {what: "badge hidden by the event"});
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const csp = await page.eval("window.__csp || []");
    const problems = [...page.problems.map((p) => `${p.kind}: ${p.text}`), ...csp.map((c) => `csp: ${c}`)];
    assert(problems.length === 0, problems.join("\n"));
  });
  await page.close();
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.message}`);
} finally {
  clearTimeout(watchdog);
  try { await browser?.close(); } catch { /* ignore */ }
  daemon.kill("SIGTERM");
  await new Promise((r) => { const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000); daemon.on("exit", () => { clearTimeout(t); r(); }); });
  rmSync(scratch, {recursive: true, force: true});
}
console.log(`proxy smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
