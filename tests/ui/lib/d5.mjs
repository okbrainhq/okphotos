// tests/ui/lib/d5.mjs - the shared harness of the WP-D5 browser passes (storage.smoke.mjs,
// backup.smoke.mjs, settings.smoke.mjs): start the daemon on a spare port with scratch state (it
// serves the embedded UI), launch headless Chromium through lib/cdp.mjs, run named checks, and
// record every API request the UI sends (so a pass can assert that nothing was sent for a root
// that is not online).
//
//   const h = await harness("storage");          // parses --daemon, --chrome, --shots, --base
//   const page = await h.open("?mock=1&mock_assets=20000#storage", "okphotosStorage");
//   await h.check("name", async () => { … });
//   await h.finish();                             // exits 1 on any failure
//
// --base URL serves the UI from an already running server instead of a daemon (development).
import {spawn} from "node:child_process";
import {mkdtempSync, rmSync, mkdirSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve} from "node:path";
import {launch, findChromium} from "./cdp.mjs";

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
export const assert = (cond, msg) => { if (!cond) throw new Error(msg); };
export const MOD = process.platform === "darwin" ? "Meta" : "Control";

// Installed in the page after load: records requests (method, path, parsed body) that go through
// api.js to the mock, by wrapping the backend the UI uses.
const RECORDER = `(async () => {
  const API = await import('/static/api.js');
  window.__req = [];
  const real = okphotosMock.fetch;
  API.setBackend({mode: 'mock', EventSource: okphotosMock.EventSource, imageURL: okphotosMock.imageURL, fetch: (u, init = {}) => {
    let body = null;
    try { body = init.body ? JSON.parse(init.body) : null; } catch { body = init.body; }
    window.__req.push({method: init.method || 'GET', path: String(u), body, t: performance.now()});
    return real(u, init);
  }});
  window.__reqSince = (t) => window.__req.filter((r) => r.t >= t);
  return true;
})()`;

