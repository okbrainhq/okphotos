// tests/ui/folders.smoke.mjs - end-to-end browser interaction test for Library Folders and
// Import destination selection against the real daemon on an isolated temporary fixture.
//
//   node tests/ui/folders.smoke.mjs --daemon build/okphotos-native [--chrome PATH]
import {spawn} from "node:child_process";
import {mkdtempSync, mkdirSync, writeFileSync, rmSync} from "node:fs";
import {createServer} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve} from "node:path";
import {launch, findChromium} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const daemonPath = resolve(args.daemon || process.env.OKPHOTOS_DAEMON || "build/okphotos-native");
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("folders smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}

const freePort = () => new Promise((res) => {
  const s = createServer();
  s.listen(0, "127.0.0.1", () => { const {port} = s.address(); s.close(() => res(port)); });
});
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
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const MOD = process.platform === "darwin" ? "Meta" : "Control";

// Valid minimal 1x1 JPEG bytes (with a variable comment byte so each fixture file has a unique SHA-256).
function tinyJPEG(tag) {
  const base = Buffer.from(
    "/9j/4AAQSkZJRgABAQEASABIAAD/2wBDAP//////////////////////////////////////////////////////////////////////////////////////wgALCAABAAEBAREA/8QAFBABAAAAAAAAAAAAAAAAAAAAAP/aAAgBAQABPxA=",
    "base64",
  );
  // Insert a valid COM (0xFF 0xFE) segment right after SOI (0xFF 0xD8) so SHA-256 is distinct per file.
  const note = Buffer.from(`okphotos-fixture-${tag}`);
  const len = note.length + 2;
  const com = Buffer.from([0xff, 0xfe, (len >> 8) & 0xff, len & 0xff]);
  return Buffer.concat([base.subarray(0, 2), com, note, base.subarray(2)]);
}

const scratch = mkdtempSync(join(tmpdir(), "okphotos-ui-folders-"));
const roots = {
  working: join(scratch, "working"),
  picked: join(scratch, "picked"),
  backup: join(scratch, "backup"),
};
const srcDir = join(scratch, "source-card");
mkdirSync(roots.working, {recursive: true});
mkdirSync(roots.picked, {recursive: true});
mkdirSync(roots.backup, {recursive: true});
mkdirSync(join(srcDir, "day1"), {recursive: true});
writeFileSync(join(srcDir, "IMG_0001.JPG"), tinyJPEG("a1"));
writeFileSync(join(srcDir, "IMG_0002.JPG"), tinyJPEG("a2"));
writeFileSync(join(srcDir, "day1", "IMG_0003.JPG"), tinyJPEG("a3"));

const port = await freePort();
const daemon = spawn(daemonPath, ["--state", join(scratch, "state"), "--cache", join(scratch, "cache"), "--port", String(port)], {stdio: ["ignore", "pipe", "pipe"]});
let daemonLog = "";
daemon.stdout.on("data", (d) => { daemonLog += d; });
daemon.stderr.on("data", (d) => { daemonLog += d; });
const base = `http://127.0.0.1:${port}`;
let browser = null;

async function api(method, path, body) {
  const r = await fetch(`${base}${path}`, {
    method,
    headers: {"X-OKPhotos": "1", "Content-Type": "application/json"},
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  const j = await r.json().catch(() => null);
  if (!r.ok) throw new Error(`${method} ${path}: ${r.status} ${JSON.stringify(j)}`);
  return j;
}

try {
  const end = Date.now() + 15000;
  for (;;) {
    try { const r = await fetch(`${base}/api/status`); if (r.ok) break; } catch { /* starting */ }
    if (Date.now() > end) throw new Error(`daemon did not start:\n${daemonLog}`);
    await sleep(100);
  }
  await api("PUT", "/api/storage/roots", {...roots, create_markers: true});

  browser = await launch(chrome);
  const page = await browser.newPage();
  await page.setViewport(1440, 900);
  const problemsOf = async (p) => [...p.problems.map((x) => `${x.kind}: ${x.text}`), ...(await p.eval("window.__csp || []")).map((c) => `csp: ${c}`)];

  console.log(`folders smoke: real daemon pass (${base}/?mock=0#library)`);
  await page.goto(`${base}/?mock=0#library`);
  await page.waitFor("document.documentElement.dataset.backend === 'real' && !!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready", {timeout: 20000, what: "library ready on real daemon"});

  let tripsId = null;
  let kyotoId = null;
  let archiveId = null;

  await check("create top-level folder and nested subfolder in Library Folders view", async () => {
    await page.click("[data-folder-action=create]");
    await page.waitFor("!!document.querySelector('dialog.lib-folder-create-dialog[open] input.lib-folder-name')");
    // Invalid name error stays in dialog.
    await page.type("bad/name");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog[open] .dialog-error').hidden", {what: "invalid name error shown"});
    await page.eval("document.querySelector('dialog[open] input.lib-folder-name').select()");
    await page.type("Trips");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog[open]') && !!document.querySelector('.lib-folder-row[data-path=\"Trips\"]')", {what: "Trips created"});
    tripsId = Number(await page.eval("document.querySelector('.lib-folder-row[data-path=\"Trips\"]').dataset.folder"));

    // Select Trips so New folder defaults its parent to Trips, then create subfolder Kyoto.
    await page.click(`.lib-folder-row[data-folder="${tripsId}"]`);
    await page.waitFor(`okphotosLibrary.state.folder === ${tripsId}`);
    await page.click("[data-folder-action=create]");
    await page.waitFor(`document.querySelector('dialog.lib-folder-create-dialog[open] select.lib-folder-parent')?.value === '${tripsId}'`, {what: "selected folder preselected as parent"});
    await page.type("Kyoto");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog[open]') && !!document.querySelector('.lib-folder-row[data-path=\"Trips/Kyoto\"]')", {what: "nested subfolder created and revealed"});
    kyotoId = Number(await page.eval("document.querySelector('.lib-folder-row[data-path=\"Trips/Kyoto\"]').dataset.folder"));

    // Duplicate sibling name is refused with an error.
    await page.click("[data-folder-action=create]");
    await page.waitFor("!!document.querySelector('dialog.lib-folder-create-dialog[open]')");
    await page.type("kyoto");
    await page.press("Enter");
    await page.waitFor("/already exists/i.test(document.querySelector('dialog[open] .dialog-error').textContent)", {what: "collision error shown"});
    await page.press("Escape");
    await page.waitFor("!document.querySelector('dialog[open]')");

    // Create Archive at top level.
    await page.click("[data-folder-action=create]");
    await page.waitFor("!!document.querySelector('dialog.lib-folder-create-dialog[open]')");
    await page.eval("(() => { const s = document.querySelector('dialog[open] select.lib-folder-parent'); s.value = ''; s.dispatchEvent(new Event('change')); })()");
    await page.type("Archive");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog[open]') && !!document.querySelector('.lib-folder-row[data-path=\"Archive\"]')");
    archiveId = Number(await page.eval("document.querySelector('.lib-folder-row[data-path=\"Archive\"]').dataset.folder"));
  });

  await check("re-click selected folder label to inline rename (Escape cancels, Enter saves, blur saves)", async () => {
    // First click selects Kyoto (does NOT open inline rename).
    await page.click(`.lib-folder-row[data-folder="${kyotoId}"] .lib-tree-name`);
    await page.waitFor(`okphotosLibrary.state.folder === ${kyotoId}`);
    assert(await page.eval("!document.querySelector('.lib-folder-edit')"), "first click only selects");

    // Re-click selected label -> inline rename input opens; Escape cancels.
    await page.click(`.lib-folder-row[data-folder="${kyotoId}"] .lib-tree-name`);
    await page.waitFor("!!document.querySelector('.lib-folder-edit')");
    await page.type("Cancelled Name");
    await page.press("Escape");
    await page.waitFor("!document.querySelector('.lib-folder-edit') && document.querySelector('.lib-folder-row[data-folder=\"" + kyotoId + "\"] .lib-tree-name')?.textContent === 'Kyoto'", {what: "Escape cancelled rename"});

    // Re-click again -> invalid name shows error and stays editable -> fix and press Enter to save.
    await page.click(`.lib-folder-row[data-folder="${kyotoId}"] .lib-tree-name`);
    await page.waitFor("!!document.querySelector('.lib-folder-edit')");
    await page.type(".dotname");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('.lib-folder-error').hidden && !!document.querySelector('.lib-folder-edit[aria-invalid=true]')", {what: "invalid inline rename shows error"});
    await page.eval("document.querySelector('.lib-folder-edit').select()");
    await page.type("Kyoto 2026");
    await page.press("Enter");
    await page.waitFor(`!document.querySelector('.lib-folder-edit') && document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Trips/Kyoto 2026'`, {what: "Enter saved rename"});
    assert(await page.eval(`okphotosLibrary.state.folder === ${kyotoId}`), "selection preserved after Enter rename");

    // Re-click again -> type new name -> blur saves.
    await page.click(`.lib-folder-row[data-folder="${kyotoId}"] .lib-tree-name`);
    await page.waitFor("!!document.querySelector('.lib-folder-edit')");
    await page.type("Kyoto Autumn");
    await page.eval("document.querySelector('.lib-folder-edit').blur()");
    await page.waitFor(`!document.querySelector('.lib-folder-edit') && document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Trips/Kyoto Autumn'`, {what: "blur saved rename"});
    const persisted = (await api("GET", "/api/folders")).folders.find((f) => f.id === kyotoId);
    assert(persisted && persisted.path === "Trips/Kyoto Autumn", `persisted ${JSON.stringify(persisted)}`);
  });

  await check("move folder under another folder and back to root, preventing cycles", async () => {
    // Open Move dialog for selected Kyoto Autumn.
    await page.click("[data-folder-action=move]");
    await page.waitFor("!!document.querySelector('dialog.lib-folder-move-dialog[open] select.lib-folder-target')");
    // Verify self is not in targets.
    const opts = await page.eval("[...document.querySelectorAll('dialog[open] select.lib-folder-target option')].map((o) => o.value)");
    assert(!opts.includes(String(kyotoId)), `self listed in move targets: ${opts}`);
    // Move under Archive.
    await page.eval(`(() => { const s = document.querySelector('dialog[open] select.lib-folder-target'); s.value = '${archiveId}'; s.dispatchEvent(new Event('change')); })()`);
    await page.click("dialog[open] button.primary");
    await page.waitFor(`!document.querySelector('dialog[open]') && document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Archive/Kyoto Autumn'`, {what: "moved under Archive"});
    assert(await page.eval(`okphotosLibrary.state.folder === ${kyotoId}`), "selection preserved after move under Archive");

    // Move to Top level (root).
    await page.click("[data-folder-action=move]");
    await page.waitFor("!!document.querySelector('dialog.lib-folder-move-dialog[open]')");
    await page.eval("(() => { const s = document.querySelector('dialog[open] select.lib-folder-target'); s.value = ''; s.dispatchEvent(new Event('change')); })()");
    await page.click("dialog[open] button.primary");
    await page.waitFor(`!document.querySelector('dialog[open]') && document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Kyoto Autumn'`, {what: "moved to root"});

    // Move back under Trips using drag-and-drop, and verify cycle error + root drop zone.
    await page.eval(`(() => {
      const drag = (srcSel, dstSel) => {
        const src = document.querySelector(srcSel);
        const dt = new DataTransfer();
        src.dispatchEvent(new DragEvent('dragstart', {bubbles: true, cancelable: true, dataTransfer: dt}));
        const dst = document.querySelector(dstSel);
        dst.dispatchEvent(new DragEvent('dragover', {bubbles: true, cancelable: true, dataTransfer: dt}));
        dst.dispatchEvent(new DragEvent('drop', {bubbles: true, cancelable: true, dataTransfer: dt}));
        src.dispatchEvent(new DragEvent('dragend', {bubbles: true, dataTransfer: dt}));
      };
      window.__dragFolder = drag;
      drag('.lib-folder-row[data-folder="${kyotoId}"]', '.lib-folder-row[data-folder="${tripsId}"]');
      return true;
    })()`);
    await page.waitFor(`document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Trips/Kyoto Autumn'`, {what: "drag-and-drop moved folder under Trips"});

    // Dragging Trips into its own child Kyoto Autumn is rejected with a cycle error.
    await page.eval(`window.__dragFolder('.lib-folder-row[data-folder="${tripsId}"]', '.lib-folder-row[data-folder="${kyotoId}"]')`);
    await page.waitFor("!document.querySelector('.lib-folder-error').hidden && /itself or one of its subfolders/i.test(document.querySelector('.lib-folder-error').textContent)", {what: "drag cycle error shown"});

    // Dragging nested Kyoto Autumn onto the top-level root drop zone moves it to root, then back under Trips.
    await page.eval(`window.__dragFolder('.lib-folder-row[data-folder="${kyotoId}"]', '.lib-folder-root-drop')`);
    await page.waitFor(`document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Kyoto Autumn'`, {what: "drag-and-drop moved folder to root"});
    await page.eval(`window.__dragFolder('.lib-folder-row[data-folder="${kyotoId}"]', '.lib-folder-row[data-folder="${tripsId}"]')`);
    await page.waitFor(`document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Trips/Kyoto Autumn'`, {what: "drag-and-drop moved folder back under Trips"});
  });

  await check("select empty nested folder in Import destination and complete a real import into it", async () => {
    await page.eval("location.hash = '#import'");
    await page.waitFor("!!globalThis.okphotosImport && !!document.querySelector('.imp')?.dataset.ready", {timeout: 20000, what: "import ready"});

    // Choose temporary source directory.
    await page.press("s");
    await page.eval("document.querySelector('.imp-path').select()");
    await page.type(srcDir);
    await page.press("Enter");
    await page.waitFor(`okphotosImport.src.chosen === ${JSON.stringify(srcDir)}`, {what: "source chosen"});

    // Even after typing a non-matching filter, the browse toggle shows all existing folders including empty ones.
    await page.type("nomatch-xyz");
    await page.waitFor("/No existing folder matches/i.test(document.querySelector('.imp-dest-list').textContent)", {what: "typed non-matching filter"});
    await page.click(".imp-dest-toggle");
    await page.waitFor("!!document.querySelector('.imp-dest-opt[data-path=\"Trips/Kyoto Autumn\"][data-empty=\"true\"]')", {what: "browse toggle reveals empty nested folder"});
    await page.click('.imp-dest-opt[data-path="Trips/Kyoto Autumn"]');
    await page.waitFor("okphotosImport.dest.value === 'Trips/Kyoto Autumn' && /Existing folder Trips\\/Kyoto Autumn.*empty/i.test(document.querySelector('.imp-dest-info').textContent)", {what: "empty nested folder selected"});

    // Create a new folder directly from Import -> Destination section (defaults parent to selected folder).
    await page.click('[data-dest-action="create-folder"]');
    await page.waitFor(`document.querySelector('dialog.lib-folder-create-dialog[open] select.lib-folder-parent')?.value === '${kyotoId}'`, {what: "import destination new-folder dialog defaults parent"});
    // Switch parent to Trips and create a new folder Trips/Import New.
    await page.eval(`(() => { const s = document.querySelector('dialog[open] select.lib-folder-parent'); s.value = '${tripsId}'; s.dispatchEvent(new Event('change')); })()`);
    await page.type("Import New");
    await page.press("Enter");
    await page.waitFor("!document.querySelector('dialog[open]') && okphotosImport.dest.value === 'Trips/Import New' && /Existing folder Trips\\/Import New.*empty/i.test(document.querySelector('.imp-dest-info').textContent)", {what: "created folder selected as destination"});
    const importNewFolder = (await api("GET", "/api/folders")).folders.find((f) => f.path === "Trips/Import New");
    assert(!!importNewFolder, "Trips/Import New persisted on daemon");

    // Re-select Trips/Kyoto Autumn for the actual import check below.
    await page.click(".imp-dest-toggle");
    await page.waitFor("!!document.querySelector('.imp-dest-opt[data-path=\"Trips/Kyoto Autumn\"]')");
    await page.click('.imp-dest-opt[data-path="Trips/Kyoto Autumn"]');
    await page.waitFor("okphotosImport.dest.value === 'Trips/Kyoto Autumn'", {what: "re-selected Trips/Kyoto Autumn"});

    // Scan and import.
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("okphotosImport.phase === 'review' && okphotosImport.items.complete", {timeout: 20000, what: "scan done"});
    await page.press("Enter", {mods: [MOD]});
    await page.waitFor("okphotosImport.phase === 'done' && okphotosImport.importJob?.state === 'done'", {timeout: 30000, what: "import done"});
    const result = await page.eval("okphotosImport.importJob.result");
    assert(result.imported === 3 && result.dest_folder_id === kyotoId, `import result ${JSON.stringify(result)}, want dest_folder_id ${kyotoId}`);

    // Show in Library opens the target folder with all 3 photos (2 direct + 1 in day1).
    await page.press("g");
    await page.waitFor(`location.hash.startsWith('#library') && !!globalThis.okphotosLibrary && okphotosLibrary.state.folder === ${kyotoId} && okphotosLibrary.source.matched === 3`, {timeout: 20000, what: "Library opened on imported folder with 3 photos"});

    // Inline-rename the now non-empty folder and verify counts + metadata update.
    await page.click(`.lib-folder-row[data-folder="${kyotoId}"] .lib-tree-name`);
    await page.waitFor("!!document.querySelector('.lib-folder-edit')");
    await page.type("Kyoto Imported");
    await page.press("Enter");
    await page.waitFor(`!document.querySelector('.lib-folder-edit') && document.querySelector('.lib-folder-row[data-folder="${kyotoId}"]')?.dataset.path === 'Trips/Kyoto Imported'`, {what: "renamed populated folder"});
    assert(await page.eval(`okphotosLibrary.state.folder === ${kyotoId} && okphotosLibrary.source.matched === 3`), "selection and count preserved after renaming populated folder");
    const serverFolders = (await api("GET", "/api/folders")).folders;
    const renamed = serverFolders.find((f) => f.id === kyotoId);
    const childDay = serverFolders.find((f) => f.path === "Trips/Kyoto Imported/day1");
    assert(renamed && renamed.count === 2 && renamed.count_recursive === 3, `renamed counts ${JSON.stringify(renamed)}`);
    assert(childDay && childDay.count === 1, `child day1 updated path ${JSON.stringify(childDay)}`);
  });

  await check("drag selected photos from Library grid and filmstrip into folders", async () => {
    // Select first two photos in the grid (inside Trips/Kyoto Imported) and drag onto Archive.
    await page.waitFor("document.querySelectorAll('.lib-cell:not([hidden])').length === 3", {what: "3 grid cells visible"});
    const movedIds = await page.eval(`(() => {
      const L = okphotosLibrary;
      const ids = L.source.ids.slice(0, 2);
      const c0 = L.grid.cellFor(ids[0]);
      const c1 = L.grid.cellFor(ids[1]);
      c0.querySelector('.lib-cell-img').dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true}));
      c1.querySelector('.lib-cell-img').dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true, shiftKey: true}));
      return ids;
    })()`);
    await page.waitFor("okphotosLibrary.selection.size === 2", {what: "2 photos selected"});

    const dragCheck = await page.eval(`(() => {
      const src = okphotosLibrary.grid.cellFor(${movedIds[0]});
      const dst = document.querySelector('.lib-folder-row[data-folder="${archiveId}"]');
      const dt = new DataTransfer();
      src.dispatchEvent(new DragEvent('dragstart', {bubbles: true, cancelable: true, dataTransfer: dt}));
      dst.dispatchEvent(new DragEvent('dragover', {bubbles: true, cancelable: true, dataTransfer: dt}));
      const highlighted = dst.classList.contains('lib-folder-drop-ok');
      const mime = dt.getData('application/x-okphotos-assets');
      dst.dispatchEvent(new DragEvent('drop', {bubbles: true, cancelable: true, dataTransfer: dt}));
      src.dispatchEvent(new DragEvent('dragend', {bubbles: true, dataTransfer: dt}));
      return {highlighted, mime};
    })()`);
    assert(dragCheck.highlighted, "target folder highlighted on photo dragover");
    assert(JSON.parse(dragCheck.mime).length === 2, `drag MIME payload: ${dragCheck.mime}`);

    await page.waitFor(`okphotosLibrary.source.matched === 1 && document.querySelector('.lib-folder-row[data-folder="${archiveId}"] .lib-tree-count')?.textContent === '2'`, {timeout: 15000, what: "2 selected photos moved to Archive"});

    // Switch to Archive, open Loupe view, and verify dragging a photo onto its own folder is a no-op,
    // while dragging from the filmstrip into Trips/Import New moves it cleanly.
    await page.click(`.lib-folder-row[data-folder="${archiveId}"]`);
    await page.waitFor(`okphotosLibrary.state.folder === ${archiveId} && okphotosLibrary.source.matched === 2`, {what: "Archive opened with 2 photos"});
    await page.press("e");
    await page.waitFor("okphotosLibrary.state.view === 'loupe' && !document.querySelector('.lib-film').hidden && document.querySelectorAll('.lib-fcell:not([hidden])').length === 2", {what: "loupe and filmstrip visible"});

    const importNewId = Number(await page.eval("document.querySelector('.lib-folder-row[data-path=\"Trips/Import New\"]')?.dataset.folder"));
    assert(importNewId > 0, "Trips/Import New visible in folder tree");

    const sameFolderHighlight = await page.eval(`(() => {
      const src = document.querySelector('.lib-fcell:not([hidden])');
      const same = document.querySelector('.lib-folder-row[data-folder="${archiveId}"]');
      const dt = new DataTransfer();
      src.dispatchEvent(new DragEvent('dragstart', {bubbles: true, cancelable: true, dataTransfer: dt}));
      same.dispatchEvent(new DragEvent('dragover', {bubbles: true, cancelable: true, dataTransfer: dt}));
      const ok = same.classList.contains('lib-folder-drop-ok');
      src.dispatchEvent(new DragEvent('dragend', {bubbles: true, dataTransfer: dt}));
      return ok;
    })()`);
    assert(!sameFolderHighlight, "dragging onto same folder does not show drop-ok highlight");

    await page.eval(`(() => {
      const src = document.querySelector('.lib-fcell:not([hidden])');
      const dst = document.querySelector('.lib-folder-row[data-folder="${importNewId}"]');
      const dt = new DataTransfer();
      src.dispatchEvent(new DragEvent('dragstart', {bubbles: true, cancelable: true, dataTransfer: dt}));
      dst.dispatchEvent(new DragEvent('dragover', {bubbles: true, cancelable: true, dataTransfer: dt}));
      dst.dispatchEvent(new DragEvent('drop', {bubbles: true, cancelable: true, dataTransfer: dt}));
      src.dispatchEvent(new DragEvent('dragend', {bubbles: true, dataTransfer: dt}));
      return true;
    })()`);
    await page.waitFor(`okphotosLibrary.source.matched === 1 && document.querySelector('.lib-folder-row[data-folder="${importNewId}"] .lib-tree-count')?.textContent === '1'`, {timeout: 15000, what: "photo dragged from filmstrip moved into Trips/Import New"});

    const finalFolders = (await api("GET", "/api/folders")).folders;
    assert(finalFolders.find((f) => f.id === archiveId)?.count === 1, "Archive now has 1 photo");
    assert(finalFolders.find((f) => f.id === importNewId)?.count === 1, "Trips/Import New now has 1 photo");
  });

  await check("virtual copy drag-and-drop rejects standalone copy and moves master+copy together", async () => {
    const importNewId = Number(await page.eval("document.querySelector('.lib-folder-row[data-path=\"Trips/Import New\"]')?.dataset.folder"));
    const masterId = await page.eval("okphotosLibrary.source.ids[0]");
    assert(masterId > 0, "Archive has remaining master photo");

    // Create a virtual copy of the remaining photo in Archive via Mod+'.
    await page.press("'", {mods: [MOD]});
    await page.waitFor(`okphotosLibrary.source.matched === 2 && !!document.querySelector('.lib-fcell.is-vcopy .lib-fcell-vc:not([hidden])')`, {timeout: 15000, what: "virtual copy created with VC badge in filmstrip"});
    const vcId = await page.eval(`okphotosLibrary.source.ids.find((id) => id !== ${masterId})`);
    assert(vcId > 0, "virtual copy id found");

    // Dragging the standalone virtual copy onto Trips/Import New is rejected (drop-bad, no move).
    const vcDrag = await page.eval(`(() => {
      const src = document.querySelector('.lib-fcell[data-id="${vcId}"]');
      const dst = document.querySelector('.lib-folder-row[data-folder="${importNewId}"]');
      const dt = new DataTransfer();
      src.dispatchEvent(new DragEvent('dragstart', {bubbles: true, cancelable: true, dataTransfer: dt}));
      dst.dispatchEvent(new DragEvent('dragover', {bubbles: true, cancelable: true, dataTransfer: dt}));
      const bad = dst.classList.contains('lib-folder-drop-bad');
      const ok = dst.classList.contains('lib-folder-drop-ok');
      dst.dispatchEvent(new DragEvent('drop', {bubbles: true, cancelable: true, dataTransfer: dt}));
      src.dispatchEvent(new DragEvent('dragend', {bubbles: true, dataTransfer: dt}));
      return {bad, ok};
    })()`);
    assert(vcDrag.bad && !vcDrag.ok, `standalone VC dragover state: ${JSON.stringify(vcDrag)}`);
    await page.waitFor(`document.querySelector('.lib-folder-error:not([hidden])')?.textContent.toLowerCase().includes('virtual copies')`, {timeout: 5000, what: "virtual copy drop error shown"});

    const afterRejected = (await api("GET", "/api/folders")).folders;
    assert(afterRejected.find((f) => f.id === archiveId)?.count === 2, "Archive still has master + VC");
    assert(afterRejected.find((f) => f.id === importNewId)?.count === 1, "Trips/Import New unchanged after rejected VC drop");

    // Dragging the master from the filmstrip onto Trips/Import New moves both master and VC together.
    const masterDrag = await page.eval(`(() => {
      const src = document.querySelector('.lib-fcell[data-id="${masterId}"]');
      const dst = document.querySelector('.lib-folder-row[data-folder="${importNewId}"]');
      const dt = new DataTransfer();
      src.dispatchEvent(new DragEvent('dragstart', {bubbles: true, cancelable: true, dataTransfer: dt}));
      dst.dispatchEvent(new DragEvent('dragover', {bubbles: true, cancelable: true, dataTransfer: dt}));
      const ok = dst.classList.contains('lib-folder-drop-ok');
      dst.dispatchEvent(new DragEvent('drop', {bubbles: true, cancelable: true, dataTransfer: dt}));
      src.dispatchEvent(new DragEvent('dragend', {bubbles: true, dataTransfer: dt}));
      return {ok};
    })()`);
    assert(masterDrag.ok, "master dragover shows drop-ok");
    await page.waitFor(`okphotosLibrary.source.matched === 0 && document.querySelector('.lib-folder-row[data-folder="${importNewId}"] .lib-tree-count')?.textContent === '3'`, {timeout: 15000, what: "master and virtual copy moved together into Trips/Import New"});

    const afterMoved = (await api("GET", "/api/folders")).folders;
    assert(afterMoved.find((f) => f.id === archiveId)?.count === 0, "Archive is now empty");
    assert(afterMoved.find((f) => f.id === importNewId)?.count === 3, "Trips/Import New now has 3 items (2 originals + 1 VC)");
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const p = await problemsOf(page);
    assert(!p.length, p.join("\n"));
  });
} catch (err) {
  failures.push(`harness: ${err.stack || err.message}`);
  console.log(`  FAIL harness: ${err.stack || err.message}`);
} finally {
  if (browser) await browser.close();
  daemon.kill("SIGTERM");
  await new Promise((r) => {
    const t = setTimeout(() => { daemon.kill("SIGKILL"); r(); }, 5000);
    daemon.once("exit", () => { clearTimeout(t); r(); });
  });
  rmSync(scratch, {recursive: true, force: true});
}

console.log(`folders smoke: ${passed} passed, ${failures.length} failed`);
process.exit(failures.length ? 1 : 0);
