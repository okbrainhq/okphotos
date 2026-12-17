// tests/ui/storage.smoke.mjs - browser pass over the Storage module (WP-D5), headless Chromium
// through tests/ui/lib/cdp.mjs, against the in-browser mock (?mock=1), plus a mount check against
// the daemon (?mock=0).
//
//   node tests/ui/storage.smoke.mjs --daemon build/okphotos-native [--chrome PATH] [--shots DIR]
//
// Checks: the plan grouped by kind → Apply → two-phase progress → result, with the held
// demotions untouched until approved separately (an explicit dialog that is never the default);
// a failed and a retrying operation shown with their reasons, and Retry; an offline root shown,
// the actions that need it disabled and no request sent for it; verify quick and deep (pause and
// resume) with findings and the repair plan; trash restore and empty; the operation log; usage;
// a 50,000-operation group that keeps a bounded DOM; the keys in the cheat sheet; and no
// exceptions, console errors or CSP violations.
import {harness, assert, sleep, MOD} from "./lib/d5.mjs";

const h = await harness("storage");
const S = (expr) => `(() => { const S = globalThis.okphotosStorage; return ${expr}; })()`;

try {
  console.log(`storage smoke: mock pass (${h.base}/?mock=1#storage)`);
  const page = await h.open("?mock=1&mock_assets=20000&mock_speed=3#storage");
  const q = page.q;
  const planNow = () => page.api("GET", "/api/storage/plan").then((r) => r.data);

  await h.check("plan review lists the groups by kind with counts and bytes; demotions are held apart", async () => {
    await page.waitFor("document.querySelectorAll('.st-group').length === 4 && document.querySelectorAll('.st-root[data-state=online]').length === 3", {what: "groups and roots"});
    const server = await planNow();
    const ui = await q("[...document.querySelectorAll('.st-group')].map((g) => [g.dataset.kind, Number(g.dataset.count), g.dataset.selected])");
    const want = server.groups.filter((g) => !g.held).map((g) => [g.kind, g.count, String(g.count > 0)]);
    assert(JSON.stringify(ui) === JSON.stringify(want), `groups ${JSON.stringify(ui)} vs ${JSON.stringify(want)}`);
    const demote = server.groups.find((g) => g.kind === "demote");
    assert(demote.held && demote.count > 0, "the mock plan has held demotions");
    assert(await q(`Number(document.querySelector('.st-held-block[data-kind=demote]')?.dataset.count) === ${demote.count}`), "held block");
    const apply = await q("document.querySelector('.st-apply').dataset.kinds");
    assert(apply === "promote,move,sidecar_put,trash", `apply kinds ${apply}`);
    h.note(`plan: ${server.groups.map((g) => `${g.kind} ${g.count}${g.held ? " (held)" : ""}`).join(", ")}`);
  });

  await h.check("a group expands to its photos (virtual list, the server's items)", async () => {
    await page.eval("document.querySelector('.st-group[data-kind=sidecar_put] .st-group-toggle').click()");
    await page.waitFor("document.querySelectorAll('.st-group[data-kind=sidecar_put] .st-vrow:not(.pending):not([hidden])').length > 3", {what: "item rows"});
    const p = await planNow();
    const items = (await page.api("GET", `/api/storage/plan/items?plan_id=${p.plan_id}&kind=sidecar_put&limit=3`)).data.items.map((x) => x.name);
    const rows = await q("[...document.querySelectorAll('.st-group[data-kind=sidecar_put] .st-vrow:not([hidden])')].sort((a, b) => a._index - b._index).slice(0, 3).map((r) => r.querySelector('.st-i-name').textContent)");
    assert(JSON.stringify(rows) === JSON.stringify(items), `rows ${rows} vs ${items}`);
    await page.eval("document.querySelector('.st-group[data-kind=sidecar_put] .st-group-toggle').click()");
  });

  let batch = null;
  await h.check("Apply → progress (copy, then release) → result; a failed and a retrying operation are shown; held demotions untouched", async () => {
    const before = await planNow();
    const demoteBefore = before.groups.find((g) => g.kind === "demote").count;
    await page.eval("okphotosMock.control.failNextOps(1); okphotosMock.control.state.storage.retryNext = 1; true");
    // Record every phase the progress card shows (data-phase), however short.
    await page.eval("(() => { const c = document.querySelector('.st-apply-card'); window.__phases = []; new MutationObserver(() => { const p = c.dataset.phase; if (window.__phases.at(-1) !== p) window.__phases.push(p); }).observe(c, {attributes: true, attributeFilter: ['data-phase']}); return true; })()");
    const t0 = await page.now();
    await page.press("a");
    await page.waitFor("!!document.querySelector('dialog[open]')", {what: "apply confirmation"});
    const dialogText = await q("document.querySelector('dialog[open]').textContent");
    assert(/Not included: .*demotion.*held/.test(dialogText), `the dialog names the held demotions: ${dialogText}`);
    await page.press("Enter", {mods: [MOD]}); // the dialog's primary action (Apply is not destructive)
    await page.waitFor("document.querySelector('.st-apply-card')?.dataset.state === 'running'", {what: "running"});
    const sent = (await page.requests(t0)).filter((r) => r.path === "/api/storage/apply");
    assert(sent.length === 1 && !sent[0].body.kinds.includes("demote") && sent[0].body.plan_id === before.plan_id, `apply request ${JSON.stringify(sent)}`);
    await page.waitFor("document.querySelector('.st-apply-card').dataset.state === 'done' && !!document.querySelector('.st-batch-counts').dataset.result", {what: "done", timeout: 20000});
    const phases = await q("window.__phases.join(' → ')");
    assert(/copy → release → done/.test(phases), `phases seen: ${phases}`);
    const result = JSON.parse(await q("document.querySelector('.st-batch-counts').dataset.result"));
    assert(result.failed === 1 && result.retrying === 1, `result ${JSON.stringify(result)}`);
    h.note(`phases ${phases}; result ${JSON.stringify(result)}`);
    batch = Number(await q("document.querySelector('.st-apply-card').dataset.batch"));
    await page.waitFor("!!document.querySelector('.st-problem-list li[data-state=failed]') && !!document.querySelector('.st-problem-list li[data-state=retrying]')", {what: "failed and retrying listed"});
    const failedText = await q("document.querySelector('.st-problem-list li[data-state=failed]').textContent");
    const retryText = await q("document.querySelector('.st-problem-list li[data-state=retrying]').textContent");
    assert(/io_error/.test(failedText), `failed reason: ${failedText}`);
    assert(/next try at \d\d:\d\d:\d\d/.test(retryText) && /timeout/.test(retryText), `retrying: ${retryText}`);
    assert(/failed/.test(await q("document.querySelector('.st-outcome').textContent")), "outcome names the failure");
    const demoteOps = (await page.api("GET", `/api/storage/ops?batch=${batch}&kind=demote`)).data.items.length;
    assert(demoteOps === 0, `${demoteOps} demotions in the batch`);
    const after = await planNow();
    assert(after.groups.find((g) => g.kind === "demote").count === demoteBefore, "demotions still pending");
    await h.shot(page, "storage-applied.png");
  });

  await h.check("the retrying operation finishes by itself; Retry puts the failed one back and it completes", async () => {
    await page.waitFor("!document.querySelector('.st-problem-list li[data-state=retrying]')", {timeout: 10000, what: "retrying op done"});
    const t0 = await page.now();
    await page.press("R", {mods: ["Shift"]});
    await page.waitFor("!document.querySelector('.st-problem-list li[data-state=failed]')", {timeout: 10000, what: "failed op retried"});
    const sent = (await page.requests(t0)).filter((r) => r.path === "/api/storage/ops/retry");
    assert(sent.length === 1 && Array.isArray(sent[0].body.ids), `retry request ${JSON.stringify(sent)}`);
    const ops = (await page.api("GET", `/api/storage/ops?batch=${batch}&state=failed,retrying,queued,running`)).data.items;
    await page.waitFor(`okphotosMock.fetch('/api/storage/ops?batch=${batch}&state=failed,retrying,queued,running').then((r) => r.json()).then((j) => j.items.length === 0)`, {timeout: 10000, what: `batch ${batch} settled (${ops.length} live)`});
  });

  await h.check("held demotions: their own approval, an explicit dialog whose confirm is not the default", async () => {
    await page.waitFor("!!document.querySelector('.st-held-block[data-kind=demote] .st-approve:not(:disabled)')", {what: "approve enabled"});
    const n = Number(await q("document.querySelector('.st-held-block[data-kind=demote]').dataset.count"));
    await page.press("A", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')", {what: "approval dialog"});
    assert(await q("document.activeElement?.textContent === 'Cancel'"), "the focus starts on Cancel");
    const t0 = await page.now();
    await page.press("Enter", {mods: [MOD]});
    await sleep(150);
    assert(!(await page.requests(t0)).some((r) => r.path === "/api/storage/apply"), "Mod+Enter approved the demotions");
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog[open]')");
    assert(!(await page.requests(t0)).some((r) => r.path === "/api/storage/apply"), "Esc approved the demotions");
    await page.eval("document.querySelector('.st-held-block[data-kind=demote] .st-approve').click()");
    await page.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')");
    await page.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await page.waitFor("document.querySelector('.st-apply-card').dataset.state === 'done' && /demotions: \\d+ done/.test(document.querySelector('.st-outcome').textContent)", {timeout: 20000, what: "demotions applied"});
    const sent = (await page.requests(t0)).filter((r) => r.path === "/api/storage/apply");
    assert(sent.length === 1 && JSON.stringify(sent[0].body.kinds) === '["demote"]', `approval request ${JSON.stringify(sent.map((r) => r.body))}`);
    const result = JSON.parse(await q("document.querySelector('.st-batch-counts').dataset.result"));
    assert(result.done === n, `${result.done} of ${n} demotions done`);
    await page.waitFor("!document.querySelector('.st-held-block[data-kind=demote]')", {what: "held block gone"});
  });

  await h.check("an offline root is shown; the actions that need it are disabled and nothing is sent for it", async () => {
    // New pending work on both tiers: pick some working photos (promotions), trash one.
    await page.eval(`(async () => {
      const lib = okphotosMock.control.state.lib;
      const ids = [...lib.live()].filter((i) => lib.tier[i] === 0 && !lib.flag[i] && !lib.damaged[i] && !lib.stack[i] && !lib.liveOps.has(i + 1)).slice(0, 6).map((i) => i + 1);
      await okphotosMock.fetch('/api/assets/marks', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids, flag: 'pick'})});
      return ids;
    })()`);
    await page.waitFor("Number(document.querySelector('.st-group[data-kind=promote]')?.dataset.count) >= 6", {what: "promotions in the plan"});
    const t0 = await page.now();
    await page.eval("okphotosMock.control.setRootState('picked', 'offline', 'marker missing'); true");
    await page.waitFor("document.querySelector('.st-root[data-role=picked]')?.dataset.state === 'offline'", {what: "picked tile offline"});
    const tile = await q("document.querySelector('.st-root[data-role=picked]').textContent");
    assert(/offline/.test(tile) && /marker missing/.test(tile) && /Nothing is attempted/.test(tile), `tile: ${tile}`);
    await page.waitFor("document.querySelector('.st-group[data-kind=promote]').dataset.blocked === 'all'", {what: "promote blocked"});
    const g = await q("({box: document.querySelector('.st-group[data-kind=promote] input').disabled, reason: document.querySelector('.st-group[data-kind=promote] .st-group-reason').textContent, kinds: document.querySelector('.st-apply').dataset.kinds})");
    assert(g.box && /picked root offline/.test(g.reason) && !g.kinds.includes("promote"), `promote group: ${JSON.stringify(g)}`);
    // Apply what can run: no promotion is requested.
    if (g.kinds) {
      await page.press("a");
      await page.waitFor("!!document.querySelector('dialog[open]')");
      await page.press("Escape");
    }
    // Verify: the picked root cannot be chosen; a quick verify names only the working root.
    await page.press("3");
    await page.waitFor("document.querySelector('.st-verify-roles .check[data-role=picked] input')?.disabled === true", {what: "picked checkbox disabled"});
    assert(/picked root offline/.test(await q("document.querySelector('.st-verify-reason').textContent")), "verify names the offline root");
    await page.press("v");
    await page.waitFor("document.querySelector('.st-verify .st-job')?.dataset.state === 'done'", {timeout: 15000, what: "quick verify of the working root"});
    // Trash: emptying names the skipped root.
    await page.press("4");
    await page.waitFor("!document.querySelector('.st-trash-reason').hidden", {what: "trash reason"});
    assert(/picked root is offline: emptying skips it/.test(await q("document.querySelector('.st-trash-reason').textContent")), "trash note");
    const sent = await page.requests(t0);
    const bad = sent.filter((r) => r.method !== "GET" && (JSON.stringify(r.body || {}).includes("picked") || (r.path === "/api/storage/apply" && (r.body.kinds || []).some((k) => k === "promote" || k === "demote"))));
    assert(!bad.length, `requests that name the offline root: ${JSON.stringify(bad)}`);
    const verifyReq = sent.find((r) => r.path === "/api/storage/verify");
    assert(verifyReq && JSON.stringify(verifyReq.body.roles) === '["working"]', `verify request ${JSON.stringify(verifyReq)}`);
    h.note(`${sent.filter((r) => r.method !== "GET").length} mutations while picked was offline, none naming it`);
    await h.shot(page, "storage-offline.png");
    await page.eval("okphotosMock.control.setRootState('picked', 'online'); true");
    await page.press("1");
    await page.waitFor("document.querySelector('.st-root[data-role=picked]').dataset.state === 'online' && document.querySelector('.st-group[data-kind=promote]').dataset.blocked === 'none'", {what: "back online"});
  });

  await h.check("verify quick → findings → repair plan; deep verify pauses and resumes", async () => {
    await page.press("3");
    await page.waitFor("!document.querySelector('.st-verify-quick').disabled", {what: "verify enabled"});
    const before = await q("document.querySelector('.st-verify .st-job').dataset.job || ''");
    await page.press("v");
    await page.waitFor(`document.querySelector('.st-verify .st-job').dataset.job !== '${before}' && document.querySelector('.st-verify .st-job').dataset.state === 'done' && document.querySelector('.st-findings-card')?.dataset.complete === 'true' && !!document.querySelector('.st-findings-card').dataset.planId`, {timeout: 15000, what: "quick findings"});
    const total = Number(await q("document.querySelector('.st-findings-card').dataset.total"));
    assert(total > 0, "findings");
    await page.waitFor("document.querySelectorAll('.st-repair-card .st-group').length > 0", {what: "repair plan groups"});
    const repairKinds = await q("[...document.querySelectorAll('.st-repair-card .st-group')].map((g) => g.dataset.kind).join()");
    assert(repairKinds === "restore,adopt,remove_part,release_duplicate", `repair groups ${repairKinds}`);
    // Deep: start, pause (cancel), resume.
    await page.press("V", {mods: ["Shift"]});
    await page.waitFor("document.querySelector('.st-verify .st-job')?.dataset.depth === 'deep' && document.querySelector('.st-verify .st-job').dataset.state === 'running'", {what: "deep running"});
    await sleep(500);
    await page.press("p");
    await page.waitFor("document.querySelector('.st-findings-card')?.dataset.complete === 'false'", {timeout: 10000, what: "paused deep verify"});
    assert(await q("document.querySelector('.st-verify-deep').dataset.resume === '1' && /Resume/.test(document.querySelector('.st-verify-deep').textContent)"), "Resume offered");
    await page.eval("document.querySelector('.st-verify-deep').click()");
    await page.waitFor("document.querySelector('.st-findings-card')?.dataset.complete === 'true' && document.querySelector('.st-verify .st-job').dataset.depth === 'deep'", {timeout: 30000, what: "deep verify complete"});
    const jobId = await q("okphotosMock.fetch('/api/jobs?kind=storage_verify&limit=1').then((r) => r.json()).then((j) => j.jobs[0].id)");
    const log = await q(`okphotosMock.fetch('/api/jobs/${jobId}').then((r) => r.json()).then((j) => j.log.map((l) => l.msg).join('|'))`);
    assert(/resuming/.test(log), `the second deep run resumed: ${log}`);
    assert(await q("document.querySelectorAll('.st-repair-card .st-held-block[data-kind=forget]').length === 1"), "deep finds a held forget");
  });

  await h.check("trash: list, keyboard selection, restore; empty with an explicit confirmation", async () => {
    const ids = await page.eval(`(async () => {
      const lib = okphotosMock.control.state.lib;
      const ids = [...lib.live()].filter((i) => !lib.trashed[i] && !lib.stack[i] && lib.tier[i] !== 2).slice(100, 104).map((i) => i + 1);
      await okphotosMock.fetch('/api/assets/trash', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids, trashed: true})});
      return ids;
    })()`);
    await page.press("4");
    await page.waitFor(`Number(document.querySelector('.st-trash-count').dataset.n) > 0 && !!document.querySelector('.st-trash-list .st-vrow[data-id="${ids[0]}"]')`, {what: "trashed photos listed"});
    const n0 = Number(await q("document.querySelector('.st-trash-count').dataset.n"));
    // Keyboard: focus the list, move, Space toggles.
    const target = await q(`(() => { const L = globalThis.okphotosStorage.trash.list; return L.items.findIndex((a) => a.id === ${ids[0]}); })()`);
    await page.eval("document.querySelector('.st-trash-list').focus()");
    for (let k = 0; k <= target; k++) await page.press("ArrowDown");
    await page.press(" ");
    await page.waitFor(`globalThis.okphotosStorage.trash.selected.has(${ids[0]})`, {what: "selected with Space"});
    const t0 = await page.now();
    await page.press("u");
    await page.waitFor(`Number(document.querySelector('.st-trash-count').dataset.n) === ${n0 - 1}`, {what: "restored"});
    const sent = (await page.requests(t0)).find((r) => r.path === "/api/assets/trash");
    assert(sent && sent.body.trashed === false && JSON.stringify(sent.body.ids) === JSON.stringify([ids[0]]), `restore request ${JSON.stringify(sent)}`);
    // Empty: Shift+Delete asks first; Cancel is focused; Mod+Enter does nothing.
    const t1 = await page.now();
    await page.press("Delete", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog[open] .st-confirm-btn')", {what: "empty dialog"});
    assert(await q("document.activeElement?.textContent === 'Cancel' && /cannot tell whether this frees space/.test(document.querySelector('dialog[open]').textContent)"), "Cancel focused, no promise of freed space");
    await page.press("Enter", {mods: [MOD]});
    await sleep(150);
    assert(!(await page.requests(t1)).some((r) => r.path === "/api/storage/trash/empty"), "Mod+Enter emptied the trash");
    await page.eval("document.querySelector('dialog[open] .st-confirm-btn').click()");
    await page.waitFor("!!document.querySelector('.st-trash-messages').dataset.result", {timeout: 15000, what: "empty result"});
    const req = (await page.requests(t1)).find((r) => r.path === "/api/storage/trash/empty");
    assert(req && req.body.confirm === true, "empty request");
    const msg = await q("document.querySelector('.st-trash-messages').textContent");
    assert(/Removed/.test(msg) && !/freed \d/.test(msg), `result: ${msg}`);
  });

  await h.check("operation log: filters, counts, rows from the server", async () => {
    await page.press("2");
    await page.waitFor("document.querySelectorAll('.st-ops .st-op-row:not(.pending)').length > 5", {what: "ops rows"});
    await page.eval("(() => { const s = document.querySelector('.st-ops-tools select'); s.value = 'done'; s.dispatchEvent(new Event('change')); return true; })()");
    await page.waitFor("[...document.querySelectorAll('.st-ops .st-op-row:not(.pending):not([hidden])')].every((r) => r.dataset.state === 'done') && document.querySelectorAll('.st-ops .st-op-row:not(.pending):not([hidden])').length > 0", {what: "done filter"});
    const chips = await q("[...document.querySelectorAll('.st-count-chip')].map((c) => c.dataset.state + ':' + c.dataset.n).join()");
    assert(/failed:0/.test(chips) && /running:/.test(chips), `counts ${chips}`);
    // Paging: more rows load as the list scrolls (200 per page).
    const total = (await page.api("GET", "/api/storage/ops?limit=1000")).data.items.length;
    await page.eval("(() => { const s = document.querySelector('.st-ops-tools select'); s.value = ''; s.dispatchEvent(new Event('change')); return true; })()");
    await page.waitFor(`globalThis.okphotosStorage.ops.list.items.length >= ${Math.min(200, total)}`, {what: "first page"});
    for (let k = 0; k < 10 && (await q("globalThis.okphotosStorage.ops.list.items.length")) < total; k++) {
      await page.eval("(() => { const l = document.querySelector('.st-ops'); l.scrollTop = l.scrollHeight; return true; })()");
      await sleep(150);
    }
    const loaded = await q("globalThis.okphotosStorage.ops.list.items.length");
    assert(loaded >= total, `${loaded} of ${total} operations reachable by scrolling`);
    h.note(`${total} operations, paged 200 at a time`);
  });

  await h.check("usage: tiers, the five cache kinds and the inbox", async () => {
    await page.press("5");
    await page.waitFor("document.querySelectorAll('.st-cache-row').length === 6 && document.querySelectorAll('.st-tier').length === 3", {what: "usage"});
    const kinds = await q("[...document.querySelectorAll('.st-cache-row')].map((r) => r.dataset.kind).join()");
    assert(kinds === "thumbs,previews,embedded,originals,proxies,inbox", kinds);
    assert(await q("!document.querySelector('.st-cache-row[data-kind=thumbs] button')"), "thumbnails are not evictable");
  });

  await h.check("the cheat sheet lists the Storage keys", async () => {
    await page.press("?", {mods: ["Shift"]});
    await page.waitFor("!!document.querySelector('dialog.cheat-dialog[open]')");
    const text = await q("document.querySelector('dialog.cheat-dialog').textContent");
    for (const want of ["Apply the selected plan groups", "Approve held demotions", "Cancel the running apply", "Retry failed operations", "Quick verify", "Deep verify", "Empty the trash", "Restore the selected trashed photos", "Operations section"]) assert(text.includes(want), `cheat sheet lacks "${want}"`);
    await page.press("Escape");
  });

  await h.noProblems(page, "mock pass");

  // ---- a 50,000-operation plan ------------------------------------------------------------------
  console.log("storage smoke: 50,000-operation plan (mock_assets=100000)");
  const big = await h.open("?mock=1&mock_speed=3#storage");
  await h.check("a 50,000-operation group stays responsive with a bounded DOM", async () => {
    const n = await big.eval(`(async () => {
      const lib = okphotosMock.control.state.lib;
      const ids = [...lib.live()].filter((i) => lib.tier[i] === 0 && !lib.flag[i] && !lib.damaged[i] && !lib.liveOps.has(i + 1)).map((i) => i + 1);
      for (let k = 0; k < ids.length; k += 50000) {
        await okphotosMock.fetch('/api/assets/marks', {method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'}, body: JSON.stringify({ids: ids.slice(k, k + 50000), flag: 'pick', with_stack: false})});
      }
      return ids.length;
    })()`);
    await big.waitFor("Number(document.querySelector('.st-group[data-kind=promote]')?.dataset.count) >= 50000", {timeout: 20000, what: "big promote group"});
    const count = Number(await big.q("document.querySelector('.st-group[data-kind=promote]').dataset.count"));
    await big.eval("document.querySelector('.st-group[data-kind=promote] .st-group-toggle').click()");
    await big.waitFor("document.querySelectorAll('.st-group[data-kind=promote] .st-vrow:not(.pending):not([hidden])').length > 5", {timeout: 15000, what: "first rows"});
    const r = await big.eval(`(async () => {
      const L = globalThis.okphotosStorage.plan.lists().get('promote').vlist;
      const node = L.node;
      // Best of up to three scroll passes (GATES.md): one slow paint on a loaded machine is
      // the scheduler, three passes each with one is the list.
      let frames = [], paint = Infinity, passes = 0;
      for (let pass = 0; pass < 3 && paint >= 16; pass++) {
        passes++;
        node.scrollTop = 0;
        await new Promise((res) => requestAnimationFrame(() => requestAnimationFrame(res)));
        L.resetTimings();
        const fr = [];
        let last = performance.now();
        for (let i = 0; i < 120; i++) {
          await new Promise((res) => requestAnimationFrame(res));
          const now = performance.now(); fr.push(now - last); last = now;
          node.scrollTop += 900;
        }
        await new Promise((res) => requestAnimationFrame(res));
        const m = L.stats().renderMsMax;
        if (m < paint) { paint = m; frames = fr; }
      }
      node.scrollTop = node.scrollHeight;
      const t0 = performance.now();
      while (!L.stats().done || node.querySelectorAll('.st-vrow.pending:not([hidden])').length) { await new Promise((res) => setTimeout(res, 50)); if (performance.now() - t0 > 30000) break; }
      const toEnd = performance.now() - t0;
      node.scrollTop = node.scrollHeight;
      await new Promise((res) => requestAnimationFrame(() => requestAnimationFrame(res)));
      // A key press is handled while the list is open: switch section and back.
      const k0 = performance.now();
      window.dispatchEvent(new KeyboardEvent('keydown', {key: '2', code: 'Digit2', bubbles: true}));
      await new Promise((res) => requestAnimationFrame(res));
      const keyMs = performance.now() - k0;
      window.dispatchEvent(new KeyboardEvent('keydown', {key: '1', code: 'Digit1', bubbles: true}));
      const s = L.stats();
      frames.sort((a, b) => a - b);
      return {paint, passes, stats: s, inDom: document.querySelectorAll('.st-vrow').length, toEnd, keyMs, p50: frames[60], p95: frames[114],
        lastRow: [...node.querySelectorAll('.st-vrow:not([hidden])')].sort((a, b) => b._index - a._index)[0]?._index};
    })()`);
    h.note(`${count.toLocaleString("en-US")} promotions (${n.toLocaleString("en-US")} photos picked); rows in the DOM ${r.inDom} (max ${r.stats.rowsMax}); render max ${r.paint.toFixed(1)} ms (best of ${r.passes} scroll passes); ${r.stats.pages} pages; scroll frames p50 ${r.p50.toFixed(1)} ms, p95 ${r.p95.toFixed(1)} ms; to the end ${Math.round(r.toEnd)} ms; key ${r.keyMs.toFixed(1)} ms`);
    assert(count >= 50000, `only ${count} operations`);
    assert(r.inDom <= 80 && r.stats.rowsMax <= 80, `${r.inDom} rows in the DOM`);
    assert(r.paint < 16, `a paint took ${r.paint} ms in the best of ${r.passes} passes`);
    // The plan grows while the test runs (imports finishing their store operations join it).
    assert(r.lastRow === r.stats.total - 1 && r.stats.loaded === r.stats.total && r.stats.total >= count, `last row ${r.lastRow}, loaded ${r.stats.loaded} of ${r.stats.total}`);
    assert(r.keyMs < 250, `a key took ${r.keyMs} ms`);
    await h.shot(big, "storage-50k.png");
  });
  await h.noProblems(big, "50,000-operation pass");

  // ---- the daemon ----------------------------------------------------------------------------
  console.log(`storage smoke: daemon pass (${h.base}/?mock=0#storage)`);
  const dpage = await h.open("?mock=0#storage");
  await h.check("on the daemon the Storage module mounts and explains a missing library or endpoint", async () => {
    await dpage.waitFor("document.documentElement.dataset.backend === 'real'");
    const reason = await dpage.q("document.querySelector('.st-unavailable')?.dataset.reason || (document.querySelector('.st-page').dataset.library === '1' ? 'library' : 'none')");
    assert(["no_library", "not_implemented", "library"].includes(reason), `state ${reason}`);
    if (reason === "no_library") assert(await dpage.q("!!document.querySelector('.st-unavailable a[href=\"#settings\"]')"), "points at Settings");
    h.note(`daemon: ${reason}`);
  });
  await h.noProblems(dpage, "daemon pass");
  await h.check("on the daemon with scratch roots Storage shows the roots online and the plan", async () => {
    await h.setupLibrary();
    const lpage = await h.open("?mock=0#storage");
    await lpage.waitFor("document.querySelector('.st-page').dataset.library === '1' && document.querySelectorAll('.st-root[data-state=online]').length === 3", {what: "library and roots"});
    await lpage.waitFor("document.querySelectorAll('.st-group').length === 4", {what: "the plan's groups"});
    const p = await lpage.problemList();
    assert(!p.length, p.join("\n"));
  });
} catch (err) {
  h.fail(err);
}
await h.finish();
