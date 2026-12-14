// tests/ui/lib/e2.mjs - the shared harness of the WP-E2 passes (journey, states, visual, perf):
// daemons that can be stopped and started again on the same port (a restart under an open page),
// scratch libraries (seedlib) and import sources, named checks with a summary, pages that record
// every failed request and every console problem, and the in-page layout audit.
//
//   const h = await harness("journey");            // --daemon, --chrome, --shots
//   const d = await h.daemon({seed: {assets: 40}}); // a daemon of its own, scratch STATE
//   const page = await h.page(`${d.base}/?mock=0#library`, {width: 1280, height: 800});
//   await h.check("name", async () => { … });
//   await h.finish();                               // exits 1 on any failure
//
// Scratch goes under $UI_SCRATCH, else ~/data/okphotos-ui-scratch when ~/data exists (the
// daemon's inbox high-water mark wants real free space, and /tmp is a small tmpfs here), else
// the system temp directory. Everything is removed by finish(), also after a failure.
import {spawn, execFileSync} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync, writeFileSync, existsSync} from "node:fs";
import {createServer, connect} from "node:net";
import {tmpdir, homedir} from "node:os";
import {join, resolve, dirname} from "node:path";
import {fileURLToPath} from "node:url";
import {launch, findChromium} from "./cdp.mjs";

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
export const assert = (cond, msg) => { if (!cond) throw new Error(msg); };
export const MOD = process.platform === "darwin" ? "Meta" : "Control";
export const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");

export const freePort = () => new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); }); });

export function parseArgs(argv = process.argv.slice(2)) {
  return Object.fromEntries(argv.reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1] && !all[i + 1].startsWith("--") ? all[i + 1] : "1"]] : acc), []));
}

export function scratchBase() {
  if (process.env.UI_SCRATCH) return process.env.UI_SCRATCH;
  const data = join(homedir(), "data");
  if (existsSync(data)) return join(data, "okphotos-ui-scratch");
  return tmpdir();
}

export function findGo() {
  const candidates = [process.env.GO, "/opt/homebrew/bin/go", "/usr/local/go/bin/go", "/usr/local/bin/go", join(homedir(), ".local/go/bin/go"), join(homedir(), ".local/bin/go"), "/usr/bin/go"].filter(Boolean);
  try { const p = execFileSync("sh", ["-c", "command -v go"], {encoding: "utf8"}).trim(); if (p) candidates.unshift(p); } catch { /* not on PATH */ }
  return candidates.find((p) => existsSync(p)) || null;
}

// One daemon process with a fixed port, STATE and CACHE: start(), stop() (SIGTERM), kill()
// (SIGKILL) and start() again to restart it under an open page.
export class Daemon {
  constructor(path, {state, cache, port, env = {}}) {
    Object.assign(this, {path, state, cache, port, env, proc: null, log: ""});
    this.base = `http://127.0.0.1:${port}`;
  }

