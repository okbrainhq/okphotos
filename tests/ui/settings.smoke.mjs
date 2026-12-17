// tests/ui/settings.smoke.mjs - browser pass over Settings / Activity (WP-D5), headless Chromium
// through tests/ui/lib/cdp.mjs, against the in-browser mock (?mock=1), plus a mount check against
// the daemon (?mock=0).
//
//   node tests/ui/settings.smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR]
//
// Checks: the first run (no library: the other modules point here; the first save of the three
// folders creates the library), path checks before saving, errors on the field of the role they
// name (root_invalid, root_foreign), the marker confirmation (never the default), a failing probe
// (what was checked, what failed, what was not reached) and a passing one; the settings form
// (client checks, the server's 400 on its dotted field, a minimal PUT); an offline root (Probe
// disabled with the reason, nothing sent for it); Activity (a running job, Cancel, its log);
// no exceptions, console errors or CSP violations.
import {harness, assert, sleep, MOD} from "./lib/d5.mjs";

const h = await harness("settings");
const setInput = (sel, value) => `(() => { const i = document.querySelector(${JSON.stringify(sel)}); i.value = ${JSON.stringify(value)}; i.dispatchEvent(new Event('input')); return true; })()`;

try {
  console.log(`settings smoke: first run (${h.base}/?mock=1&mock_library=0#storage)`);
  const page = await h.open("?mock=1&mock_library=0&mock_speed=2#storage");
  const q = page.q;

  await h.check("first run: Storage and Backup point at Settings, where the roots are set", async () => {
    await page.waitFor("document.querySelector('.st-unavailable')?.dataset.reason === 'no_library'", {what: "no_library state"});
    assert(await q("!!document.querySelector('.st-unavailable a[href=\"#settings\"]') && !!document.querySelector('.st-unavailable a[href=\"#backup/restore\"]')"), "links");
    await page.eval("document.querySelector('.st-unavailable a[href=\"#settings\"]').click()");
    await page.waitFor("location.hash === '#settings' && !!document.querySelector('.st-page[data-module=settings][data-ready]') && !document.querySelector('.st-firstrun').hidden", {what: "Settings with the first-run notice"});
    assert(/Create the library/.test(await q("document.querySelector('.st-save-roots').textContent")), "save says it creates the library");
  });

  await h.check("paths are checked before saving; rule violations land on the field of their role", async () => {
    await page.eval(setInput(".st-rootrow[data-role=working] input", "/mnt/nas/nothere"));
    await page.waitFor("/Folder not found or storage unavailable\\./.test(document.querySelector('.st-rootrow[data-role=working] .st-precheck').textContent)", {what: "precheck: missing"});
    await page.eval(setInput(".st-rootrow[data-role=working] input", "/mnt/nas/photos"));
    await page.waitFor("/Folder found/.test(document.querySelector('.st-rootrow[data-role=working] .st-precheck').textContent)", {what: "precheck: found"});
    await page.eval(setInput(".st-rootrow[data-role=picked] input", "relative/picked"));
    await page.eval(setInput(".st-rootrow[data-role=backup] input", "/mnt/nas/photos/backup"));
    const t0 = await page.now();
    await page.eval("document.querySelector('.st-save-roots').click()");
    await page.waitFor("/absolute/.test(document.querySelector('.st-rootrow[data-role=picked] .st-field-error').textContent)", {what: "picked: not absolute"});
    assert(!(await page.requests(t0)).some((r) => r.method === "PUT"), "client checks stop the request");
    await page.eval(setInput(".st-rootrow[data-role=picked] input", "/mnt/nas/photos-picked"));
    await page.eval("document.querySelector('.st-save-roots').click()");
    await page.waitFor("/Inside the working folder/.test(document.querySelector('.st-rootrow[data-role=backup] .st-field-error').textContent)", {what: "backup: overlap"});
    // The server's own rules: a foreign marker on the backup path.
    await page.eval(setInput(".st-rootrow[data-role=backup] input", "/mnt/nas/backup"));
    await page.eval("document.querySelector('.st-save-roots').click()");
    await page.waitFor("/root_foreign/.test(document.querySelector('.st-rootrow[data-role=backup] .st-field-error').textContent)", {what: "root_foreign on the backup field"});
    assert(await q("document.querySelector('.st-rootrow[data-role=backup] input').getAttribute('aria-invalid') === 'true'"), "aria-invalid");
  });

  await h.check("markers: an explicit confirmation (never the default), then the library is created and each folder probed: one fails, two pass", async () => {
    await page.eval("okphotosMock.control.state.storage.probeFail.set('picked', {step: 'rename', error: 'rename refused: EXDEV across the mount'}); true");
    await page.eval(setInput(".st-rootrow[data-role=backup] input", "/mnt/mock/okphotos-backup"));
    const t0 = await page.now();
    await page.eval("document.querySelector('.st-save-roots').click()");
    await page.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')", {what: "marker dialog"});
    const text = await q("document.querySelector('dialog[open]').textContent");
    assert(/unmounted mount point/.test(text) && /Working/.test(text) && /Picked/.test(text), text);
    assert(await q("document.activeElement?.textContent === 'Cancel'"), "Cancel focused");
    await page.press("Enter", {mods: [MOD]});
    await sleep(150);
    assert((await page.requests(t0)).filter((r) => r.method === "PUT").length === 1, "Mod+Enter confirmed the markers");
    await page.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await page.waitFor("document.querySelector('.st-roots-form').dataset.library === '1'", {what: "library created"});
    const puts = (await page.requests(t0)).filter((r) => r.method === "PUT" && r.path === "/api/storage/roots");
    assert(puts.length === 2 && !puts[0].body.create_markers && puts[1].body.create_markers === true, JSON.stringify(puts.map((p) => p.body)));
    await page.waitFor("['working', 'picked', 'backup'].every((r) => !!document.querySelector(`.st-rootrow[data-role=${r}]`).dataset.probe)", {timeout: 20000, what: "three probe results"});
    const probes = await q("['working', 'picked', 'backup'].map((r) => document.querySelector(`.st-rootrow[data-role=${r}]`).dataset.probe).join()");
    await page.waitFor("document.querySelectorAll('.status-roots .root-pip.tone-good').length === 3", {what: "the status area shows the new library's roots"});
    assert(probes === "ok,failed,ok", probes);
    const picked = await q("({text: document.querySelector('.st-rootrow[data-role=picked] .st-probe').textContent, rename: document.querySelector('.st-rootrow[data-role=picked] [data-step=rename]').dataset.ok, remove: document.querySelector('.st-rootrow[data-role=picked] [data-step=remove]').dataset.ok, mtime: document.querySelector('.st-rootrow[data-role=working] [data-step=mtime]').dataset.ok})");
    assert(/probe failed/.test(picked.text) && /Rename \(rename refused: EXDEV across the mount\)/.test(picked.text) && /Not reached: remove/.test(picked.text), picked.text);
    assert(picked.rename === "false" && picked.remove === "skipped", JSON.stringify(picked));
    assert(picked.mtime === "false" && /Informational/.test(await q("document.querySelector('.st-rootrow[data-role=working] .st-probe').textContent")), "mtime is informational");
    await h.shot(page, "settings-probe.png");
    // Probe again: it passes.
    await page.eval("document.querySelector('.st-rootrow[data-role=picked] .st-probe').scrollIntoView(); document.querySelector('.st-probe-btn[data-role=picked]').click()");
    await page.waitFor("document.querySelector('.st-rootrow[data-role=picked]').dataset.probe === 'ok'", {timeout: 15000, what: "picked probe passes"});
  });

  await h.check("an offline root: Probe disabled with the reason; probing all leaves it out", async () => {
    await page.eval("okphotosMock.control.setRootState('working', 'offline', 'marker missing'); true");
    await page.waitFor("document.querySelector('.st-rootrow[data-role=working]').dataset.state === 'offline' && document.querySelector('.st-probe-btn[data-role=working]').disabled", {what: "working offline"});
    assert(/Probe is not possible: the working folder is offline \(marker missing\)/.test(await q("document.querySelector('.st-rootrow[data-role=working] .st-probe-reason').textContent")), "reason");
    const t0 = await page.now();
    await page.eval("document.activeElement?.blur(); true");
    await page.press("P", {mods: ["Shift"]});
    await page.waitFor(`window.__reqSince(${t0}).filter((r) => r.path === '/api/storage/roots/probe').length === 2 && !document.querySelector('.st-probe-btn[data-role=picked]').disabled && !document.querySelector('.st-probe-btn[data-role=backup]').disabled`, {timeout: 15000, what: "probes ran"});
    const sent = (await page.requests(t0)).filter((r) => r.path === "/api/storage/roots/probe").map((r) => r.body.role);
    assert(sent.length === 2 && !sent.includes("working"), `probe requests ${sent}`);
    await page.eval("okphotosMock.control.setRootState('working', 'online'); true");
  });

  await h.check("optional previews root: hidden Build button when unset, confirmed save shows Build Missing Previews and runs job, clearing unsets it", async () => {
    assert(await q("document.querySelector('.st-build-previews-btn').hidden"), "Build Missing Previews hidden when unset");
    await page.eval(setInput(".st-rootrow[data-role=previews] input", "okdisk://nas:8773/Photos/previews"));
    const t0 = await page.now();
    await page.eval("document.querySelector('.st-save-roots').click()");
    await page.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')", {what: "previews marker dialog"});
    assert(/Previews/.test(await q("document.querySelector('dialog[open]').textContent")), "dialog names Previews");
    await page.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await page.waitFor("document.querySelector('.st-rootrow[data-role=previews]').dataset.state === 'online' && !document.querySelector('.st-build-previews-btn').hidden && !document.querySelector('.st-build-previews-btn').disabled", {timeout: 15000, what: "previews online and Build Missing Previews enabled"});
    await page.waitFor("document.querySelector('.status-roots .root-pip[data-role=previews].tone-good') !== null", {what: "PR pip shown in status bar"});
    const tBuild = await page.now();
    await page.eval("document.querySelector('.st-build-previews-btn').click()");
    await page.waitFor("document.querySelector('.st-rootrow[data-role=previews] .st-job')?.dataset.state === 'done'", {timeout: 15000, what: "Build Missing Previews job completes"});
    const buildReq = (await page.requests(tBuild)).find((r) => r.method === "POST" && r.path === "/api/storage/previews/build");
    assert(buildReq && JSON.stringify(buildReq.body) === "{}", `unexpected build request: ${JSON.stringify(buildReq)}`);
    // Clear previews input and save -> sends previews: null, hides button and removes PR pip.
    await page.eval(setInput(".st-rootrow[data-role=previews] input", ""));
    const tClear = await page.now();
    await page.eval("document.querySelector('.st-save-roots').click()");
    await page.waitFor("document.querySelector('.st-rootrow[data-role=previews]').dataset.state === 'unset' && document.querySelector('.st-build-previews-btn').hidden", {timeout: 10000, what: "previews unset"});
    const clearReq = (await page.requests(tClear)).find((r) => r.method === "PUT" && r.path === "/api/storage/roots");
    assert(clearReq && clearReq.body.previews === null, `expected previews: null, got ${JSON.stringify(clearReq?.body)}`);
    await page.waitFor("document.querySelector('.status-roots .root-pip[data-role=previews]') === null", {what: "PR pip hidden when unset"});
  });

  await h.check("settings: client checks and the server's 400 on the dotted field; Save sends only what changed", async () => {
    await page.eval(setInput("[data-param=watchdog_seconds] input", "3"));
    await page.eval("document.querySelector('.st-save-settings').click()");
    await page.waitFor("/5 to 600/.test(document.querySelector('[data-param=watchdog_seconds] .st-field-error').textContent)", {what: "watchdog error"});
    await page.eval(setInput("[data-param=watchdog_seconds] input", "45"));
    await page.eval(setInput("[data-param=\"cache.inbox_min_free_bytes\"] input", "0.5"));
    await page.eval("document.querySelector('.st-save-settings').click()");
    await page.waitFor("/cache.inbox_min_free_bytes/.test(document.querySelector('[data-param=\"cache.inbox_min_free_bytes\"] .st-field-error').textContent)", {what: "server 400 on the inbox reserve field"});
    assert(await q("document.activeElement === document.querySelector('[data-param=\"cache.inbox_min_free_bytes\"] input')"), "focus on the field");
    await page.eval(setInput("[data-param=\"cache.inbox_min_free_bytes\"] input", "20"));
    await page.eval(setInput("[data-param=\"cache.previews_cap_bytes\"] input", "25"));
    await page.eval("document.querySelector('[data-param=\"apply.policy\"] [data-value=idle]').click()");
    await page.eval(setInput("[data-param=\"apply.idle_minutes\"] input", "30"));
    await page.eval("document.querySelector('[data-param=auto_demote] input').click()");
    const t0 = await page.now();
    await page.eval("document.querySelector('[data-param=\"apply.idle_minutes\"] input').focus()");
    await page.press("s", {mods: [MOD]});
    await page.waitFor("!!document.querySelector('.st-save-settings').parentNode.querySelector('.st-form-status').dataset.saved", {what: "saved"});
    const put = (await page.requests(t0)).find((r) => r.method === "PUT" && r.path === "/api/settings");
    assert(JSON.stringify(put.body) === JSON.stringify({apply: {policy: "idle", idle_minutes: 30}, auto_demote: true, watchdog_seconds: 45, cache: {previews_cap_bytes: 25e9}}), JSON.stringify(put.body));
    const s = (await page.api("GET", "/api/settings")).data;
    assert(s.apply.policy === "idle" && s.auto_demote === true && s.cache.previews_cap_bytes === 25e9 && s.cache.originals_cap_bytes === 0, JSON.stringify(s));
  });

  await h.check("STATE and CACHE locations are shown", async () => {
    const t = await q("document.querySelector('.st-locations').textContent");
    assert(/STATE.*\/home\/mock\/\.local\/share\/okphotos\/state/.test(t) && /CACHE.*\/home\/mock\/\.cache\/okphotos/.test(t) && /free of/.test(t), t);
  });

  await h.check("the cheat sheet lists the Settings keys; System and UI kit tabs stay", async () => {
    await page.eval("document.activeElement?.blur(); true");
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
    const text = await q("document.querySelector('dialog.cheat-dialog').textContent");
    for (const want of ["Save the settings", "Save the storage folders", "Probe every online storage folder", "Refresh the job list", "Activity tab"]) assert(text.includes(want), `cheat sheet lacks "${want}"`);
    await page.press("Escape");
    await page.press("3");
    await page.waitFor("/okphotos|0\\.1/.test(document.querySelector('[role=tabpanel]:not([hidden]) dl.kv')?.textContent || '')", {what: "system tab"});
    await page.press("4");
    await page.waitFor("!!document.querySelector('[role=tabpanel]:not([hidden]) .kit-grid')", {what: "UI kit"});
  });
  await h.noProblems(page, "mock pass");

  // ---- Activity on a library with photos (a deep verify runs long enough to cancel) ------------
  const apage = await h.open("?mock=1&mock_assets=5000#settings/activity");
  await h.check("Activity: a running job with progress, Cancel, and its log", async () => {
    const r = await apage.api("POST", "/api/storage/verify", {depth: "deep"});
    await apage.eval("document.activeElement?.blur(); true"); // keys do not fire while typing in a field
    await apage.press("2");
    await apage.waitFor(`document.querySelector('.activity-job[data-job="${r.data.job_id}"]')?.dataset.state === 'running'`, {what: "running job listed"});
    await apage.eval(`document.querySelector('.activity-job[data-job="${r.data.job_id}"] .st-job-log').click()`);
    await apage.waitFor(`/storage_verify started/.test(document.querySelector('.activity-job[data-job="${r.data.job_id}"] .st-log')?.textContent || '')`, {what: "log"});
    await apage.eval(`document.querySelector('.activity-job[data-job="${r.data.job_id}"] .st-job-cancel').click()`);
    await apage.waitFor(`document.querySelector('.activity-job[data-job="${r.data.job_id}"]').dataset.state === 'cancelled'`, {timeout: 10000, what: "cancelled"});
    await apage.waitFor(`/cancel requested/.test(document.querySelector('.activity-job[data-job="${r.data.job_id}"] .st-log').textContent)`, {what: "the log follows the job"});
    assert(await apage.q(`document.querySelector('.activity-job[data-job="${r.data.job_id}"] .st-job-cancel').hidden`), "no Cancel on a finished job");
    // Filter: failed only.
    await apage.eval("document.querySelector('.st-activity [data-value=failed]').click()");
    await apage.waitFor("[...document.querySelectorAll('.st-joblist .activity-job')].every((j) => j.dataset.state === 'failed')", {what: "failed filter"});
    await apage.eval("document.querySelector('.st-activity [data-value=all]').click()");
    await h.shot(page, "settings-activity.png");
  });

  await h.check("Activity: an import held by a full inbox reads as paused, as in the Import view", async () => {
    const id = await apage.eval(`(async () => {
      const api = async (method, path, body) => (await okphotosMock.fetch(path, {method, headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: body ? JSON.stringify(body) : undefined})).json();
      const sc = await api('POST', '/api/import/scan', {source: '/media/mock/ARCHIVE', dest_folder: 'Archive'});
      for (let i = 0; i < 400; i++) { if ((await api('GET', '/api/import/scan/' + sc.scan_id)).state === 'done') break; await new Promise((r) => setTimeout(r, 25)); }
      okphotosMock.control.state.importer.holdInbox(true);
      return (await api('POST', '/api/import', {scan_id: sc.scan_id, exclude: []})).job_id;
    })()`);
    const row = `document.querySelector('.activity-job[data-job="${id}"]')`;
    await apage.waitFor(`${row}?.dataset.paused === 'true' && ${row}.querySelector('.badge').textContent === 'paused'`, {timeout: 10000, what: "paused import"});
    assert(/Paused: the inbox is full/.test(await apage.q(`${row}.querySelector('.st-job-line').textContent`)), "pause reason in the row");
    await apage.eval("(okphotosMock.control.state.importer.holdInbox(false), true)");
    await apage.waitFor(`${row}.dataset.paused === 'false'`, {timeout: 10000, what: "resumes"});
    await apage.eval(`document.querySelector('.activity-job[data-job="${id}"] .st-job-cancel')?.click(); true`);
  });

  await h.noProblems(apage, "activity pass");

  // ---- the daemon ----------------------------------------------------------------------------
  console.log(`settings smoke: daemon pass (${h.base}/?mock=0#settings)`);
  const dpage = await h.open("?mock=0#settings");
  await h.check("on the daemon Settings mounts (roots and settings, or why not)", async () => {
    await dpage.waitFor("!!document.querySelector('.st-roots-form')");
    const state = await dpage.q("document.querySelector('.st-unavailable')?.dataset.reason || (document.querySelector('.st-roots-form').dataset.library === '1' ? 'library' : 'first run')");
    h.note(`daemon: ${state}`);
  });
  await h.noProblems(dpage, "daemon pass");
  await h.check("on the daemon with scratch roots Settings shows the library's roots", async () => {
    const body = await h.setupLibrary();
    const lpage = await h.open("?mock=0#settings");
    await lpage.waitFor("document.querySelector('.st-roots-form')?.dataset.library === '1'", {what: "library in the roots form"});
    const shown = await lpage.q("[...document.querySelectorAll('.st-roots-form input')].map((i) => i.value).join('|')");
    for (const r of body.roots) if (r.path) assert(shown.includes(r.path), `${r.role} path ${r.path} not shown: ${shown}`);
    const p = await lpage.problemList();
    assert(!p.length, p.join("\n"));
  });
} catch (err) {
  h.fail(err);
}
await h.finish();
