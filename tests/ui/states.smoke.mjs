// tests/ui/states.smoke.mjs - the empty, error and offline states of WP-E2 against the real
// daemon: each must show something sensible and recover by itself.
//
//   - no library (first run): every module says what to do and links to Settings;
//   - a library without roots (a restored or seeded catalog): the status does not promise a plan
//     the daemon cannot compute, and Storage says why;
//   - a root goes offline (its marker vanishes) and comes back: status, Storage and Settings
//     follow it, and nothing is attempted on it;
//   - a job fails (a backup with the backup root offline): the failure and its code are shown,
//     and Activity lists the failed job;
//   - the event stream drops (network off) while marks change elsewhere: the page says so, and on
//     reconnect it refetches what it shows (there is no replay);
//   - the daemon restarts under the open page (Library, then Develop): the page shows it offline,
//     reconnects, refetches, and Develop reopens its session and paints again.
//
//   node tests/ui/states.smoke.mjs --daemon build/okphotos-native [--shots DIR]
import {renameSync, existsSync} from "node:fs";
import {join} from "node:path";
import {harness, assert, tcpProxy} from "./lib/e2.mjs";

const h = await harness("states");
const conn = "document.querySelector('.status-conn')?.textContent";
// Failed requests while a daemon is down or a root is offline are expected; anything else is not.
const allowDown = (f) => f.status === 0 || f.status === 503 || f.status === 409 || f.status === 404;

