// Mock-only: no daemon, catalog or fixture files. CHROME=... node tests/ui/culling.smoke.mjs
import assert from "node:assert/strict";
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {findChromium, launch} from "./lib/cdp.mjs";

const root = new URL("../../internal/server/static/", import.meta.url);
const server = createServer(async (req, res) => {
  const path = new URL(req.url, "http://localhost").pathname;
  const file = path === "/" ? "index.html" : path.replace(/^\/static\//, "");
  const type = {html: "text/html", js: "text/javascript", css: "text/css", woff2: "font/woff2", svg: "image/svg+xml"}[file.split(".").pop()];
  try {
    if (!type || !/^[\w.-]+(\/[\w.-]+)*$/.test(file)) throw Error();
    const body = await readFile(new URL(file, root));
    res.writeHead(200, {"Content-Type": type}).end(body);
  } catch { res.writeHead(404).end(); }
});
const browser = await launch(findChromium());
try {
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const page = await browser.newPage();
  const ready = "!!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready";
  await page.goto(`http://127.0.0.1:${server.address().port}/?mock=1&mock_assets=8000&mock_speed=10#library/grid?kind=raw&sort=name:desc`);
  await page.waitFor(ready);
  await page.eval(`(async () => {
    const api = await import('./static/api.js');
    window.saves = []; window.reads = 0; window.warm = []; window.opens = [];
    window.gate = new Promise(resolve => window.release = resolve);
    api.setBackend({...okphotosMock, mode:'mock', fetch: async (path, init) => {
      if (path.startsWith('/api/assets/ids')) reads++;
      if (init.method === 'PUT' && path.endsWith('/edit')) saves.push(path);
      if (path === window.holdDetail) {
        window.late = init.signal;
        await new Promise(resolve => window.finishDetail = resolve);
        return okphotosMock.fetch(path);
      }
      if (path === '/api/develop/open') { const id = JSON.parse(init.body).id; if (opens.at(-1) !== id) opens.push(id); await gate; }
      if (path === '/api/develop/prefetch') {
        warm.push({ids:JSON.parse(init.body).asset_ids, signal:init.signal, seq:okDevelop.instance.state().paintedSeq});
        return new Promise((_, reject) => init.signal.addEventListener('abort', () => reject(init.signal.reason)));
      }
      return okphotosMock.fetch(path, init);
    }});
    const L = okphotosLibrary;
    window.order = L.source.ids;
    L.grid.scrollToIndex(1250, {center:true});
  })()`);
  await page.waitFor("okphotosLibrary.source.get(order[1250]) && okphotosLibrary.grid.cellFor(order[1250])");
  await page.eval("okphotosLibrary.grid.cellFor(order[1250]).click()");
  for (const key of ["p", "4", "x", "ArrowRight", "e"]) await page.press(key);
  await page.waitFor("document.querySelector('.lib-photo.full')?.dataset.id == order[1251]");
  await page.eval("okphotosLibrary.markQueue().then(() => new Promise(r => setTimeout(r, 450)))");
  assert.equal(await page.eval("okphotosLibrary.source.get(order[1250]).flag"), "reject");
  assert.equal(await page.eval("reads"), 0);
  assert.equal(await page.eval("okphotosLibrary.source.ids === order"), true);
  await page.press("g");
  for (let i = 0; i < 4; i++) await page.press("ArrowRight");
  // Extend backwards: focus is not the selection anchor.
  await page.press("ArrowRight");
  for (let i = 0; i < 4; i++) await page.press("ArrowLeft", {mods: ["Shift"]});
  const selected = await page.eval("order.slice(1252, 1257)");
  await page.eval("document.querySelector('.module-tab[data-module=develop]').click()");
  await page.waitFor("opens.length && document.querySelector('.dev-opening img:not([hidden])')");
  assert.deepEqual(await page.eval("opens"), [selected[0]]);
  assert.deepEqual(await page.eval("warm"), []);
  await page.eval("release()");
  await page.waitFor("warm.length");
  assert.deepEqual(await page.eval("okDevelop.instance.state().selection"), selected);
  assert.deepEqual(await page.eval("warm[0].ids"), selected.slice(1, 4));
  assert.ok(await page.eval("warm[0].seq >= 0 && !document.querySelector('.dev-opening img')"));
  await page.eval(`document.querySelector('.filmstrip-cell[data-id="${selected[0]}"]').click()`);
  await page.waitFor("okDevelop.instance.state().selection.length === 1 && !okDevelop.instance.state().multiDisabled");
  await page.eval("okDevelop.instance.setParam('exposure', 1.11)");
  await page.press("ArrowRight");
  await page.waitFor("warm[0].signal.aborted && warm.length === 2");
  assert.equal(await page.eval("opens[1]"), selected[1]);
  assert.deepEqual(await page.eval("saves"), [`/api/assets/${selected[0]}/edit`]);
  await page.press("g");
  await page.waitFor(ready);
  assert.ok(await page.eval("warm[1].signal.aborted && okphotosLibrary.selection.active === order[1252]"));
  await page.press("ArrowRight");
  await page.press("ArrowRight");
  await page.press("d");
  await page.waitFor("opens.length === 3 && warm.length === 3");
  assert.deepEqual(await page.eval("[opens[2], ...warm[2].ids]"), await page.eval("order.slice(1254,1258)"));
  assert.ok(await page.eval("location.hash.includes('kind=raw') && location.hash.includes('sort=name:desc')"));
  // An explicit route wins over both remembered focus and lastPhoto. A slow
  // detail cannot block rendering or overwrite the following photo's title.
  await page.press("g");
  await page.waitFor(ready);
  await page.eval("window.holdDetail = '/api/assets/175'; location.hash = '#develop?id=175&ids=175,638'");
  await page.waitFor("window.late && okDevelop.instance.state().id === 175 && okDevelop.instance.state().paintedSeq >= 0");
  await page.press("ArrowRight");
  await page.waitFor("late.aborted && okDevelop.instance.state().id === 638 && okDevelop.instance.state().paintedSeq >= 0");
  const title = await page.eval("document.title");
  await page.eval("finishDetail(); new Promise(resolve => setTimeout(resolve, 100))");
  assert.equal(await page.eval("document.title"), title);
  assert.deepEqual(page.problems, []);
  console.log("PASS: no culling list refresh; filtered grid/loupe, tab + D, early preview, ordered warmup, save, explicit routes, stale detail and teardown");
} finally {
  server.close();
  await browser.close();
}
