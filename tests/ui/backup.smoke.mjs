// tests/ui/backup.smoke.mjs - browser pass over the Backup module (WP-D5), headless Chromium
// through tests/ui/lib/cdp.mjs, against the in-browser mock (?mock=1), plus a mount check against
// the daemon (?mock=0).
//
//   node tests/ui/backup.smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR]
//
// Checks: the snapshot list with states and the latest marker; Back up now with progress and
// its result; with the backup root offline the button is disabled with the reason, nothing is
// sent, and a backup that could not run shows `root_offline` plainly; schedule and retention
// changes (client checks and the server's 400 on the named field); the full restore flow (pick
// a root and a snapshot, see what is replaced, typed confirmation that is never the default,
// progress through the 503 window with the event stream dropped, result and the "reconcile
// needed" notice); restore on a new install; no exceptions, console errors or CSP violations.
import {harness, assert, sleep, MOD} from "./lib/d5.mjs";

const h = await harness("backup");

try {
  console.log(`backup smoke: mock pass (${h.base}/?mock=1#backup)`);
  const page = await h.open("?mock=1&mock_assets=5000#backup");
  const q = page.q;

  await h.check("snapshots: the catalog's list with states and the latest marker", async () => {
    const server = (await page.api("GET", "/api/backup")).data;
    await page.waitFor(`document.querySelectorAll('.st-snapshots tbody tr').length === ${server.snapshots.length}`, {what: "snapshot rows"});
    const latest = await q("[...document.querySelectorAll('.st-snapshots tr[data-latest=\"1\"]')].map((r) => r.dataset.name)");
    assert(latest.length === 1 && latest[0] === server.last.name, `latest ${latest}`);
    assert(await q("[...document.querySelectorAll('.st-snapshots tbody tr')].every((r) => r.dataset.state === 'ok')"), "states");
    assert(/idle/.test(await q("document.querySelector('.st-backup-state').textContent")), "state idle");
  });

  await h.check("Back up now (B): progress, then the snapshot and what retention pruned", async () => {
    const n0 = await q("document.querySelectorAll('.st-snapshots tbody tr').length");
    const t0 = await page.now();
    await page.press("b");
    await page.waitFor("document.querySelector('.st-backup .st-job')?.dataset.state === 'running'", {what: "running"});
    await page.waitFor("document.querySelector('.st-run-result')?.dataset.outcome === 'done'", {timeout: 15000, what: "backup done"});
    const text = await q("document.querySelector('.st-run-result').textContent");
    assert(/Backup written: okphotos-\d{8}T\d{6}Z\.db\.gz/.test(text), text);
    const sent = (await page.requests(t0)).filter((r) => r.path === "/api/backup/run");
    assert(sent.length === 1, "one request");
    await page.waitFor(`document.querySelector('.st-snapshots tr[data-latest="1"]')?.dataset.name === ${JSON.stringify(text.match(/okphotos-\d{8}T\d{6}Z\.db\.gz/)[0])}`, {what: "new latest"});
    h.note(`${n0} snapshots before; ${text.replace(/\s+/g, " ").slice(0, 160)}`);
  });

  await h.check("backup root offline: Back up now is disabled with the reason and nothing is sent", async () => {
    const t0 = await page.now();
    await page.eval("okphotosMock.control.setRootState('backup', 'offline', 'marker missing'); true");
    await page.waitFor("document.querySelector('.st-backup-run').disabled && !document.querySelector('.st-run-reason').hidden", {what: "disabled"});
    assert(/backup root is offline.*Nothing is taken or staged/.test(await q("document.querySelector('.st-run-reason').textContent")), "reason");
    await page.press("b");
    await page.press("l");
    await sleep(200);
    const sent = (await page.requests(t0)).filter((r) => r.path.startsWith("/api/backup/run") || r.path.startsWith("/api/backup/snapshots"));
    assert(!sent.length, `requests for the offline root: ${JSON.stringify(sent)}`);
  });

  await h.check("a backup that could not run shows root_offline plainly", async () => {
    // A scheduled (or racing) backup while the root is offline: the job fails with root_offline.
    const r = await page.api("POST", "/api/backup/run", {});
    const job = await page.waitJob(r.data.job_id);
    assert(job.state === "failed" && job.error.error === "root_offline", JSON.stringify(job));
    await page.waitFor("document.querySelector('.st-backup-failure')?.dataset.code === 'root_offline'", {what: "failure notice"});
    const text = await q("document.querySelector('.st-backup-failure').textContent");
    assert(/backup root is offline/.test(text) && /Nothing was taken or staged/.test(text), text);
    assert(await q("[...document.querySelectorAll('.st-snapshots tbody tr')].every((r) => r.dataset.state !== 'local')"), "nothing staged");
    await h.shot(page, "backup-offline.png");
    await page.eval("okphotosMock.control.setRootState('backup', 'online'); true");
    await page.waitFor("!document.querySelector('.st-backup-run').disabled", {what: "enabled again"});
  });

  await h.check("schedule: client check on the field, then saved (interval and after-apply)", async () => {
    await page.eval("document.querySelector('[data-param=\"backup.schedule.mode\"] [data-value=interval]').click()");
    await page.eval("(() => { const i = document.querySelector('[data-param=\"backup.schedule.interval_minutes\"] input'); i.value = '10'; i.dispatchEvent(new Event('input')); return true; })()");
    await page.eval("document.querySelector('.st-save-schedule').click()");
    await page.waitFor("/15 to 10080/.test(document.querySelector('[data-param=\"backup.schedule.interval_minutes\"] .st-field-error').textContent)", {what: "inline error on the interval"});
    await page.eval("(() => { const i = document.querySelector('[data-param=\"backup.schedule.interval_minutes\"] input'); i.value = '120'; i.focus(); return true; })()");
    await page.eval("document.querySelector('[data-param=\"backup.schedule.after_apply\"] input').click()");
    const t0 = await page.now();
    await page.press("s", {mods: [MOD]}); // Mod+S from the field
    await page.waitFor("!!document.querySelector('.st-save-schedule').parentNode.querySelector('.st-form-status').dataset.saved", {what: "saved"});
    const sent = (await page.requests(t0)).find((r) => r.method === "PUT" && r.path === "/api/settings");
    assert(sent && sent.body.backup.schedule.mode === "interval" && sent.body.backup.schedule.interval_minutes === 120 && sent.body.backup.schedule.after_apply === true, JSON.stringify(sent));
    const s = (await page.api("GET", "/api/settings")).data.backup.schedule;
    assert(s.mode === "interval" && s.interval_minutes === 120 && s.after_apply === true, JSON.stringify(s));
    await page.waitFor("/Next/.test(document.querySelector('.st-backup-state').textContent)");
  });

  await h.check("retention: the server's 400 lands on the named field", async () => {
    await page.eval("(() => { const i = document.querySelector('[data-param=\"backup.retention.daily\"] input'); i.value = '0'; return true; })()");
    await page.eval("document.querySelector('.st-save-retention').click()");
    await page.waitFor("/backup.retention.daily/.test(document.querySelector('[data-param=\"backup.retention.daily\"] .st-field-error').textContent)", {what: "server error on the daily field"});
    assert(await q("document.querySelector('[data-param=\"backup.retention.daily\"] input').getAttribute('aria-invalid') === 'true'"), "aria-invalid");
    await page.eval("(() => { const i = document.querySelector('[data-param=\"backup.retention.daily\"] input'); i.value = '10'; return true; })()");
    await page.eval("document.querySelector('.st-save-retention').click()");
    await page.waitFor("(okphotosMock.control.state.settings.backup.retention.daily === 10)", {what: "saved retention"});
  });

  await h.check("restore: root → snapshot → what is replaced → typed confirmation → 503 window → result and reconcile notice", async () => {
    await page.eval("document.activeElement?.blur(); true"); // keys do not fire while typing in a field
    await page.press("R", {mods: ["Shift"]});
    await page.waitFor("location.hash === '#backup/restore' && document.querySelector('.st-restore-card').dataset.step === 'source'", {what: "restore tab"});
    assert(await q("document.querySelector('.st-restore-path').value === '/mnt/mock/okphotos-backup'"), "configured root filled in");
    // A wrong path is explained on the field.
    await page.eval("(() => { const i = document.querySelector('.st-restore-path'); i.value = '/mnt/mock/nowhere'; i.dispatchEvent(new Event('input')); return true; })()");
    await page.eval("document.querySelector('.st-restore-list').click()");
    await page.waitFor("/does not exist/.test(document.querySelector('.st-restore-card .st-field-error').textContent)", {what: "fs_not_found on the field"});
    await page.eval("(() => { const i = document.querySelector('.st-restore-path'); i.value = '/mnt/mock/okphotos-backup'; i.dispatchEvent(new Event('input')); return true; })()");
    await page.eval("document.querySelector('.st-restore-list').click()");
    await page.waitFor("document.querySelector('.st-restore-card').dataset.step === 'snapshot' && document.querySelectorAll('.st-pick-snap label').length > 2", {what: "snapshots listed"});
    const second = await q("document.querySelectorAll('.st-pick-snap label')[2].dataset.name");
    await page.eval("document.querySelectorAll('.st-pick-snap input')[2].click()");
    await page.eval("document.querySelector('.st-restore-next').click()");
    await page.waitFor("document.querySelector('.st-restore-card').dataset.step === 'review'", {what: "review"});
    const review = await q("document.querySelector('.st-compare').textContent");
    assert(/Replaced: the current catalog/.test(review) && review.includes(second), `review: ${review}`);
    assert(/Everything since this snapshot is lost/.test(await q("document.querySelector('.st-restore-body').textContent")), "warns what is lost");
    const t0 = await page.now();
    await page.eval("document.querySelector('.st-restore-go').click()");
    await page.waitFor("!!document.querySelector('dialog[open] .st-typed')", {what: "typed confirmation"});
    assert(await q("document.activeElement === document.querySelector('dialog[open] .st-typed') && document.querySelector('dialog[open] .st-confirm-btn').disabled"), "focus in the field; confirm disabled");
    await page.type("REPLAC");
    await page.press("Enter");
    await page.press("Enter", {mods: [MOD]});
    await sleep(150);
    assert(!(await page.requests(t0)).some((r) => r.path === "/api/backup/restore"), "restore sent before the word was typed");
    assert(await q("document.querySelector('dialog[open] .st-confirm-btn').disabled"), "still disabled");
    await page.type("E");
    assert(await q("!document.querySelector('dialog[open] .st-confirm-btn').disabled"), "enabled after REPLACE");
    await page.press("Enter", {mods: [MOD]});
    await sleep(100);
    assert(!(await page.requests(t0)).some((r) => r.path === "/api/backup/restore"), "Mod+Enter ran the destructive action");
    await page.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await page.waitFor("document.querySelector('.st-restore-card').dataset.step === 'restore'", {what: "progress step"});
    const req = (await page.requests(t0)).find((r) => r.path === "/api/backup/restore");
    assert(req && req.body.replace === true && req.body.snapshot === second && req.body.root === "/mnt/mock/okphotos-backup", JSON.stringify(req));
    // The swap window: catalog endpoints answer 503; the event stream drops (as a daemon may).
    let saw503 = false;
    for (let k = 0; k < 40 && !saw503; k++) {
      saw503 = (await page.api("GET", "/api/folders")).status === 503;
      if (!saw503) await sleep(20);
    }
    assert(saw503, "no 503 window observed");
    await page.eval("okphotosMock.control.disconnectEvents(600); true");
    await page.waitFor("document.querySelector('.st-restore-card').dataset.outcome === 'done'", {timeout: 20000, what: "restore result"});
    const result = await q("document.querySelector('.st-restore-body').textContent");
    assert(/Catalog restored/.test(result) && /Reconcile needed/.test(result), result);
    const verifyJob = await q("document.querySelector('.st-reconcile').dataset.verify");
    assert(/^j_/.test(verifyJob), `verify job ${verifyJob}`);
    assert(await q("!!document.querySelector('.st-reconcile a[href=\"#storage/verify\"]')"), "link to Verify");
    await page.waitFor("document.querySelector('.status-conn')?.textContent === 'live'", {timeout: 15000, what: "event stream reconnected"});
    const errToasts = await q("[...document.querySelectorAll('.toast.kind-error')].map((t) => t.textContent)");
    assert(!errToasts.length, `error toasts during the restore: ${errToasts}`);
    await h.shot(page, "backup-restored.png");
  });

  await h.check("the cheat sheet lists the Backup keys", async () => {
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
    const text = await q("document.querySelector('dialog.cheat-dialog').textContent");
    for (const want of ["Back up now", "Restore from a backup", "Save the schedule", "Check the backup folder"]) assert(text.includes(want), `cheat sheet lacks "${want}"`);
    await page.press("Escape");
  });
  await h.noProblems(page, "mock pass");

  // ---- a new install: restore before any library exists ---------------------------------------
  console.log("backup smoke: new install (mock_library=0)");
  const fresh = await h.open("?mock=1&mock_library=0#backup");
  await h.check("new install: Backup opens the restore flow; unverified snapshots; restore creates the library", async () => {
    await fresh.waitFor("location.hash === '#backup/restore' && !document.querySelector('.st-firstrun').hidden", {what: "first-run restore"});
    assert(await fresh.q("!!document.querySelector('.st-firstrun a[href=\"#settings\"]')"), "points at Settings");
    await fresh.eval("(() => { const i = document.querySelector('.st-restore-path'); i.value = '/mnt/nas/backup'; i.dispatchEvent(new Event('input')); return true; })()");
    await fresh.eval("document.querySelector('.st-restore-list').click()");
    await fresh.waitFor("document.querySelector('.st-restore-card').dataset.step === 'snapshot'", {what: "listed"});
    const rows = await fresh.q("[...document.querySelectorAll('.st-pick-snap label')].slice(1).map((l) => l.textContent)");
    assert(rows.length > 2 && rows.every((t) => /unverified/.test(t)), `rows ${rows}`);
    assert(rows.slice(1).every((t) => /unknown/.test(t)), "photo counts unknown where the manifest does not describe the snapshot");
    await fresh.eval("document.querySelector('.st-restore-next').click()");
    await fresh.waitFor("document.querySelector('.st-restore-card').dataset.step === 'review'");
    assert(/Current: no library/.test(await fresh.q("document.querySelector('.st-compare').textContent")), "nothing replaced");
    await fresh.eval("document.querySelector('.st-restore-go').click()");
    await fresh.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')");
    assert(await fresh.q("document.activeElement?.textContent === 'Cancel' && !document.querySelector('dialog[open] .st-typed')"), "Cancel focused; no typed word when nothing is replaced");
    await fresh.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await fresh.waitFor("document.querySelector('.st-restore-card').dataset.outcome === 'done'", {timeout: 20000, what: "restored"});
    const req = (await fresh.requests(0)).find((r) => r.path === "/api/backup/restore");
    assert(req.body.replace === false && req.body.snapshot === null && req.body.root === "/mnt/nas/backup", JSON.stringify(req.body));
    const st = (await fresh.api("GET", "/api/status")).data;
    assert(st.library && st.library.assets > 0, "library created");
  });
  await h.noProblems(fresh, "new-install pass");

  // ---- the daemon ----------------------------------------------------------------------------
  console.log(`backup smoke: daemon pass (${h.base}/?mock=0#backup)`);
  const dpage = await h.open("?mock=0#backup");
  await h.check("on the daemon the Backup module mounts and explains a missing library or endpoint", async () => {
    const reason = await dpage.q("document.querySelector('.st-unavailable')?.dataset.reason || 'loaded'");
    assert(["no_library", "not_implemented", "loaded"].includes(reason), `state ${reason}`);
    h.note(`daemon: ${reason}`);
  });
  await h.noProblems(dpage, "daemon pass");
  await h.check("on the daemon with scratch roots Backup lists a real snapshot", async () => {
    await h.setupLibrary();
    const run = await h.daemonApi("POST", "/api/backup/run", {});
    assert(run.status === 202, `backup run: ${run.status}`);
    const job = await h.daemonJob(run.data.job_id);
    assert(job.state === "done", `backup job: ${JSON.stringify(job)}`);
    const lpage = await h.open("?mock=0#backup");
    await lpage.waitFor(`(document.querySelector('.st-snapshots')?.textContent || '').includes(${JSON.stringify(job.result.snapshot.name)})`, {what: "the snapshot in the list"});
    assert(!(await lpage.q("document.querySelector('.st-unavailable')")), "shown as unavailable");
    const p = await lpage.problemList();
    assert(!p.length, p.join("\n"));
    h.note(`daemon: ${job.result.snapshot.name}`);
  });
} catch (err) {
  h.fail(err);
}
await h.finish();