try {
  // ---- no library ----------------------------------------------------------------------------
  const fresh = await h.daemon({label: "fresh"});
  await h.check("no library: every module explains the first run and offers the way to Settings", async () => {
    const page = await h.page(`${fresh.base}/?mock=0#library`, {ready: "!!document.querySelector('.lib .card.empty')"});
    const out = {};
    for (const m of ["library", "develop", "import", "storage", "backup", "settings"]) {
      await page.eval(`location.hash = '#${m}'`);
      await page.waitFor(`location.hash.startsWith('#${m}') && !!document.querySelector('section.module[data-module=${m}]') && !document.querySelector('section.module .module-loading') && (document.querySelector('section.module').textContent.length > 40)`, {timeout: 15000, what: `${m} mounted`});
      await page.waitFor(`/no library|first run|set (up )?the (three )?storage folders|storage folders|restore/i.test(document.querySelector('section.module').textContent)`, {timeout: 15000, what: `${m} explains the first run`});
      out[m] = await page.eval("[...document.querySelectorAll('section.module :is(.card.empty, .notice, .st-notice, .imp-nolib) :is(button, a[href])')].map((b) => b.textContent.trim()).filter(Boolean)");
    }
    for (const m of ["library", "import"]) assert(/Set storage folders/.test(out[m].join("|")) && /Restore a backup/.test(out[m].join("|")), `${m} first-run actions: ${out[m].join("|")}`);
    h.note(`first-run actions: ${Object.entries(out).map(([m, a]) => `${m}: ${a.join(", ") || "–"}`).join("; ")}`);
    await page.eval("location.hash = '#library'");
    await page.waitFor("!!document.querySelector('.lib .card.empty button.primary')");
    await page.eval("document.querySelector('.lib .card.empty button.primary').click()");
    await page.waitFor("location.hash.startsWith('#settings') && !!document.querySelector('.st-rootform, .st-rootrow')", {what: "Settings with the root form"});
    assert(await page.eval("/no library/.test(document.querySelector('.status-area').textContent)"), "status says no library");
    await h.shot(page, "states-no-library.png");
    await h.clean(page, "no library", {
      // C daemon (native/EXISTING.md "First start") returns 409 no_library for catalog routes and
      // 503 unavailable for pre-library non-catalog routes until a library exists.
      allow: (f) => f.status === 409 || (f.status === 503 && /^\/api\/(fs\/list|import\/sources|storage\/(cache|temp)|dev\/chart)(\?|$)/.test(f.url)),
    });
    await page.close();
  });

  // ---- a library without roots ------------------------------------------------------------------
  let seeded = null;
  await h.check("a library without roots: no promised plan; Storage says the roots are missing", async () => {
    seeded = await h.daemon({label: "noroots", seed: {assets: 60}});
    const st = (await seeded.api("GET", "/api/status")).data.library;
    const plan = await seeded.api("GET", "/api/storage/plan");
    h.note(`daemon: status pending_ops ${st.pending_ops}, plan ${plan.status} ${plan.data.error || ""}`);
    const page = await h.page(`${seeded.base}/?mock=0#library/grid`, {ready: "!!document.querySelector('.lib[data-ready]') && document.querySelectorAll('.lib-cell').length > 0"});
    await page.waitFor("!!document.querySelector('.status-chip[data-pending]')");
    const chip = await page.eval("({text: document.querySelector('.status-chip[data-pending]').textContent, pending: document.querySelector('.status-chip[data-pending]').dataset.pending, href: document.querySelector('.status-chip[data-pending]').getAttribute('href')})");
    assert(/no roots/.test(chip.text) && chip.pending === "0" && chip.href === "#settings", `status chip ${JSON.stringify(chip)}`);
    await page.eval("location.hash = '#storage'");
    await page.waitFor("!!document.querySelector('.st-page[data-ready]')", {timeout: 15000});
    await page.waitFor("/not (set|configured)|set the storage folders|Settings/i.test(document.querySelector('.st-page').textContent)", {what: "Storage explains the missing roots"});
    const text = await page.eval("document.querySelector('.st-page').textContent");
    assert(!/Apply\b.*\d+ operations?/.test(text), "Storage offers to apply a plan");
    await h.shot(page, "states-no-roots.png");
    // The seeded catalog has no originals and no roots: thumbnails answer 503 (or 404 no_preview).
    await h.clean(page, "no roots", {allow: (f) => (f.status === 503 && /\/api\/storage\/plan/.test(f.url)) || ([404, 503].includes(f.status) && /^\/img\//.test(f.url))});
    await page.close();
  });

  // ---- a root goes offline and comes back -------------------------------------------------------
  const lib = await h.daemon({label: "roots", roots: true, seed: null});
  await h.check("root offline: status, Storage and Settings follow the marker; Probe is disabled; it comes back", async () => {
    const page = await h.page(`${lib.base}/?mock=0#storage`, {ready: "!!document.querySelector('.st-page[data-ready]') && document.querySelectorAll('.st-root[data-state=online]').length === 3"});
    const marker = join(lib.roots.working, ".okphotos");
    renameSync(marker, `${marker}-hidden`);
    // C checks roots live on use (native/EXISTING.md) rather than via a background poll thread;
    // touching /api/storage/plan triggers live observation and emits the `root` SSE event.
    await lib.api("GET", "/api/storage/plan");
    await page.waitFor("document.querySelector('.root-pip[data-role=working]')?.dataset.state === 'offline' && document.querySelector('.st-root[data-role=working]')?.dataset.state === 'offline'", {timeout: 30000, what: "working shown offline"});
    await h.shot(page, "states-root-offline.png");
    await page.eval("location.hash = '#settings'");
    await page.waitFor("!!document.querySelector('.st-rootrow[data-role=working]') && document.querySelector('.st-rootrow[data-role=working] .st-probe-btn').disabled && !document.querySelector('.st-rootrow[data-role=working] .st-probe-reason').hidden", {timeout: 15000, what: "Probe disabled with a reason"});
    renameSync(`${marker}-hidden`, marker);
    await lib.api("GET", "/api/storage/plan");
    await page.waitFor("document.querySelector('.root-pip[data-role=working]')?.dataset.state === 'online' && !document.querySelector('.st-rootrow[data-role=working] .st-probe-btn').disabled", {timeout: 30000, what: "working online again"});
    await h.clean(page, "root offline", {allow: (f) => f.status === 503});
    await page.close();
  });

  await h.check("a failed job: a backup with the backup root offline fails with root_offline, shown plainly and in Activity", async () => {
    const page = await h.page(`${lib.base}/?mock=0#backup`, {ready: "!!document.querySelector('.st-page[data-ready]')"});
    const marker = join(lib.roots.backup, ".okphotos");
    renameSync(marker, `${marker}-hidden`);
    try {
      // Before the daemon notices, Back up now is still enabled: the job then fails.
      await page.eval("document.activeElement?.blur?.(); true");
      await page.press("b");
      await page.waitFor("!!document.querySelector('.st-backup-failure[data-code=root_offline]') || /root_offline|backup root is (not online|offline)/i.test(document.querySelector('.st-page').textContent)", {timeout: 30000, what: "root_offline shown"});
      await h.shot(page, "states-backup-failed.png");
      await page.eval("location.hash = '#settings/activity'");
      await page.waitFor("[...document.querySelectorAll('.activity-job')].some((j) => /backup/i.test(j.textContent) && /fail/i.test(j.textContent))", {timeout: 15000, what: "a failed backup in Activity"});
    } finally {
      if (existsSync(`${marker}-hidden`)) renameSync(`${marker}-hidden`, marker);
    }
    await h.clean(page, "failed job", {allow: (f) => f.status === 503});
    await page.close();
  });

  // ---- the event stream drops --------------------------------------------------------------------
  const big = await h.daemon({label: "seeded", seed: {assets: 60, originals: true}});
  await h.check("SSE dropped: the page says so; marks changed meanwhile are shown after the reconnect", async () => {
    // The page talks to the daemon through a proxy that can cut its connections.
    const proxy = await tcpProxy(big.port);
    try {
      const page = await h.page(`${proxy.base}/?mock=0#library/grid?sort=name:asc`, {ready: "!!document.querySelector('.lib[data-ready]') && document.querySelectorAll('.lib-cell').length > 0"});
      await page.waitFor(`${conn} === 'live'`, {what: "live"});
      const id = await page.eval("okphotosLibrary.source.ids[0]");
      proxy.pause();
      await page.waitFor(`${conn} !== 'live'`, {timeout: 15000, what: "not live"});
      const shown = await page.eval(conn);
      const r = await big.api("POST", "/api/assets/marks", {ids: [id], rating: 5});
      assert(r.status === 200, `marks ${r.status}`);
      await h.shot(page, "states-sse-down.png");
      proxy.resume();
      await page.waitFor(`${conn} === 'live'`, {timeout: 40000, what: "live again"});
      await page.waitFor(`okphotosLibrary.source.get(${id})?.rating === 5 && okphotosLibrary.grid.cellFor(${id})?.querySelector('.lib-marks')?.dataset.rating === '5'`, {timeout: 15000, what: "the change made while down"});
      h.note(`while the stream was cut the status read "${shown}"`);
      await h.clean(page, "SSE dropped", {allow: allowDown});
      await page.close();
    } finally {
      await proxy.close();
    }
  });

  // ---- the daemon restarts under the open page ---------------------------------------------------
  await h.check("daemon restart under Library: offline shown, then live; the grid refetches", async () => {
    const page = await h.page(`${big.base}/?mock=0#library/grid?sort=name:asc`, {ready: "!!document.querySelector('.lib[data-ready]') && document.querySelectorAll('.lib-cell').length > 0"});
    await page.waitFor(`${conn} === 'live'`);
    const id = await page.eval("okphotosLibrary.source.ids[1]");
    await big.stop();
    await page.waitFor(`${conn} === 'offline' || ${conn} === 'connecting'`, {timeout: 30000, what: "offline shown"});
    await h.shot(page, "states-daemon-down.png");
    // A change the page cannot have seen: made right after the restart, before it reconnects.
    await big.start();
    await big.api("POST", "/api/assets/marks", {ids: [id], flag: "reject"});
    await page.waitFor(`${conn} === 'live'`, {timeout: 40000, what: "live after the restart"});
    await page.waitFor(`okphotosLibrary.source.get(${id})?.flag === 'reject'`, {timeout: 15000, what: "the grid shows the change"});
    const p = await page.problemList();
    assert(!p.length, p.join("\n"));
    await page.close();
  });

  await h.check("daemon restart under Develop: the session is reopened and a slider renders again", async () => {
    const page = await h.page(`${big.base}/?mock=0#library/grid?sort=name:asc`, {ready: "!!document.querySelector('.lib[data-ready]') && document.querySelectorAll('.lib-cell').length > 0"});
    // A developable photo of the seeded library.
    const i = await page.eval("(() => { const L = okphotosLibrary; for (let k = 0; k < L.source.count; k++) { const a = L.source.get(L.source.ids[k]); if (a && a.develop?.ok) return k; } return -1; })()");
    assert(i >= 0, "no developable photo");
    await page.eval(`location.hash = '#develop?id=' + okphotosLibrary.source.ids[${i}]`);
    await page.waitFor("okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1", {timeout: 30000, what: "first frame"});
    const session = await page.eval("okDevelop.state.session");
    await big.stop();
    await page.waitFor(`${conn} === 'offline' || ${conn} === 'connecting'`, {timeout: 30000});
    await big.start();
    await page.waitFor(`${conn} === 'live'`, {timeout: 40000, what: "live"});
    const frames = await page.eval("Number(document.querySelector('.dev-canvas').dataset.frames)");
    await page.eval("okDevelop.instance.setParam('exposure', 0.4); true");
    await page.waitFor(`Number(document.querySelector('.dev-canvas').dataset.frames) > ${frames} && okDevelop.state.session && okDevelop.state.session !== ${JSON.stringify(session)}`, {timeout: 30000, what: "a new frame from a reopened session"});
    await page.waitFor("okDevelop.state.saveState === 'saved'", {timeout: 20000, what: "edit saved after the restart"});
    await h.shot(page, "states-develop-after-restart.png");
    const p = await page.problemList();
    assert(!p.length, p.join("\n"));
    await page.close();
  });
} catch (err) {
  h.fail(err);
}
await h.finish();
