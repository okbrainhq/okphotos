// tests/ui/recovery.smoke.mjs - end-to-end headless Chromium pass against the real okphotos-native
// daemon using isolated temporary fixtures ONLY:
//   1. Create a real library, import a photo, take 2 valid backups + add a corrupt backup file.
//   2. Delete var/ completely and start a fresh daemon on empty STATE/CACHE.
//   3. Open #settings in Chromium: verify C's documented pre-library 503 unavailable on
//      /api/fs/list and /api/storage/temp, configure custom settings and storage folders, click
//      "Save storage folders only" (no empty catalog).
//   4. Verify valid backups list newest-first in Settings with latest pre-selected and corrupt
//      file safely skipped.
//   5. Run safe explicit confirmed restore (Cancel focused by default, Mod+Enter blocked), verify
//      catalog restored and custom settings preserved.
//   6. With the restored library active, verify the folder picker via GET /api/fs/list and the
//      temp var storage picker + PUT /api/storage/temp save immediately with zero page errors.
import {spawn} from "node:child_process";
import {mkdtempSync, mkdirSync, writeFileSync, readFileSync, copyFileSync, existsSync, rmSync, realpathSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve} from "node:path";
import {launch, findChromium} from "./lib/cdp.mjs";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const assert = (cond, msg) => { if (!cond) throw new Error(msg); };
const MOD = process.platform === "darwin" ? "Meta" : "Control";

// Minimal valid 1x1 JPEG (base64) for isolated fixture import.
const TINY_JPEG = Buffer.from(
  "/9j/4AAQSkZJRgABAQEASABIAAD/2wBDAP//////////////////////////////////////////////////////////////////////////////////////wgALCAABAAEBAREA/8QAFBABAAAAAAAAAAAAAAAAAAAAAP/aAAgBAQABPxA=",
  "base64",
);

async function freePort() {
  return new Promise((res) => {
    const s = createServer();
    s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); });
  });
}

