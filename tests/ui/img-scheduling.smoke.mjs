// tests/ui/img-scheduling.smoke.mjs - focused browser smoke pass for browser-side thumbnail/preview
// scheduling across Library grid/views/filmstrip and Develop filmstrip (mock API + real local HTTP
// /img/thumb, /img/preview and /api/storage/previews/warm endpoints; no daemon or user data).
//
//   node tests/ui/img-scheduling.smoke.mjs [--chrome PATH]
import assert from "node:assert/strict";
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {findChromium, launch} from "./lib/cdp.mjs";

const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const chrome = args.chrome || findChromium();
if (!chrome) {
  console.log("img-scheduling smoke: SKIPPED: no Chromium found (set CHROME=/path/to/chrome)");
  process.exit(process.env.STRICT === "1" ? 1 : 0);
}

// Valid 1x1 PNG bytes served for /img/thumb and /img/preview so Chromium decodes and caches real images.
const PNG_1X1 = Buffer.from("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+a6i8AAAAASUVORK5CYII=", "base64");

const root = new URL("../../internal/server/static/", import.meta.url);
const state = {
  thumbDelayMs: 35,
  previewDelayMs: 20,
  warmMode: "ok", // "ok" | "hold" | "404"
  holdWarmResolvers: [],
  inFlightThumbs: 0,
  maxInFlightThumbs: 0,
  thumbReqs: [],    // [{url, sha, t, aborted}]
  previewReqs: [],  // [{url, sha, t, aborted}]
  warmReqs: [],     // [{t, header, body, aborted}]
  events: [],       // ordered log of {kind, url/ids, t}
  reset() {
    this.inFlightThumbs = 0;
    this.maxInFlightThumbs = 0;
    this.thumbReqs.length = 0;
    this.previewReqs.length = 0;
    this.warmReqs.length = 0;
    this.events.length = 0;
    this.releaseWarm();
  },
  releaseWarm() {
    for (const fn of this.holdWarmResolvers.splice(0)) fn();
  },
};

const server = createServer(async (req, res) => {
  const url = new URL(req.url, "http://localhost");
  const path = url.pathname;

  if (path.startsWith("/img/thumb/")) {
    const sha = path.split("/")[3] || "";
    const rec = {url: path, sha, t: Date.now(), aborted: false};
    state.thumbReqs.push(rec);
    state.events.push({kind: "thumb", url: path, sha, t: rec.t});
    state.inFlightThumbs++;
    if (state.inFlightThumbs > state.maxInFlightThumbs) state.maxInFlightThumbs = state.inFlightThumbs;
    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      state.inFlightThumbs = Math.max(0, state.inFlightThumbs - 1);
    };
    const timer = setTimeout(() => {
      if (done) return;
      finish();
      res.writeHead(200, {
        "Content-Type": "image/png",
        "Cache-Control": "private, max-age=31536000, immutable",
      }).end(PNG_1X1);
    }, state.thumbDelayMs);
    res.on("close", () => {
      if (!res.writableEnded) {
        rec.aborted = true;
        clearTimeout(timer);
        finish();
      }
    });
    return;
  }

  if (path.startsWith("/img/preview/")) {
    const sha = path.split("/")[3] || "";
    const rec = {url: path, sha, t: Date.now(), aborted: false};
    state.previewReqs.push(rec);
    state.events.push({kind: "preview", url: path, sha, t: rec.t});
    const timer = setTimeout(() => {
      if (res.writableEnded) return;
      res.writeHead(200, {
        "Content-Type": "image/png",
        "Cache-Control": "private, max-age=31536000, immutable",
      }).end(PNG_1X1);
    }, state.previewDelayMs);
    res.on("close", () => {
      if (!res.writableEnded) {
        rec.aborted = true;
        clearTimeout(timer);
      }
    });
    return;
  }

  if (path === "/api/storage/previews/warm" && req.method === "POST") {
    const chunks = [];
    for await (const ch of req) chunks.push(ch);
    let body = null;
    try { body = JSON.parse(Buffer.concat(chunks).toString("utf8")); } catch { /* ignore */ }
    const rec = {t: Date.now(), header: req.headers["x-okphotos"] || null, body, aborted: false};
    state.warmReqs.push(rec);
    state.events.push({kind: "warm", ids: body?.ids || [], t: rec.t});
    if (state.warmMode === "404") {
      res.writeHead(404, {"Content-Type": "application/json", "Cache-Control": "no-store"})
        .end(JSON.stringify({error: "not_found", message: "no such path"}));
      return;
    }
    if (state.warmMode === "hold") {
      await new Promise((resolve) => {
        const done = () => resolve();
        state.holdWarmResolvers.push(done);
        res.on("close", () => {
          if (!res.writableEnded) rec.aborted = true;
          done();
        });
      });
      if (res.writableEnded || res.destroyed) return;
    }
    res.writeHead(200, {"Content-Type": "application/json", "Cache-Control": "no-store"})
      .end(JSON.stringify({ok: true}));
    return;
  }

  const file = path === "/" ? "index.html" : path.replace(/^\/static\//, "");
  const type = {html: "text/html", js: "text/javascript", css: "text/css", woff2: "font/woff2", svg: "image/svg+xml"}[file.split(".").pop()];
  try {
    if (!type || !/^[\w.-]+(\/[\w.-]+)*$/.test(file)) throw Error();
    const body = await readFile(new URL(file, root));
    res.writeHead(200, {"Content-Type": type, "Cache-Control": "no-store"}).end(body);
  } catch { res.writeHead(404).end(); }
});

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
    console.log(`  FAIL ${name}\n       ${String(err.message).split("\n").join("\n       ")}`);
  }
}