export async function harness(name) {
  const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
  const chrome = args.chrome || findChromium();
  const shots = args.shots ? resolve(args.shots) : null;
  if (!chrome) {
    console.log(`${name} smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)`);
    process.exit(process.env.STRICT === "1" ? 1 : 0);
  }
  if (shots) mkdirSync(shots, {recursive: true});
  const failures = [];
  let passed = 0;
  let daemon = null;
  let scratch = null;
  let base = args.base || null;
  let daemonLog = "";
  if (!base) {
    const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
    const port = await new Promise((res) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const {port: p} = s.address(); s.close(() => res(p)); }); });
    scratch = mkdtempSync(join(tmpdir(), `okphotos-ui-${name}-`));
    daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
    daemon.stdout.on("data", (d) => { daemonLog += d; });
    daemon.stderr.on("data", (d) => { daemonLog += d; });
    base = `http://127.0.0.1:${port}`;
    const end = Date.now() + 15000;
    for (;;) {
      try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* not yet */ }
      if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
      await sleep(100);
    }
  }
  const browser = await launch(chrome);

  const h = {
    base, shots, browser,
    async check(title, fn) {
      try {
        await fn();
        passed++;
        console.log(`  ok   ${title}`);
      } catch (err) {
        failures.push(`${title}: ${err.message}`);
        console.log(`  FAIL ${title}\n       ${String(err.message).split("\n").join("\n       ")}`);
      }
    },
    note(s) { console.log(`       ${s}`); },
    // Opens base + suffix in a new page and waits for the module's `data-ready` (and the global
    // the module exposes). Installs the request recorder for mock pages.
    async open(suffix, {ready = ".st-page[data-ready]", page = null, width = 1440, height = 900} = {}) {
      const p = page || await browser.newPage();
      await p.setViewport(width, height);
      await p.goto(`${base}/${suffix}`);
      await p.waitFor(`!!document.querySelector(${JSON.stringify(ready)})`, {timeout: 30000, what: `${suffix} ready`});
      if (suffix.includes("mock=1")) await p.eval(RECORDER);
      p.q = (expr) => p.eval(`(async () => { return ${expr}; })()`);
      p.requests = (since = 0) => p.eval(`window.__reqSince(${since})`);
      p.now = () => p.eval("performance.now()");
      p.problemList = async () => [...p.problems.map((x) => `${x.kind}: ${x.text}`), ...(await p.eval("window.__csp || []")).map((c) => `csp: ${c}`)];
      p.clickText = (selector, text) => p.eval(`(() => { const n = [...document.querySelectorAll(${JSON.stringify(selector)})].find((b) => b.textContent.includes(${JSON.stringify(text)}) && !b.disabled); if (!n) throw new Error('no ${selector.replace(/'/g, "")} with text ${String(text).replace(/'/g, "")}'); n.click(); return true; })()`);
      p.api = (method, path, body) => p.eval(`okphotosMock.fetch(${JSON.stringify(path)}, {method: ${JSON.stringify(method)}, headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: ${body === undefined ? "undefined" : JSON.stringify(JSON.stringify(body))}}).then(async (r) => ({status: r.status, data: await r.json()}))`);
      p.waitJob = (id, timeout = 20000) => p.waitFor(`okphotosMock.fetch('/api/jobs/${id}').then((r) => r.json()).then((j) => ['done', 'failed', 'cancelled'].includes(j.job.state) && j.job)`, {timeout, what: `job ${id} ends`});
      return p;
    },
    async shot(page, file) { if (shots) await page.screenshot(join(shots, file)); },
    // The daemon's API from Node (the daemon pass sets up data with it).
    async daemonApi(method, path, body) {
      const r = await fetch(`${base}${path}`, {method, headers: {"X-OKPhotos": "1", "Content-Type": "application/json"},
        body: body === undefined ? undefined : JSON.stringify(body)});
      return {status: r.status, data: await r.json()};
    },
    async daemonJob(id, timeout = 30000) {
      const end = Date.now() + timeout;
      for (;;) {
        const {data} = await h.daemonApi("GET", `/api/jobs/${id}`);
        if (["done", "failed", "cancelled"].includes(data.job.state)) return data.job;
        if (Date.now() > end) throw new Error(`job ${id} did not end`);
        await sleep(100);
      }
    },
    // Creates a library on three scratch roots of the daemon (PUT /api/storage/roots with
    // create_markers) and waits for their probes; returns the roots body.
    async setupLibrary() {
      assert(scratch, "setupLibrary needs the harness's own daemon");
      const roots = {};
      for (const role of ["working", "picked", "backup"]) {
        roots[role] = join(scratch, "roots", role);
        mkdirSync(roots[role], {recursive: true});
      }
      const r = await h.daemonApi("PUT", "/api/storage/roots", {...roots, create_markers: true});
      assert(r.status === 200, `PUT /api/storage/roots: ${r.status} ${JSON.stringify(r.data)}`);
      for (const pj of r.data.probe_jobs) await h.daemonJob(pj.job_id);
      return r.data;
    },
    async noProblems(page, label) {
      await h.check(`${label}: no exceptions, console errors or CSP violations`, async () => {
        const p = await page.problemList();
        assert(!p.length, p.join("\n"));
      });
    },
    async finish() {
      await browser.close().catch(() => {});
      if (daemon) {
        daemon.kill("SIGTERM");
        await new Promise((r) => { const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000); daemon.once("exit", () => { clearTimeout(t); r(); }); });
      }
      if (scratch) rmSync(scratch, {recursive: true, force: true});
      console.log(`${name} smoke: ${passed} passed, ${failures.length} failed`);
      process.exit(failures.length ? 1 : 0);
    },
    fail(err) {
      failures.push(`harness: ${err.stack || err.message}`);
      console.log(`  FAIL harness: ${err.stack || err.message}`);
    },
  };
  return h;
}