async function startDaemon(daemonPath, state, cache, extraArgs = []) {
  const port = await freePort();
  let logs = "";
  const proc = spawn(daemonPath, ["--state", state, "--cache", cache, "--port", String(port), ...extraArgs], {
    stdio: ["ignore", "pipe", "pipe"],
  });
  proc.stdout.on("data", (d) => { logs += d; });
  proc.stderr.on("data", (d) => { logs += d; });
  const base = `http://127.0.0.1:${port}`;
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* wait */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${logs}`);
    await sleep(100);
  }
  const api = async (method, path, body) => {
    const r = await fetch(`${base}${path}`, {
      method,
      headers: {"X-OKPhotos": "1", "Content-Type": "application/json"},
      body: body === undefined ? undefined : JSON.stringify(body),
    });
    return {status: r.status, data: await r.json()};
  };
  const waitJob = async (id) => {
    const deadline = Date.now() + 30000;
    for (;;) {
      const {data} = await api("GET", `/api/jobs/${id}`);
      if (["done", "failed", "cancelled"].includes(data.job.state)) return data.job;
      if (Date.now() > deadline) throw new Error(`job ${id} timed out`);
      await sleep(100);
    }
  };
  const stop = async () => {
    proc.kill("SIGTERM");
    await new Promise((res) => { proc.once("exit", res); setTimeout(res, 5000); });
  };
  return {base, proc, api, waitJob, stop, get logs() { return logs; }};
}

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("recovery smoke: SKIPPED: no Chromium found");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const scratch = realpathSync(mkdtempSync(join(tmpdir(), "okphotos-recovery-smoke-")));
let browser = null;
let d1 = null;
let d2 = null;
const failures = [];
let passed = 0;

async function check(title, fn) {
  try {
    await fn();
    passed++;
    console.log(`  ok   ${title}`);
  } catch (err) {
    failures.push(`${title}: ${err.message}`);
    console.log(`  FAIL ${title}\n       ${String(err.message).split("\n").join("\n       ")}`);
  }
}

try {
  const storageBase = join(scratch, "storage");
  const working = join(storageBase, "working");
  const picked = join(storageBase, "picked");
  const backup = join(storageBase, "backup");
  const customTemp = join(scratch, "custom-temp");
  const srcDir = join(scratch, "source", "Trip");
  for (const dir of [working, picked, backup, customTemp, srcDir]) mkdirSync(dir, {recursive: true});
  writeFileSync(join(srcDir, "IMG_0001.JPG"), TINY_JPEG);

  // Phase 1: seed real library + backup snapshots on isolated daemon #1.
  const var1 = join(scratch, "var1");
  d1 = await startDaemon(daemonPath, join(var1, "state"), join(var1, "cache"));
  const rootsRes = await d1.api("PUT", "/api/storage/roots", {working, picked, backup, create_markers: true});
  assert(rootsRes.status === 200, `setup roots: ${JSON.stringify(rootsRes)}`);
  for (const pj of rootsRes.data.probe_jobs || []) await d1.waitJob(pj.job_id);

  const scanRes = await d1.api("POST", "/api/import/scan", {source: join(scratch, "source"), dest_folder: "2026"});
  assert(scanRes.status === 202, `scan: ${JSON.stringify(scanRes)}`);
  const scanJob = await d1.waitJob(scanRes.data.job_id);
  assert(scanJob.state === "done", `scan job: ${JSON.stringify(scanJob)}`);

  const impRes = await d1.api("POST", "/api/import", {scan_id: scanRes.data.scan_id, exclude: []});
  assert(impRes.status === 202, `import: ${JSON.stringify(impRes)}`);
  const impJob = await d1.waitJob(impRes.data.job_id);
  assert(impJob.state === "done" && impJob.result.imported === 1, `import job: ${JSON.stringify(impJob)}`);

  // Distinct snapshot settings so we prove restore preserves user's new settings instead.
  await d1.api("PUT", "/api/settings", {watchdog_seconds: 55, apply: {policy: "idle"}});

  const b1 = await d1.api("POST", "/api/backup/run", {});
  const bj1 = await d1.waitJob(b1.data.job_id);
  assert(bj1.state === "done", `backup 1: ${JSON.stringify(bj1)}`);
  const snapOlder = "okphotos-20260101T030000Z.db.gz";
  copyFileSync(join(backup, "catalog", bj1.result.snapshot.name), join(backup, "catalog", snapOlder));

  await sleep(1100);
  const b2 = await d1.api("POST", "/api/backup/run", {});
  const bj2 = await d1.waitJob(b2.data.job_id);
  assert(bj2.state === "done", `backup 2: ${JSON.stringify(bj2)}`);
  const snapLatest = bj2.result.snapshot.name;

  // Add a corrupt newer snapshot file to prove Settings filters it safely.
  const corruptName = "okphotos-20990101T000000Z.db.gz";
  writeFileSync(join(backup, "catalog", corruptName), "not-a-valid-gzip");
  await d1.stop();
  d1 = null;

  // Phase 2: simulate lost var/ completely and open daemon #2 on fresh empty STATE/CACHE.
  rmSync(var1, {recursive: true, force: true});
  const var2 = join(scratch, "var2");
  d2 = await startDaemon(daemonPath, join(var2, "state"), join(var2, "cache"));

  console.log(`recovery smoke: real daemon lost-var UI flow (${d2.base}/?mock=0#settings)`);
  browser = await launch(chrome);
  const page = await browser.newPage();
  await page.setViewport(1440, 900);
  await page.goto(`${d2.base}/?mock=0#settings`);
  await page.waitFor("!!document.querySelector('.st-page[data-module=settings][data-ready]')", {timeout: 20000, what: "settings ready"});
  const q = (expr) => page.eval(`(async () => { return ${expr}; })()`);
  const setInput = (sel, value) => `(() => { const i = document.querySelector(${JSON.stringify(sel)}); i.value = ${JSON.stringify(value)}; i.dispatchEvent(new Event('input')); return true; })()`;

  await check("lost var: Settings opens cleanly with Save storage folders only and no library", async () => {
    assert(await q("document.querySelector('.st-roots-form').dataset.library === '0'"), "expected library=0");
    assert(await q("!document.querySelector('.st-save-roots-only').hidden"), "Save storage folders only visible");
    assert(await q("document.querySelector('.st-settings-recovery').dataset.state === 'unset'"), "recovery awaits configured folders");
    // C daemon (native/EXISTING.md "First start") returns 503 unavailable for /api/fs/list and
    // /api/storage/temp before a library exists.
    const fsRes = await d2.api("GET", "/api/fs/list");
    assert(fsRes.status === 503 && fsRes.data?.error === "unavailable", `pre-library /api/fs/list: ${JSON.stringify(fsRes)}`);
    const tmpRes = await d2.api("GET", "/api/storage/temp");
    assert(tmpRes.status === 503 && tmpRes.data?.error === "unavailable", `pre-library /api/storage/temp: ${JSON.stringify(tmpRes)}`);
  });

  await check("configure custom settings + Save storage folders only (no empty catalog created) + list valid backups newest-first", async () => {
    await page.eval(setInput("[data-param=watchdog_seconds] input", "77"));
    await page.eval("document.querySelector('[data-param=\"apply.policy\"] [data-value=scheduled]').click()");
    await page.eval("document.querySelector('.st-save-settings').click()");
    await page.waitFor("!!document.querySelector('.st-save-settings').parentNode.querySelector('.st-form-status').dataset.saved", {what: "custom settings saved"});

    await page.eval(setInput(".st-rootrow[data-role=working] input", working));
    await page.eval(setInput(".st-rootrow[data-role=picked] input", picked));
    await page.eval(setInput(".st-rootrow[data-role=backup] input", backup));
    await page.eval("document.querySelector('.st-save-roots-only').click()");
    await page.waitFor("document.querySelector('.st-settings-recovery').dataset.state === 'ready'", {timeout: 20000, what: "valid backups listed in Settings"});

    assert(await q("document.querySelector('.st-roots-form').dataset.library === '0'"), "still no empty catalog");
    assert(!existsSync(join(var2, "state", "catalog", "okphotos.db")), "okphotos.db must not exist before restore");

    const rows = await q("[...document.querySelectorAll('.st-recovery-list .st-recovery-row')].map((r) => ({name: r.dataset.name, latest: r.dataset.latest, checked: r.querySelector('input').checked}))");
    assert(rows.length === 2, `expected 2 valid rows, got ${JSON.stringify(rows)}`);
    assert(rows[0].name === snapLatest && rows[0].latest === "1" && rows[0].checked === true, `first row should be latest valid & pre-selected: ${JSON.stringify(rows)}`);
    assert(rows[1].name === snapOlder && rows[1].latest === "0" && rows[1].checked === false, `second row should be older valid: ${JSON.stringify(rows)}`);

    const invalidText = await q("document.querySelector('.st-recovery-invalid')?.textContent || ''");
    assert(invalidText.includes(corruptName), `corrupt file should be reported as skipped: ${invalidText}`);
  });

  await check("explicit confirmed restore in Settings restores catalog and keeps settings + roots", async () => {
    await page.eval("document.querySelector('.st-recovery-restore').click()");
    await page.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')", {what: "restore confirmation dialog"});
    assert(await q("document.activeElement?.textContent === 'Cancel'"), "Cancel must be focused by default");
    await page.press("Enter", {mods: [MOD]});
    await sleep(150);
    assert(await q("!!document.querySelector('dialog[open] .st-confirm-btn')"), "Mod+Enter must not confirm restore");
    await page.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await page.waitFor("document.querySelector('.st-settings-recovery').dataset.outcome === 'done' && document.querySelector('.st-roots-form').dataset.library === '1' && !!document.querySelector('.st-recovery-outcome')", {timeout: 30000, what: "restore completed"});

    const outcomeText = await q("document.querySelector('.st-recovery-outcome').textContent");
    assert(/Catalog restored/.test(outcomeText) && outcomeText.includes(snapLatest) && /1 photos/.test(outcomeText), outcomeText);

    const st = (await d2.api("GET", "/api/status")).data;
    assert(st.library && st.library.assets === 1, `status after restore: ${JSON.stringify(st)}`);
    const cfg = (await d2.api("GET", "/api/settings")).data;
    assert(cfg.watchdog_seconds === 77 && cfg.apply.policy === "scheduled", `settings overwritten: ${JSON.stringify(cfg)}`);
    const cfgRaw = JSON.parse(readFileSync(join(var2, "state", "config.json"), "utf8"));
    assert(cfgRaw.roots.working === working && cfgRaw.roots.picked === picked && cfgRaw.roots.backup === backup, `roots: ${JSON.stringify(cfgRaw.roots)}`);
  });

  await check("folder picker navigates via GET /api/fs/list and fills Working folder", async () => {
    await page.eval("document.querySelector('.st-browse-root[data-role=working]').click()");
    await page.waitFor("!!document.querySelector('dialog.st-picker-dialog[open]')", {what: "folder picker open"});
    await page.eval(`(() => {
      const i = document.querySelector('dialog.st-picker-dialog .st-picker-input');
      i.value = ${JSON.stringify(storageBase)};
      i.dispatchEvent(new Event('input'));
      document.querySelector('dialog.st-picker-dialog .st-picker-bar button').click();
      return true;
    })()`);
    await page.waitFor(`!!document.querySelector('dialog.st-picker-dialog .st-picker-row[data-path=${JSON.stringify(working)}]')`, {what: "working subfolder listed"});
    await page.eval(`document.querySelector('dialog.st-picker-dialog .st-picker-row[data-path=${JSON.stringify(working)}]').click()`);
    await page.waitFor(`document.querySelector('dialog.st-picker-dialog .st-picker-current').textContent === ${JSON.stringify(working)}`, {what: "working selected in picker"});
    await page.eval("document.querySelector('dialog.st-picker-dialog .dialog-footer button.primary').click()");
    await page.waitFor(`!document.querySelector('dialog.st-picker-dialog[open]') && document.querySelector('.st-rootrow[data-role=working] input').value === ${JSON.stringify(working)}`, {what: "working input populated"});
  });

  await check("temp var storage picker saves effective custom folder immediately and explains scope", async () => {
    await page.waitFor("!!document.querySelector('.st-temp-effective')", {timeout: 15000, what: "temp section loaded after restore"});
    await page.eval("document.querySelector('.st-browse-temp').click()");
    await page.waitFor("!!document.querySelector('dialog.st-picker-dialog[open]')", {what: "temp folder picker open"});
    await page.eval(`(() => {
      const i = document.querySelector('dialog.st-picker-dialog .st-picker-input');
      i.value = ${JSON.stringify(customTemp)};
      i.dispatchEvent(new Event('input'));
      document.querySelector('dialog.st-picker-dialog .st-picker-bar button').click();
      return true;
    })()`);
    await page.waitFor(`document.querySelector('dialog.st-picker-dialog .st-picker-current').textContent === ${JSON.stringify(customTemp)}`, {what: "temp path loaded"});
    await page.eval("document.querySelector('dialog.st-picker-dialog .dialog-footer button.primary').click()");
    await page.waitFor(`!document.querySelector('dialog.st-picker-dialog[open]') && document.querySelector('.st-temp-input').value === ${JSON.stringify(customTemp)}`, {what: "temp input filled"});
    await page.eval("document.querySelector('.st-save-temp').click()");
    await page.waitFor(`document.querySelector('.st-temp-effective')?.textContent === ${JSON.stringify(customTemp)} && document.querySelector('.st-temp-section').dataset.source === 'config'`, {what: "temp saved and effective"});
    const scope = await q("document.querySelector('.st-temp-scope').textContent");
    assert(/--temp/.test(scope) && /OKPHOTOS_TEMP/.test(scope) && /immediately/.test(scope), scope);
    const tmp = (await d2.api("GET", "/api/storage/temp")).data;
    assert(tmp.effective_path === customTemp && tmp.source === "config", `temp path not saved: ${JSON.stringify(tmp)}`);
  });

  await check("zero uncaught exceptions, console errors, or CSP violations", async () => {
    const probs = [...page.problems.map((x) => `${x.kind}: ${x.text}`), ...(await page.eval("window.__csp || []")).map((c) => `csp: ${c}`)];
    assert(!probs.length, probs.join("\n"));
  });
} catch (err) {
  failures.push(`fatal: ${err.message}`);
  console.error(err);
} finally {
  if (browser) await browser.close().catch(() => {});
  if (d1) await d1.stop().catch(() => {});
  if (d2) await d2.stop().catch(() => {});
  rmSync(scratch, {recursive: true, force: true});
}

console.log(`recovery smoke: ${passed} passed, ${failures.length} failed`);
if (failures.length) {
  for (const f of failures) console.error("  " + f);
  process.exit(1);
}