const browser = await launch(chrome);
try {
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const base = `http://127.0.0.1:${server.address().port}`;
  const page = await browser.newPage();
  await page.setViewport(1280, 800);

  // Boot Library on mock API, then route /img/* and /api/storage/previews/warm to our real HTTP server
  // so Chromium performs real HTTP/1.1 fetches, aborts and caching.
  await page.goto(`${base}/?mock=1&mock_assets=2000&mock_speed=10#library/grid`);
  await page.waitFor("!!globalThis.okphotosLibrary && !!document.querySelector('.lib')?.dataset.ready", {timeout: 15000, what: "Library ready"});

  await page.eval(`(async () => {
    const api = await import('/static/api.js');
    const m = globalThis.okphotosMock;
    window.__realFetch = globalThis.fetch.bind(globalThis);
    window.__previewsRoot = null;
    const withPreviewsRoot = (st) => {
      if (!st?.library) return st;
      const baseRoots = (st.library.roots || []).filter((r) => r.role !== 'previews');
      const roots = window.__previewsRoot ? [...baseRoots, window.__previewsRoot] : baseRoots;
      return {...st, library: {...st.library, roots}};
    };
    api.setBackend({
      mode: 'mock',
      EventSource: m.EventSource,
      imageURL: (p) => p, // preserve real /img/thumb and /img/preview URLs!
      fetch: async (path, init) => {
        if (path === '/api/storage/previews/warm') return window.__realFetch(path, init);
        const res = await m.fetch(path, init);
        if (path === '/api/status' && res.ok) {
          const data = withPreviewsRoot(await res.json());
          return new Response(JSON.stringify(data), {status: 200, headers: {'Content-Type': 'application/json'}});
        }
        return res;
      },
    });
    window.__setPreviewsRoot = (rootEntry) => {
      window.__previewsRoot = rootEntry;
      const st = okphotos.store.get().status;
      if (st) okphotos.store.set({status: withPreviewsRoot(st)});
    };
  })()`);

  await check("unconfigured preview root: Grid bounds concurrency <= 4, preserves browser cache, and sends zero warm hints", async () => {
    state.reset();
    state.thumbDelayMs = 35;
    await page.eval("window.__setPreviewsRoot(null)");
    // Trigger a fresh folder view so every cell fetches /img/thumb over HTTP.
    const folderId = await page.eval("Number(document.querySelector('.lib-tree-row[data-folder]').dataset.folder)");
    await page.eval(`document.querySelector('.lib-tree-row[data-folder="${folderId}"]').click()`);
    await page.waitFor(`okphotosLibrary.state.folder === ${folderId} && document.querySelectorAll('.lib-cell.loaded').length >= 8`, {timeout: 10000, what: "folder grid thumbnails loaded"});
    await sleep(150);

    const gridStats = await page.eval("okphotosLibrary.grid.stats()");
    assert.ok(gridStats.maxConcurrent === 4, `expected maxConcurrent=4, got ${gridStats.maxConcurrent}`);
    assert.ok(gridStats.maxInFlight <= 4, `scheduler maxInFlight=${gridStats.maxInFlight}`);
    assert.ok(state.maxInFlightThumbs <= 4, `HTTP server observed maxInFlightThumbs=${state.maxInFlightThumbs}`);
    assert.equal(state.warmReqs.length, 0, `expected 0 warm POSTs when preview root unconfigured, got ${state.warmReqs.length}`);

    // Browser HTTP cache preservation: switching away and back to the same folder reuses cached URLs without re-fetching.
    const reqsBefore = state.thumbReqs.length;
    await page.eval("document.querySelector('.lib-all').click()");
    await page.waitFor("okphotosLibrary.state.folder === null && !!document.querySelector('.lib')?.dataset.ready");
    await sleep(120);
    const reqsMid = state.thumbReqs.length;
    await page.eval(`document.querySelector('.lib-tree-row[data-folder="${folderId}"]').click()`);
    await page.waitFor(`okphotosLibrary.state.folder === ${folderId} && document.querySelectorAll('.lib-cell.loaded').length >= 8`);
    await sleep(120);
    assert.equal(state.thumbReqs.length, reqsMid, `cached thumbnails re-fetched from HTTP (${reqsBefore} -> ${reqsMid} -> ${state.thumbReqs.length})`);
  });

  await check("configured online preview root: Grid sends authenticated warm hint before img tags, never blocks images, and aborts outdated hints on scroll", async () => {
    await page.eval("document.querySelector('.lib-all').click()");
    await page.waitFor("okphotosLibrary.state.folder === null && !!document.querySelector('.lib')?.dataset.ready");
    await sleep(150);

    state.reset();
    state.thumbDelayMs = 25;
    state.warmMode = "hold"; // hold warm POST open to prove images are NEVER blocked by warm!
    await page.eval(`window.__setPreviewsRoot({role: 'previews', path: 'okdisk://nas/previews', state: 'online'})`);
    // Jump to a fresh uncached region in the grid via sort change so reset() fires warm + fresh imgs.
    await page.eval("(() => { const s = document.querySelector('.lib-sort'); s.value = 'name:desc'; s.dispatchEvent(new Event('change')); })()");
    await page.waitFor("okphotosLibrary.state.sort === 'name:desc' && document.querySelectorAll('.lib-cell.loaded').length >= 6", {timeout: 10000, what: "images loaded even while warm POST is held"});

    assert.ok(state.warmReqs.length >= 1, "warm POST sent when preview root configured & online");
    const w0 = state.warmReqs[0];
    assert.equal(w0.header, "1", "warm POST sends X-OKPhotos: 1");
    assert.ok(Array.isArray(w0.body?.ids) && w0.body.ids.length > 0 && w0.body.ids.length <= 64, `warm ids: ${JSON.stringify(w0.body)}`);
    assert.ok(w0.body.ids.every((n) => Number.isInteger(n) && n > 0), "warm ids are positive numeric IDs");
    // Verify warm hint arrived before the first thumb for this reset.
    const firstWarmIdx = state.events.findIndex((e) => e.kind === "warm");
    const firstThumbIdx = state.events.findIndex((e) => e.kind === "thumb");
    assert.ok(firstWarmIdx >= 0 && (firstThumbIdx < 0 || firstWarmIdx < firstThumbIdx), `expected warm (${firstWarmIdx}) before thumb (${firstThumbIdx})`);

    // Scroll far down while warm #0 is still held -> outdated warm #0 must be aborted!
    await page.eval("document.querySelector('.lib-grid').scrollTop = 26000; true");
    await sleep(220);
    assert.equal(w0.aborted, true, "outdated in-flight warm hint aborted after scroll");
    assert.ok(state.warmReqs.length >= 2, "new warm hint sent after scroll settled");

    state.warmMode = "ok";
    state.releaseWarm();
    await sleep(100);
  });

  await check("Grid rapid fling avoids waste and cancels recycled tiles cleanly", async () => {
    await page.eval("document.querySelector('.lib-grid').scrollTop = 0; true");
    await sleep(160);
    state.reset();
    state.thumbDelayMs = 60;
    const before = await page.eval("okphotosLibrary.grid.stats()");
    await page.eval(`(async () => {
      const g = document.querySelector('.lib-grid');
      for (let i = 0; i < 20; i++) {
        g.scrollTop += 1600;
        await new Promise((r) => requestAnimationFrame(r));
      }
    })()`);
    const during = await page.eval("okphotosLibrary.grid.stats()");
    const flingLoads = during.loads - before.loads;
    assert.ok(flingLoads <= 8, `expected minimal loads during rapid fling, got ${flingLoads}`);
    await sleep(260); // allow settle + visible load
    assert.ok(state.maxInFlightThumbs <= 4, `peak HTTP thumbs during/after fling=${state.maxInFlightThumbs}`);
    const after = await page.eval("okphotosLibrary.grid.stats()");
    assert.ok(after.loads > during.loads, "settled viewport resumes loading visible thumbnails");
  });

  await check("Loupe rapid stepping defers /img/preview until short dwell; Survey bounds concurrency; Library filmstrip warms & preserves context menu", async () => {
    state.reset();
    state.thumbDelayMs = 20;
    state.previewDelayMs = 20;
    state.warmMode = "ok";

    // Enter Loupe on photo 0.
    await page.eval("(() => { const L = okphotosLibrary; L.grid.scrollToIndex(0); const c = L.grid.cellFor(L.source.ids[0]); c.querySelector('.lib-cell-img').click(); })()");
    await page.press("e");
    await page.waitFor("okphotosLibrary.state.view === 'loupe' && !!document.querySelector('.lib-viewer .lib-photo.full')", {timeout: 10000, what: "initial loupe preview"});
    // Filmstrip should have sent a warm hint too!
    const filmStats = await page.eval("okphotosLibrary.film.stats()");
    assert.ok(filmStats.maxConcurrent <= 3 && filmStats.maxInFlight <= 3, `filmstrip concurrency: ${JSON.stringify(filmStats)}`);
    assert.ok(filmStats.warmSent >= 1, `expected Library filmstrip warm hint, got ${JSON.stringify(filmStats)}`);

    // Rapidly step 5 photos in Loupe (20ms apart < 90ms dwell) -> intermediate photos must NOT request /img/preview!
    state.previewReqs.length = 0;
    const expectedFinalSha = await page.eval(`(async () => {
      const L = okphotosLibrary;
      const start = L.source.indexOf(L.selection.active);
      for (let k = 0; k < 5; k++) {
        window.dispatchEvent(new KeyboardEvent('keydown', {key: 'ArrowRight', code: 'ArrowRight', bubbles: true, cancelable: true}));
        await new Promise((r) => setTimeout(r, 20));
      }
      return L.source.get(L.source.ids[start + 5])?.sha || null;
    })()`);
    await page.waitFor("!!document.querySelector('.lib-viewer .lib-photo.full')", {timeout: 5000, what: "settled loupe preview"});
    await sleep(120);
    const shas = state.previewReqs.map((r) => r.sha);
    assert.ok(shas.includes(expectedFinalSha), `final photo preview ${expectedFinalSha} should load; got ${JSON.stringify(shas)}`);
    assert.ok(shas.length <= 3, `intermediate skipped photos should not all fetch /img/preview; got ${shas.length} (${JSON.stringify(shas)})`);

    // Survey with 12 photos: strictly bounded concurrency <= 4 and no 2048px preview flood.
    state.reset();
    await page.press("g");
    await page.waitFor("okphotosLibrary.state.view === 'grid'");
    await page.eval(`(() => {
      const L = okphotosLibrary;
      L.selection.ids = new Set(L.source.ids.slice(0, 12));
      L.selection.active = L.source.ids[0];
    })()`);
    await page.press("n");
    await page.waitFor("okphotosLibrary.state.view === 'survey' && document.querySelectorAll('.lib-survey .lib-pane').length === 12");
    await sleep(250);
    const vStats = await page.eval("okphotosLibrary.viewer.stats()");
    assert.ok(vStats.maxInFlight <= 4, `Survey maxInFlight=${vStats.maxInFlight}`);
    assert.equal(state.previewReqs.length, 0, "dense 12-photo Survey avoids 2048px preview flood");

    // Library filmstrip context menu still works.
    const fcell = await page.eval("(() => { const c = document.querySelector('.lib-fcell:not([hidden])'); const r = c.getBoundingClientRect(); return {x: r.left + r.width / 2, y: r.top + r.height / 2}; })()");
    await page.send("Input.dispatchMouseEvent", {type: "mousePressed", x: fcell.x, y: fcell.y, button: "right", buttons: 2, clickCount: 1});
    await page.send("Input.dispatchMouseEvent", {type: "mouseReleased", x: fcell.x, y: fcell.y, button: "right", buttons: 0, clickCount: 1});
    await page.waitFor("!!document.querySelector('.context-menu')", {what: "Library filmstrip context menu"});
    await page.press("Escape");
    await page.waitFor("!document.querySelector('.context-menu')");
  });

  await check("Loupe & Fullscreen prefetch next/prev decoded previews and switch smoothly without blur-to-sharp or blank flash", async () => {
    state.reset();
    state.thumbDelayMs = 20;
    state.previewDelayMs = 25;
    state.warmMode = "ok";

    // Pick a fresh uncached region in Grid (starting around index 40) and open Loupe.
    await page.press("g");
    await page.waitFor("okphotosLibrary.state.view === 'grid'");
    const baseIdx = await page.eval(`(() => {
      const L = okphotosLibrary;
      L.grid.scrollToIndex(40, {center: true});
      const id = L.source.ids[40];
      L.selection.single(id);
      return 40;
    })()`);
    await page.waitFor("!!okphotosLibrary.source.get(okphotosLibrary.source.ids[40]) && !!okphotosLibrary.source.get(okphotosLibrary.source.ids[41]) && !!okphotosLibrary.source.get(okphotosLibrary.source.ids[39])", {timeout: 10000});

    await page.press("e");
    await page.waitFor(`okphotosLibrary.state.view === 'loupe' && document.querySelector('.lib-viewer .lib-photo.full')?.dataset.id == okphotosLibrary.source.ids[${baseIdx}]`, {timeout: 10000, what: "initial loupe photo full"});

    // Wait for gated prefetch of next (+1) and prev (-1) to complete and decode into nearby ready cache.
    await page.waitFor(`(() => {
      const L = okphotosLibrary;
      const next = L.source.get(L.source.ids[${baseIdx + 1}]);
      const prev = L.source.get(L.source.ids[${baseIdx - 1}]);
      return Boolean(next && prev && L.nearby.isReady('/img/preview/' + next.sha + '/' + next.edit_rev) && L.nearby.isReady('/img/preview/' + prev.sha + '/' + prev.edit_rev));
    })()`, {timeout: 5000, what: "next and prev prefetched & decoded"});

    // Step Right to already-prefetched next photo: ZERO new HTTP preview req for it, ZERO blurry thumb, instant .full!
    const nextSha = await page.eval(`okphotosLibrary.source.get(okphotosLibrary.source.ids[${baseIdx + 1}]).sha`);
    const curSha = await page.eval(`okphotosLibrary.source.get(okphotosLibrary.source.ids[${baseIdx}]).sha`);
    state.previewReqs.length = 0;
    await page.press("ArrowRight");
    const afterNext = await page.eval(`(() => {
      const frame = document.querySelector('.lib-viewer .lib-photo');
      return {
        id: Number(frame.dataset.id),
        wantId: okphotosLibrary.source.ids[${baseIdx + 1}],
        isFull: frame.classList.contains('full'),
        isFade: frame.classList.contains('full-fade'),
        hasThumb: !!frame.querySelector('.lib-photo-thumb'),
      };
    })()`);
    assert.equal(afterNext.id, afterNext.wantId, "moved to next photo");
    assert.equal(afterNext.isFull, true, "prefetched next photo is immediately full-res");
    assert.equal(afterNext.isFade, false, "prefetched next photo skips thumb->full fade");
    assert.equal(afterNext.hasThumb, false, "prefetched next photo skips blurry thumbnail");
    assert.ok(!state.previewReqs.some((r) => r.sha === nextSha), "no duplicate HTTP fetch for prefetched next photo");

    // Stepping back Left to previous photo (retained in LRU): also instant, zero thumb, zero HTTP fetch!
    await page.press("ArrowLeft");
    const afterPrev = await page.eval(`(() => {
      const frame = document.querySelector('.lib-viewer .lib-photo');
      return {
        id: Number(frame.dataset.id),
        wantId: okphotosLibrary.source.ids[${baseIdx}],
        isFull: frame.classList.contains('full'),
        hasThumb: !!frame.querySelector('.lib-photo-thumb'),
      };
    })()`);
    assert.equal(afterPrev.id, afterPrev.wantId, "returned to previous photo");
    assert.equal(afterPrev.isFull, true, "recently viewed photo is immediately full-res");
    assert.equal(afterPrev.hasThumb, false, "recently viewed photo skips blurry thumbnail");
    assert.ok(!state.previewReqs.some((r) => r.sha === curSha), "no duplicate HTTP fetch for retained photo");

    // Enter Fullscreen (F) and step to prefetched prev (-1) and next (+1): shares decoded cache seamlessly!
    const prevSha = await page.eval(`okphotosLibrary.source.get(okphotosLibrary.source.ids[${baseIdx - 1}]).sha`);
    state.previewReqs.length = 0;
    await page.press("f");
    await page.waitFor("okphotosLibrary.fullscreen === true");
    const fsEnter = await page.eval(`(() => {
      const frame = document.querySelector('.lib-fullscreen .lib-photo');
      return {isFull: frame.classList.contains('full'), hasThumb: !!frame.querySelector('.lib-photo-thumb')};
    })()`);
    assert.equal(fsEnter.isFull, true, "fullscreen inherits decoded preview immediately");
    assert.equal(fsEnter.hasThumb, false, "fullscreen skips blurry thumbnail for cached active photo");

    await page.press("ArrowLeft");
    const fsPrev = await page.eval(`(() => {
      const frame = document.querySelector('.lib-fullscreen .lib-photo');
      return {
        id: Number(frame.dataset.id),
        wantId: okphotosLibrary.source.ids[${baseIdx - 1}],
        isFull: frame.classList.contains('full'),
        hasThumb: !!frame.querySelector('.lib-photo-thumb'),
      };
    })()`);
    assert.equal(fsPrev.id, fsPrev.wantId, "fullscreen stepped to prev photo");
    assert.equal(fsPrev.isFull, true, "fullscreen prefetched prev photo is immediately full-res");
    assert.equal(fsPrev.hasThumb, false, "fullscreen prefetched prev photo skips blurry thumbnail");
    assert.ok(!state.previewReqs.some((r) => r.sha === prevSha), "no duplicate HTTP fetch in fullscreen for prefetched prev");

    // Cold uncached jump: verify previous photo remains visible as outgoing (no blank flash) and thumb->full cross-fades cleanly.
    await page.press("Escape");
    await page.waitFor("okphotosLibrary.fullscreen === false");
    state.thumbDelayMs = 40;
    state.previewDelayMs = 60;
    await page.eval(`(() => {
      const L = okphotosLibrary;
      L.grid.scrollToIndex(120, {center: true});
    })()`);
    // Ensure metadata for 120 is loaded first, then jump to 120 in Loupe.
    await page.eval(`okphotosLibrary.source.want([okphotosLibrary.source.ids[120]])`);
    await page.waitFor("!!okphotosLibrary.source.get(okphotosLibrary.source.ids[120])");
    const coldCheck = await page.eval(`(() => {
      const L = okphotosLibrary;
      const targetId = L.source.ids[120];
      L.selection.single(targetId);
      L.viewer.show('loupe', [targetId], targetId);
      const frame = document.querySelector('.lib-viewer .lib-photo');
      const outgoing = frame.querySelector('img.lib-photo-outgoing');
      const outStyle = outgoing ? getComputedStyle(outgoing) : null;
      return {
        hasOutgoing: !!outgoing,
        outgoingOpacity: outStyle ? outStyle.opacity : null,
        outgoingVis: outStyle ? outStyle.visibility : null,
      };
    })()`);
    assert.equal(coldCheck.hasOutgoing, true, "cold switch retains outgoing image briefly to prevent blank flash");
    assert.equal(coldCheck.outgoingOpacity, "1", `outgoing image must stay opaque while next thumb decodes (got ${coldCheck.outgoingOpacity})`);
    assert.equal(coldCheck.outgoingVis, "visible", `outgoing image must stay visible (got ${coldCheck.outgoingVis})`);
    await page.waitFor("document.querySelector('.lib-viewer .lib-photo.full-settled')?.dataset.id == okphotosLibrary.source.ids[120]", {timeout: 5000, what: "cold photo promoted and settled"});
    const settledState = await page.eval(`(() => {
      const frame = document.querySelector('.lib-viewer .lib-photo');
      return {
        outgoingCount: frame.querySelectorAll('img.lib-photo-outgoing').length,
        isFull: frame.classList.contains('full'),
        isFade: frame.classList.contains('full-fade'),
        isSettled: frame.classList.contains('full-settled'),
      };
    })()`);
    assert.equal(settledState.outgoingCount, 0, "outgoing image cleaned up once new photo painted");
    assert.equal(settledState.isFull && settledState.isFade && settledState.isSettled, true, `cold photo cross-fade settled: ${JSON.stringify(settledState)}`);
  });

  await check("Develop filmstrip bounds concurrency <= 3, sends warm hints when configured, cancels offscreen on scroll, and preserves selection/edits", async () => {
    state.reset();
    state.thumbDelayMs = 30;
    state.warmMode = "ok";

    const folder = await page.eval(`(async () => {
      const folders = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
      for (const f of folders) {
        const ids = (await okphotosMock.fetch('/api/assets/ids?folder=' + f.id).then((r) => r.json())).ids;
        if (ids.length >= 25) return {id: f.id, first: ids[0], last: ids[ids.length - 1], count: ids.length};
      }
      return null;
    })()`);
    assert.ok(folder, "folder with >= 25 photos");

    await page.eval(`location.hash = '#develop?id=${folder.first}&folder=${folder.id}'`);
    await page.waitFor(`okDevelop.state?.id === ${folder.first} && okDevelop.state?.stripCount === ${folder.count} && document.querySelectorAll('.filmstrip-cell').length > 0`, {timeout: 15000, what: "Develop filmstrip rendered"});
    await sleep(250);

    const ds = await page.eval("okDevelop.instance.stripStats()");
    assert.ok(ds.maxConcurrent <= 3 && ds.maxInFlight <= 3, `Develop strip concurrency: ${JSON.stringify(ds)}`);
    assert.ok(state.maxInFlightThumbs <= 3, `Develop HTTP peak thumbs=${state.maxInFlightThumbs}`);
    assert.ok(ds.warmSent >= 1, `Develop strip sent warm hint: ${JSON.stringify(ds)}`);
    assert.ok(ds.cells < folder.count, `virtualized Develop strip keeps DOM bounded (${ds.cells} cells for ${folder.count} items)`);
    // Offscreen far-right photo must NOT even be mounted/loaded eagerly.
    const farPresent = await page.eval(`!!document.querySelector('.filmstrip-cell[data-id="${folder.last}"]')`);
    assert.equal(farPresent, false, "offscreen Develop filmstrip cell is not eagerly mounted/loaded");

    // Scrolling Develop filmstrip to the end recycles far-left cells and loads the true last photo's thumbnail.
    await page.eval("(() => { const l = document.querySelector('.filmstrip-list'); l.scrollLeft = l.scrollWidth; })()");
    await page.waitFor(`document.querySelector('.filmstrip-cell[data-id="${folder.last}"] img')?.hasAttribute('src') === true`, {timeout: 10000, what: "far-right Develop filmstrip cell loads after scroll"});
    assert.ok(state.maxInFlightThumbs <= 3, `Develop HTTP peak thumbs after scroll=${state.maxInFlightThumbs}`);

    // Develop editing still works cleanly.
    await page.eval("okDevelop.instance.setParam('exposure', 0.75)");
    assert.equal(await page.eval("okDevelop.state.params.exposure"), 0.75);
  });

  await check("unsupported warm endpoint (404) is completely harmless, shows no toast/errors, and backs off", async () => {
    state.reset();
    state.warmMode = "404";
    await page.press("g");
    await page.waitFor("!!globalThis.okphotosLibrary && okphotosLibrary.state.view === 'grid' && !!document.querySelector('.lib')?.dataset.ready", {timeout: 15000});
    await sleep(160);
    const wCount1 = state.warmReqs.length;
    assert.ok(wCount1 <= 1, `expected at most 1 warm probe before backoff, got ${wCount1}`);
    const gStats = await page.eval("okphotosLibrary.grid.stats()");
    assert.equal(gStats.warmUnsupported, true, "grid warmer marked unsupported after 404");

    // Further scrolling does not retry unsupported warm endpoint.
    await page.eval("document.querySelector('.lib-grid').scrollTop = 12000; true");
    await sleep(200);
    assert.equal(state.warmReqs.length, wCount1, "no further warm POSTs after 404 backoff");
    // No error toast surfaced to user.
    const errToasts = await page.eval("[...document.querySelectorAll('.toast.error, .toast.warn')].length");
    assert.equal(errToasts, 0, "no error/warn toast shown for unsupported warm endpoint");
  });

  await check("no exceptions, console errors or CSP violations", async () => {
    const csp = await page.eval("window.__csp || []");
    assert.deepEqual([...page.problems, ...csp], []);
  });
} finally {
  state.releaseWarm();
  server.close();
  await browser.close();
}

console.log(`img-scheduling smoke: ${passed} passed, ${failures.length} failed`);
if (failures.length) process.exit(1);