  async start({timeout = 20000} = {}) {
    this.proc = spawn(this.path, ["--state", this.state, "--cache", this.cache, "--port", String(this.port)], {stdio: ["ignore", "pipe", "pipe"], env: {...process.env, ...this.env}});
    const p = this.proc;
    p.stdout.on("data", (d) => { this.log += d; });
    p.stderr.on("data", (d) => { this.log += d; });
    p.exited = new Promise((r) => p.once("exit", r));
    const end = Date.now() + timeout;
    for (;;) {
      try { const r = await fetch(`${this.base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
      if (p.exitCode != null) throw new Error(`daemon exited (${p.exitCode}):\n${this.log.slice(-2000)}`);
      if (Date.now() > end) throw new Error(`daemon did not start:\n${this.log.slice(-2000)}`);
      await sleep(50);
    }
    return this;
  }

  async stop(signal = "SIGTERM") {
    const p = this.proc;
    if (!p || p.exitCode != null) return;
    p.kill(signal);
    const t = setTimeout(() => p.kill("SIGKILL"), 8000);
    await p.exited;
    clearTimeout(t);
    this.proc = null;
  }

  kill() { return this.stop("SIGKILL"); }
  get running() { return !!this.proc && this.proc.exitCode == null; }

  async api(method, path, body) {
    const r = await fetch(`${this.base}${path}`, {method, headers: {"X-OKPhotos": "1", "Content-Type": "application/json"}, body: body === undefined ? undefined : JSON.stringify(body)});
    const text = await r.text();
    let data;
    try { data = JSON.parse(text); } catch { data = text; }
    return {status: r.status, data};
  }

  async job(id, timeout = 60000) {
    const end = Date.now() + timeout;
    for (;;) {
      const {data} = await this.api("GET", `/api/jobs/${id}`);
      if (data?.job && ["done", "failed", "cancelled"].includes(data.job.state)) return data.job;
      if (Date.now() > end) throw new Error(`job ${id} did not end: ${JSON.stringify(data?.job)}`);
      await sleep(100);
    }
  }

  // Creates the library on three scratch roots (PUT /api/storage/roots with create_markers) and
  // waits for the probes. Returns {working, picked, backup} paths.
  async setRoots(dir) {
    const roots = {};
    for (const role of ["working", "picked", "backup"]) { roots[role] = join(dir, role); mkdirSync(roots[role], {recursive: true}); }
    const r = await this.api("PUT", "/api/storage/roots", {...roots, create_markers: true});
    assert(r.status === 200, `PUT /api/storage/roots: ${r.status} ${JSON.stringify(r.data)}`);
    for (const pj of r.data.probe_jobs || []) await this.job(pj.job_id);
    return roots;
  }
}

// A TCP proxy in front of a daemon, to cut the page's connections (the event stream included)
// while the daemon keeps running: drop() closes every open connection; pause() also refuses new
// ones until resume(). The daemon refuses a foreign Host or Origin (API.md 1.2), so the proxy's
// address in the requests is rewritten to the daemon's.
export async function tcpProxy(targetPort) {
  let from = null;
  const to = Buffer.from(`127.0.0.1:${targetPort}`);
  const rewrite = (buf) => {
    const out = [];
    let i = 0;
    for (let j = buf.indexOf(from); j >= 0; j = buf.indexOf(from, i)) { out.push(buf.subarray(i, j), to); i = j + from.length; }
    out.push(buf.subarray(i));
    return Buffer.concat(out);
  };
  const sockets = new Set();
  let paused = false;
  const server = createServer((client) => {
    if (paused) { client.destroy(); return; }
    const up = connect(targetPort, "127.0.0.1");
    sockets.add(client); sockets.add(up);
    const end = () => { client.destroy(); up.destroy(); sockets.delete(client); sockets.delete(up); };
    client.on("error", end); up.on("error", end); client.on("close", end); up.on("close", end);
    client.on("data", (b) => up.write(rewrite(b)));
    up.pipe(client);
  });
  const port = await new Promise((res) => server.listen(0, "127.0.0.1", () => res(server.address().port)));
  from = Buffer.from(`127.0.0.1:${port}`);
  return {
    port, base: `http://127.0.0.1:${port}`,
    drop() { for (const s of sockets) s.destroy(); sockets.clear(); },
    pause() { paused = true; this.drop(); },
    resume() { paused = false; },
    close() { this.drop(); return new Promise((r) => server.close(r)); },
  };
}

// The in-page audit (installed by page()): structural checks that are cheap and stable.
//   __e2.audit(scope)    → {issues: [...], counts} for the visible elements under `scope`
//   __e2.contrast(node)  → WCAG contrast of a node's text against its effective background
//   __e2.focusInfo()     → is the focused element visible, and does it show a focus ring
export const AUDIT = `(() => {
  const lum = (c) => { const m = /rgba?\\(([^)]+)\\)/.exec(c); if (!m) return null; const p = m[1].split(/[ ,\\/]+/).filter(Boolean).map(Number); const a = p.length > 3 ? p[3] : 1; const f = (v) => { v /= 255; return v <= 0.03928 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4; }; return {l: 0.2126 * f(p[0]) + 0.7152 * f(p[1]) + 0.0722 * f(p[2]), a, rgb: p.slice(0, 3)}; };
  const mix = (top, bottom) => top.a >= 1 ? top.rgb : top.rgb.map((v, i) => v * top.a + bottom[i] * (1 - top.a));
  const lumOf = (rgb) => lum('rgb(' + rgb.join(',') + ')').l;
  const visible = (n) => { if (!(n instanceof Element)) return false; const r = n.getBoundingClientRect(); if (r.width < 1 || r.height < 1) return false; const s = getComputedStyle(n); return s.visibility !== 'hidden' && s.display !== 'none' && Number(s.opacity) > 0.05; };
  const label = (n) => { const id = n.id ? '#' + n.id : ''; const cls = typeof n.className === 'string' && n.className.trim() ? '.' + n.className.trim().split(/\\s+/).slice(0, 3).join('.') : ''; const t = (n.textContent || '').trim().replace(/\\s+/g, ' ').slice(0, 30); return n.tagName.toLowerCase() + id + cls + (t ? ' "' + t + '"' : ''); };
  const path = (n) => { const out = []; for (let x = n; x && x !== document.body && out.length < 4; x = x.parentElement) out.unshift(label(x).split(' "')[0]); return out.join(' > '); };
  // The background a node's text is drawn on: the first opaque background up the tree, with
  // translucent ones blended in.
  const background = (n) => {
    const layers = [];
    for (let x = n; x; x = x.parentElement) {
      const b = lum(getComputedStyle(x).backgroundColor);
      if (b && b.a > 0) { layers.push(b); if (b.a >= 1) break; }
    }
    let rgb = [25, 25, 25];
    for (const b of layers.reverse()) rgb = mix(b, rgb);
    return rgb;
  };
  const opacityOf = (n) => { let o = 1; for (let x = n; x; x = x.parentElement) o *= Number(getComputedStyle(x).opacity); return o; };
  const contrast = (n) => {
    const s = getComputedStyle(n);
    const fg = lum(s.color);
    if (!fg) return null;
    const bg = background(n);
    const o = opacityOf(n) * fg.a;
    const fgRgb = fg.rgb.map((v, i) => v * o + bg[i] * (1 - o));
    const a = lumOf(fgRgb), b = lumOf(bg);
    return (Math.max(a, b) + 0.05) / (Math.min(a, b) + 0.05);
  };
  // Inactive things may be dim (WCAG exempts inactive components): disabled controls, zero
  // counts, empty groups, undone history steps, excluded or unreadable items.
  const disabledish = (n) => !!n.closest(':disabled, [aria-disabled=true], .disabled, [inert], .zero, .is-empty, .undone, .denied, [data-state=none]');
  const ownText = (n) => [...n.childNodes].some((c) => c.nodeType === 3 && c.textContent.trim());
  // Text that carries words or numbers (a lone caret or separator glyph is decoration).
  const wordy = (n) => [...n.childNodes].some((c) => c.nodeType === 3 && /[\p{L}\p{N}]/u.test(c.textContent));
  const scroller = (n) => { for (let x = n.parentElement; x; x = x.parentElement) { const s = getComputedStyle(x); if (/(auto|scroll)/.test(s.overflowX + s.overflowY) && (x.scrollWidth > x.clientWidth + 1 || x.scrollHeight > x.clientHeight + 1)) return x; } return null; };
  const clipper = (n) => { for (let x = n.parentElement; x && x !== document.documentElement; x = x.parentElement) { const s = getComputedStyle(x); if (s.overflowX !== 'visible' || s.overflowY !== 'visible') return x; } return null; };

  function audit(scopeSel = 'body', opts = {}) {
    const scope = typeof scopeSel === 'string' ? document.querySelector(scopeSel) : scopeSel;
    const issues = [];
    const add = (kind, n, detail) => { if (issues.length < 200) issues.push({kind, at: path(n), what: label(n), detail}); };
    const minContrast = opts.minContrast ?? 4.5;
    const W = innerWidth, H = innerHeight;
    // 1. The page itself never scrolls sideways (the shell is a fixed frame).
    const de = document.documentElement;
    if (de.scrollWidth > W + 1) add('page-hscroll', de, 'document ' + de.scrollWidth + ' px wide in a ' + W + ' px window');
    if (de.scrollHeight > H + 1 && getComputedStyle(document.body).overflowY !== 'visible') add('page-vscroll', de, 'document ' + de.scrollHeight + ' px tall in a ' + H + ' px window');
    if (!scope) return {issues, counts: {}};
    const all = [scope, ...scope.querySelectorAll('*')].filter(visible);
    let texts = 0;
    for (const n of all) {
      if (n.closest('canvas, svg, .e2-skip')) continue;
      const r = n.getBoundingClientRect();
      const s = getComputedStyle(n);
      // 2. Nothing sticks out of the window to the right, unless it scrolls in a container.
      if (r.right > W + 1 && s.position !== 'fixed' && !scroller(n)) {
        const c = clipper(n);
        if (!c || c.getBoundingClientRect().right > W + 1) add('off-window', n, 'right edge at ' + Math.round(r.right) + ' px of ' + W);
      }
      // 2b. Controls and text cut off by an ancestor that clips without scrolling (a toolbar
      // too narrow for its buttons).
      if ((n.matches('button, a[href], input, select, [role=radio], [role=tab], label') || ownText(n)) && !n.closest('[data-e2-clip-ok]')) {
        const c = clipper(n);
        const ellipsis = c && (getComputedStyle(c).textOverflow === 'ellipsis' || s.textOverflow === 'ellipsis');
        if (c && !ellipsis && !/(auto|scroll)/.test(getComputedStyle(c).overflowX + getComputedStyle(c).overflowY)) {
          const cr = c.getBoundingClientRect();
          const out = Math.max(r.right - cr.right, cr.left - r.left);
          if (out > 2 && r.width > 4) add('clipped', n, Math.round(out) + ' px outside ' + label(c).split(' "')[0]);
        }
      }
      // 3. Text that is cut off without an ellipsis: content wider than its box, overflow hidden.
      if (ownText(n) && s.overflowX === 'hidden' && n.scrollWidth > n.clientWidth + 2 && s.textOverflow !== 'ellipsis' && !n.closest('[data-e2-clip-ok]')) add('clipped-text', n, 'content ' + n.scrollWidth + ' px in ' + n.clientWidth + ' px');
      // 4. Ellipsised text tells the whole text somewhere (title, aria-label, tooltip).
      if (opts.ellipsis && ownText(n) && s.textOverflow === 'ellipsis' && n.scrollWidth > n.clientWidth + 2) {
        const told = n.title || n.getAttribute('aria-label') || n.closest('[title], [data-tip], [aria-label]');
        if (!told) add('ellipsis-untold', n, 'truncated without a title');
      }
      // 5. Contrast of text against what it is drawn on.
      if (wordy(n) && !disabledish(n) && !n.closest('[aria-hidden=true]')) {
        texts++;
        const big = parseFloat(s.fontSize) >= 18.66 || (parseFloat(s.fontSize) >= 14 && Number(s.fontWeight) >= 700);
        const c = contrast(n);
        if (c != null && c < (big ? 3 : minContrast)) add('contrast', n, 'ratio ' + c.toFixed(2) + ' (' + s.color + ' on ' + 'rgb(' + background(n).map(Math.round).join(',') + '), ' + s.fontSize + ')');
      }
      // 6. Flex rows: visible in-flow children do not overlap one another.
      if (s.display.includes('flex') && !s.flexDirection.startsWith('column') && n.children.length > 1 && !n.closest('[data-e2-overlap-ok]')) {
        // Resize handles overlap the panel edge on purpose (negative margins).
        const kids = [...n.children].filter((k) => visible(k) && !['absolute', 'fixed'].includes(getComputedStyle(k).position) && !k.matches('.resizer, [role=separator]')).map((k) => [k, k.getBoundingClientRect()]);
        for (let i = 1; i < kids.length; i++) {
          const [a, ra] = kids[i - 1], [b, rb] = kids[i];
          const overlapX = Math.min(ra.right, rb.right) - Math.max(ra.left, rb.left);
          const overlapY = Math.min(ra.bottom, rb.bottom) - Math.max(ra.top, rb.top);
          if (overlapX > 2 && overlapY > 2) add('overlap', b, 'overlaps ' + label(a) + ' by ' + Math.round(overlapX) + '×' + Math.round(overlapY) + ' px');
        }
      }
    }
    return {issues, counts: {elements: all.length, texts}};
  }

  // The focused element shows that it has the focus: an outline or shadow, or its look differs
  // from the same element without the focus (background, border, colour).
  const LOOK = ['outlineStyle', 'outlineWidth', 'outlineColor', 'boxShadow', 'backgroundColor', 'borderTopColor', 'borderLeftColor', 'color', 'textDecorationLine'];
  function focusInfo() {
    const a = document.activeElement;
    if (!a || a === document.body || a === document.documentElement) return {tag: null};
    const r = a.getBoundingClientRect();
    const s = getComputedStyle(a);
    const focused = LOOK.map((k) => s[k]);
    let ring = (s.outlineStyle !== 'none' && parseFloat(s.outlineWidth) > 0) || (s.boxShadow && s.boxShadow !== 'none');
    if (!ring) {
      a.blur();
      const plain = LOOK.map((k) => getComputedStyle(a)[k]);
      a.focus({preventScroll: true});
      ring = plain.some((v, i) => v !== focused[i]);
    }
    const onScreen = r.width >= 1 && r.height >= 1 && r.bottom > 0 && r.right > 0 && r.top < innerHeight && r.left < innerWidth;
    const hiddenUp = !!a.closest('[hidden], [inert]') || s.visibility === 'hidden';
    return {tag: label(a), at: path(a), ring: !!ring, focusVisible: a.matches(':focus-visible'), onScreen, hidden: hiddenUp, tabindex: a.tabIndex, outline: s.outlineStyle + ' ' + s.outlineWidth + ' ' + s.outlineColor};
  }

  window.__e2 = {audit, contrast, focusInfo, label, path, visible};
  return true;
})()`;

export async function harness(name, {needChrome = true} = {}) {
  const args = parseArgs();
  const chrome = args.chrome || findChromium();
  const shots = args.shots ? resolve(args.shots) : null;
  const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || join(REPO, "build/okphotosd"));
  if (needChrome && !chrome) {
    console.log(`${name}: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)`);
    process.exit(process.env.STRICT === "1" ? 1 : 0);
  }
  if (shots) mkdirSync(shots, {recursive: true});
  const base = scratchBase();
  mkdirSync(base, {recursive: true});
  const scratch = mkdtempSync(join(base, `${name}-`));
  const failures = [];
  const skipped = [];
  let passed = 0;
  const daemons = [];
  let browser = null;
  let seedlibPath;

  const cleanup = async () => {
    if (browser) await browser.close().catch(() => {});
    browser = null;
    for (const d of daemons) await d.stop().catch(() => {});
    rmSync(scratch, {recursive: true, force: true});
  };
  for (const sig of ["SIGINT", "SIGTERM", "SIGHUP"]) process.once(sig, () => { cleanup().finally(() => process.exit(130)); });

  const h = {
    args, scratch, shots, chrome, daemonPath,
    get browser() { return browser; },
    note(s) { console.log(`       ${s}`); },
    async check(title, fn) {
      try {
        const r = await fn();
        if (r === "skip") { skipped.push(title); console.log(`  skip ${title}`); return false; }
        passed++;
        console.log(`  ok   ${title}`);
        return true;
      } catch (err) {
        failures.push(`${title}: ${err.message}`);
        console.log(`  FAIL ${title}\n       ${String(err.stack || err.message).split("\n").slice(0, 8).join("\n       ")}`);
        return false;
      }
    },
    fail(err) {
      failures.push(`harness: ${err.stack || err.message}`);
      console.log(`  FAIL harness: ${err.stack || err.message}`);
    },
    // Builds tests/ui/seedlib once (null without a Go toolchain).
    seedlib() {
      if (seedlibPath !== undefined) return seedlibPath;
      const go = findGo();
      seedlibPath = null;
      if (!go) return null;
      const bin = join(scratch, "seedlib");
      const cgoEnv = {
        ...process.env,
        CGO_ENABLED: "1",
        CGO_CFLAGS: process.env.CGO_CFLAGS || `-g -O2 -I${join(REPO, "core", "include")}`,
        CGO_LDFLAGS: process.env.CGO_LDFLAGS || `-L${join(REPO, "build")}${process.platform === "darwin" ? " -framework Metal -framework Foundation" : ""}`,
      };
      execFileSync(go, ["build", "-o", bin, "./tests/ui/seedlib"], {cwd: REPO, env: cgoEnv, stdio: ["ignore", "pipe", "pipe"]});
      seedlibPath = bin;
      return bin;
    },
    // A new import source directory with synthetic files (seedlib -source).
    source(label, {files = 12, seed = 1} = {}) {
      const bin = h.seedlib();
      if (!bin) return null;
      const dir = join(scratch, `source-${label}`);
      execFileSync(bin, ["-source", dir, "-files", String(files), "-seed", String(seed)], {stdio: ["ignore", "pipe", "pipe"]});
      return dir;
    },
    // A daemon of its own. seed: {assets, originals} writes a seedlib catalog first (a library
    // without roots); roots: true sets three scratch roots after the start.
    async daemon({label = `d${daemons.length + 1}`, seed = null, roots = false, env = {}} = {}) {
      const dir = join(scratch, label);
      const state = join(dir, "state");
      const cache = join(dir, "cache");
      mkdirSync(state, {recursive: true});
      if (seed) {
        const bin = h.seedlib();
        if (!bin) throw new Error("no Go toolchain to build tests/ui/seedlib");
        const a = ["-state", state, "-assets", String(seed.assets || 40), "-seed", String(seed.seed || 1)];
        if (seed.originals) a.push("-cache", cache);
        execFileSync(bin, a, {stdio: ["ignore", "pipe", "pipe"], timeout: 600000});
        if (seed.originals) {
          // Default originals cap is 0 (on-demand); allow the isolated test daemon to keep seedlib's cached DNGs.
          writeFileSync(join(state, "config.json"), JSON.stringify({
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
        }
      }
      const d = new Daemon(daemonPath, {state, cache, port: await freePort(), env});
      daemons.push(d);
      await d.start();
      d.dir = dir;
      if (roots) d.roots = await d.setRoots(join(dir, "roots"));
      return d;
    },
    async launch() {
      if (!browser) browser = await launch(chrome, {width: 1280, height: 800});
      return browser;
    },
    // Opens url in a page of its own (own storage), with the audit installed after each load and
    // every response >= 400 and every failed load recorded in page.failed.
    async page(url, {width = 1280, height = 800, ready = null, timeout = 30000} = {}) {
      await h.launch();
      const page = await browser.newPage();
      await page.setViewport(width, height);
      page.failed = [];
      await page.send("Network.enable", {});
      page.onEvent((msg) => {
        if (msg.method === "Network.responseReceived") {
          const r = msg.params.response;
          if (r.status >= 400) page.failed.push({url: r.url.replace(/^https?:\/\/[^/]+/, ""), status: r.status, t: Date.now()});
        } else if (msg.method === "Network.loadingFailed" && !msg.params.canceled) {
          page.failed.push({url: msg.params.requestId, status: 0, error: msg.params.errorText, type: msg.params.type, t: Date.now()});
        }
      });
      await page.send("Page.addScriptToEvaluateOnNewDocument", {source: AUDIT});
      // Animations off, so screenshots and layout reads do not catch a transition half-way.
      await page.send("Emulation.setEmulatedMedia", {features: [{name: "prefers-reduced-motion", value: "reduce"}]});
      page.q = (expr) => page.eval(`(async () => { return ${expr}; })()`);
      page.problemList = async () => [...page.problems.map((x) => `${x.kind}: ${x.text}`), ...((await page.eval("window.__csp || []").catch(() => [])) || []).map((c) => `csp: ${c}`)];
      page.audit = (scope = "#main", opts = {}) => page.eval(`window.__e2.audit(${JSON.stringify(scope)}, ${JSON.stringify(opts)})`);
      if (url) {
        await page.goto(url);
        if (ready) await page.waitFor(ready, {timeout, what: `${url} ready`});
      }
      return page;
    },
    async shot(page, file) { if (shots) await page.screenshot(join(shots, file)); },
    // Fails on exceptions, console errors or CSP violations, and on failed requests other than
    // the ones `allow` (a function of {url, status}) accepts.
    async clean(page, label, {allow = () => false} = {}) {
      await h.check(`${label}: no exceptions, console errors, CSP violations or failed requests`, async () => {
        const p = await page.problemList();
        const bad = page.failed.filter((f) => !allow(f));
        const ok = page.failed.length - bad.length;
        assert(!p.length && !bad.length, [...p, ...bad.map((f) => `request ${f.status || f.error} ${f.url}`)].join("\n"));
        if (ok) h.note(`(${ok} expected failed requests: ${[...new Set(page.failed.filter(allow).map((f) => `${f.status} ${f.url.replace(/[0-9a-f]{64}/, "<sha>").split("?")[0]}`))].slice(0, 6).join("; ")})`);
      });
    },
    async finish() {
      await cleanup();
      const tail = skipped.length ? `, ${skipped.length} skipped` : "";
      console.log(`${name}: ${passed} passed, ${failures.length} failed${tail}`);
      process.exit(failures.length ? 1 : 0);
    },
  };
  return h;
}

// Frame times of a page while `body` runs in it (an async function source taking (T) with
// T.frames() helpers). Used by the perf pass and the journey.
export const FRAMES = `(() => {
  window.__frames = {
    async measure(frames, step) {
      const times = [];
      let long = 0, longMax = 0, obs = null;
      try { obs = new PerformanceObserver((l) => { for (const e of l.getEntries()) { long++; longMax = Math.max(longMax, e.duration); } }); obs.observe({type: 'longtask'}); } catch { obs = null; }
      let last = performance.now();
      for (let i = 0; i < frames; i++) {
        await new Promise((r) => requestAnimationFrame(r));
        const now = performance.now();
        times.push(now - last);
        last = now;
        await step(i);
      }
      await new Promise((r) => setTimeout(r, 60));
      obs?.disconnect();
      times.shift();
      const s = [...times].sort((a, b) => a - b);
      return {frames: times.length, median: s[Math.floor(s.length / 2)], p95: s[Math.floor(s.length * 0.95)], max: s.at(-1), over50: times.filter((t) => t > 50).length, long, longMax};
    },
  };
  return true;
})()`;
