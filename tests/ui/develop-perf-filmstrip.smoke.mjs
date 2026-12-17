// tests/ui/develop-perf-filmstrip.smoke.mjs - browser regression & timing pass for Develop:
//   Part 1 (real okphotos-native daemon on seeded scratch fixtures with synthetic DNG originals):
//     - Measures click -> first preview and click -> first canvas for Library->Develop handoff,
//       preloaded filmstrip click, and click immediately after an unsaved edit;
//     - Verifies bounded upcoming preload (filmstrip thumbnails + decoded /img/preview LRU) across
//       filmstrip page boundaries;
//     - Verifies flicker-free filmstrip thumbnail replacement on real daemon edit + save.
//   Part 2 (real Chromium HTTP fault/timing tests against local HTTP image/prefetch server):
//     - Slow replacement (350 ms): prior bitmap stays continuously visible until new decoded;
//     - Failed replacement (HTTP 500): prior bitmap stays visible, never flashes empty/.noimg;
//     - Rapid edits (slow rev N superseded by fast rev N+1): no flash, late rev N never clobbers N+1;
//     - Quick navigation, selected photo priority, aborted stale prefetch, and recycled-cell safety.
//
//   node tests/ui/develop-perf-filmstrip.smoke.mjs --daemon build/okphotos-native [--chrome PATH]
import {createServer} from "node:http";
import {readFile} from "node:fs/promises";
import {harness, assert, sleep} from "./lib/e2.mjs";

// Valid 1x1 PNG bytes so Chromium decodes real bitmaps on /img/thumb and /img/preview.
const PNG_1X1 = Buffer.from(
  "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+a6i8AAAAASUVORK5CYII=",
  "base64",
);
const STATIC_ROOT = new URL("../../internal/server/static/", import.meta.url);

const h = await harness("develop-perf-filmstrip");
let httpServer = null;

try {
  // ---- Part 1: Real okphotos-native daemon on scratch fixtures ---------------------------------
  const d = await h.daemon({label: "devperf", seed: {assets: 36, originals: true}});
  const page = await h.page(`${d.base}/?mock=0#library/grid?sort=name:asc`, {
    width: 1280,
    height: 800,
    ready: "!!document.querySelector('.lib[data-ready]') && globalThis.okphotosLibrary?.source.count > 0",
  });

  await page.waitFor("document.querySelectorAll('.lib-cell.loaded').length >= 6", {timeout: 15000, what: "Library grid thumbs loaded"});
  const raws = await page.eval(`(async () => {
    const L = okphotosLibrary;
    const ids = L.source.ids.slice(0, 36);
    const r = await fetch('/api/assets/batch', {
      method: 'POST',
      headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'},
      body: JSON.stringify({ids}),
    }).then((x) => x.json());
    return r.items.filter((a) => a.develop?.ok).map((a) => ({id: a.id, sha: a.sha, edit_rev: a.edit_rev}));
  })()`);
  assert(raws.length >= 12, `expected >= 12 developable RAWs, got ${raws.length}`);

  await page.eval(`(() => {
    window.__devProbe = {
      measureOpen(actionFn) {
        return new Promise((resolve) => {
          const t0 = performance.now();
          let firstPreview = null;
          let firstCanvas = null;
          const prevFrames = Number(document.querySelector('.dev-canvas')?.dataset.frames || 0);
          const prevId = globalThis.okDevelop?.state?.id ?? null;
          const step = () => {
            const now = performance.now();
            const openImg = document.querySelector('.dev-opening img:not([hidden])');
            const canvas = document.querySelector('.dev-canvas');
            const frames = Number(canvas?.dataset.frames || 0);
            const curId = globalThis.okDevelop?.state?.id ?? null;
            const changed = prevId === null || curId !== prevId;
            if (firstPreview === null && changed && openImg && openImg.complete && openImg.naturalWidth > 0) {
              firstPreview = now - t0;
            }
            if (firstCanvas === null && changed && frames > prevFrames && globalThis.okDevelop?.state?.mode === 'edit') {
              firstCanvas = now - t0;
              if (firstPreview === null) firstPreview = firstCanvas;
              const rec = globalThis.okDevelop?.opens?.at(-1) || null;
              resolve({
                firstPreview: Math.round(firstPreview * 10) / 10,
                firstCanvas: Math.round(firstCanvas * 10) / 10,
                id: curId,
                fromHandoff: Boolean(rec?.fromHandoff),
                fromCache: Boolean(rec?.fromCache),
                previewCached: Boolean(rec?.previewCached),
              });
              return;
            }
            if (now - t0 > 15000) {
              resolve({firstPreview, firstCanvas, timeout: true, id: curId});
              return;
            }
            requestAnimationFrame(step);
          };
          actionFn();
          requestAnimationFrame(step);
        });
      },
    };
  })()`);

  await h.check("real daemon: fast first display from Library handoff, preloaded click, and click after unsaved edit", async () => {
    await page.eval(`okphotosLibrary.selection.single(${raws[0].id})`);
    const mLib = await page.eval(`window.__devProbe.measureOpen(() => {
      window.dispatchEvent(new KeyboardEvent('keydown', {key: 'd', code: 'KeyD', bubbles: true, cancelable: true}));
    })`);
    assert(!mLib.timeout && mLib.id === raws[0].id, `Library -> Develop failed: ${JSON.stringify(mLib)}`);
    assert(mLib.fromHandoff === true, `expected Library -> Develop handoff: ${JSON.stringify(mLib)}`);
    assert(mLib.firstPreview < 400, `Library -> Develop first preview too slow: ${JSON.stringify(mLib)}`);

    // Wait for bounded upcoming preview preloader to decode raws[1]'s /img/preview.
    const nextUrl = `/img/preview/${raws[1].sha}/${raws[1].edit_rev}`;
    await page.waitFor(`okDevelop.instance.isPreviewReady(${JSON.stringify(nextUrl)}) === true`, {timeout: 10000, what: "upcoming preview decoded into LRU"});

    const mNext = await page.eval(`window.__devProbe.measureOpen(() => {
      document.querySelector('.filmstrip-cell[data-id="${raws[1].id}"]').click();
    })`);
    assert(!mNext.timeout && mNext.id === raws[1].id, `filmstrip click failed: ${JSON.stringify(mNext)}`);
    assert(mNext.fromCache === true && mNext.previewCached === true, `expected preloaded preview hit: ${JSON.stringify(mNext)}`);
    assert(mNext.firstPreview < 120, `preloaded filmstrip click first preview too slow: ${JSON.stringify(mNext)}`);

    // Wait briefly so raws[2] preloads, then edit raws[1] and IMMEDIATELY click raws[2] without flushing.
    await page.waitFor(`okDevelop.instance.isPreviewReady(${JSON.stringify(`/img/preview/${raws[2].sha}/${raws[2].edit_rev}`)}) === true`, {timeout: 10000, what: "raws[2] preview decoded"});
    const mAfterEdit = await page.eval(`window.__devProbe.measureOpen(() => {
      okDevelop.instance.setParam('exposure', 1.15);
      document.querySelector('.filmstrip-cell[data-id="${raws[2].id}"]').click();
    })`);
    assert(!mAfterEdit.timeout && mAfterEdit.id === raws[2].id, `click after edit failed: ${JSON.stringify(mAfterEdit)}`);
    assert(mAfterEdit.firstPreview < 150, `click after unsaved edit stalled: ${JSON.stringify(mAfterEdit)}`);

    // Background save of raws[1] must still commit cleanly!
    const end = Date.now() + 5000;
    let savedExp = null;
    while (Date.now() < end) {
      const r = await d.api("GET", `/api/assets/${raws[1].id}/edit`);
      savedExp = r.data?.params?.exposure ?? null;
      if (savedExp === 1.15) break;
      await sleep(30);
    }
    assert(savedExp === 1.15, `previous photo background save did not commit (got ${savedExp})`);
    h.note(`timings (ms): Lib->Dev preview=${mLib.firstPreview} canvas=${mLib.firstCanvas}; preloaded click preview=${mNext.firstPreview} canvas=${mNext.firstCanvas}; after-edit click preview=${mAfterEdit.firstPreview} canvas=${mAfterEdit.firstCanvas}`);
  });

  await h.check("real daemon: bounded preload across filmstrip page boundaries", async () => {
    // Open Develop filtered to developable RAWs so every cell across the page boundary has a real original.
    await page.eval(`location.hash = '#develop?id=${raws[0].id}&kind=raw&sort=name:asc'`);
    await page.waitFor(`okDevelop.state?.id === ${raws[0].id} && okDevelop.state?.mode === 'edit' && okDevelop.state?.renderBusy === false`, {timeout: 10000, what: "RAW-filtered Develop ready"});

    // Scroll to start of strip and find the rightmost visible cell (page boundary).
    const boundary = await page.eval(`(() => {
      const list = document.querySelector('.filmstrip-list');
      list.scrollLeft = 0;
      const w = list.clientWidth || 730;
      const inViewLast = Math.floor((w - 8) / 92);
      const order = okDevelop.instance.state().stripCount;
      const cells = [...document.querySelectorAll('.filmstrip-cell:not([hidden])')]
        .map((c) => ({id: Number(c.dataset.id), x: c.getBoundingClientRect().left}))
        .sort((a, b) => a.x - b.x);
      return {inViewLast, order, visibleIds: cells.slice(0, inViewLast + 1).map((c) => c.id)};
    })()`);
    const edgeId = boundary.visibleIds.at(-1);
    assert(edgeId != null, `could not determine page boundary cell: ${JSON.stringify(boundary)}`);

    // Click the page-boundary photo and wait for settle.
    await page.eval(`document.querySelector('.filmstrip-cell[data-id="${edgeId}"]').click()`);
    await page.waitFor(`okDevelop.state?.id === ${edgeId} && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1 && okDevelop.state?.renderBusy === false`, {timeout: 10000, what: "page-boundary photo open"});

    // Verify next 3 cells across the page boundary are mounted and loaded within bounded concurrency & DOM count.
    await page.waitFor(`(() => {
      const cells = [...document.querySelectorAll('.filmstrip-cell:not([hidden])')]
        .map((c) => ({id: Number(c.dataset.id), x: parseFloat(c.style.transform.replace(/[^0-9.-]/g, '')) || 0, img: c.querySelector('img')}))
        .sort((a, b) => a.x - b.x);
      const pos = cells.findIndex((c) => c.id === ${edgeId});
      if (pos < 0 || pos + 3 >= cells.length) return false;
      for (let k = 1; k <= 3; k++) {
        const img = cells[pos + k].img;
        if (!img || !img.getAttribute('src') || !img.complete || img.naturalWidth <= 0) return false;
      }
      return true;
    })()`, {timeout: 10000, what: "3 lookahead filmstrip cells across page boundary loaded"});

    const stats = await page.eval("okDevelop.instance.stripStats()");
    assert(stats.maxInFlight <= 3 && stats.maxConcurrent <= 3, `filmstrip concurrency exceeded: ${JSON.stringify(stats)}`);
    assert(stats.cells < stats.items, `filmstrip DOM not bounded: ${stats.cells} cells for ${stats.items} items`);

    // Verify upcoming photo across the page boundary also preloaded its /img/preview into LRU.
    await page.waitFor("okDevelop.instance.previewCacheStats().ready >= 2", {timeout: 10000, what: "upcoming previews decoded across page boundary"});
    h.note(`page-boundary strip stats: cells=${stats.cells}/${stats.items}, maxInFlight=${stats.maxInFlight}, previewReady=${(await page.eval("okDevelop.instance.previewCacheStats()")).ready}`);
  });

  await h.check("real daemon: editing active photo updates filmstrip thumbnail with zero blank frames", async () => {
    const targetId = raws[2].id;
    await page.eval(`okDevelop.instance.revealStrip(${targetId}); document.querySelector('.filmstrip-cell[data-id="${targetId}"]').click();`);
    await page.waitFor(`okDevelop.state?.id === ${targetId} && okDevelop.state?.mode === 'edit' && okDevelop.state?.renderBusy === false`, {timeout: 10000, what: "target photo ready"});

    const res = await page.eval(`(async () => {
      const cell = document.querySelector('.filmstrip-cell[data-id="${targetId}"]');
      await new Promise((r) => {
        const check = () => {
          const img = cell?.querySelector('img');
          if (img && img.getAttribute('src') && img.complete && img.naturalWidth > 0 && !img.hidden) r();
          else setTimeout(check, 20);
        };
        check();
      });
      const origSrc = cell.querySelector('img').getAttribute('src');
      let blankFrames = 0;
      let srcCleared = 0;
      let noimgSeen = false;
      let running = true;
      const mo = new MutationObserver((recs) => {
        for (const m of recs) {
          if (m.type === 'attributes' && m.attributeName === 'src' && m.target.isConnected && !m.target.getAttribute('src')) {
            srcCleared++;
          }
          if (cell.classList.contains('noimg')) noimgSeen = true;
        }
      });
      mo.observe(cell, {subtree: true, attributes: true, childList: true});
      const raf = () => {
        const img = cell.querySelector('img');
        if (!img || !img.getAttribute('src') || img.hidden || !img.complete || img.naturalWidth === 0 || cell.classList.contains('noimg')) {
          blankFrames++;
        }
        if (running) requestAnimationFrame(raf);
      };
      requestAnimationFrame(raf);
      okDevelop.instance.setParam('exposure', 0.85);
      await okDevelop.instance.flush();
      const end = performance.now() + 8000;
      while (performance.now() < end) {
        const img = cell.querySelector('img');
        if (img && img.getAttribute('src') !== origSrc && img.complete && img.naturalWidth > 0) break;
        await new Promise((r) => setTimeout(r, 15));
      }
      await new Promise((r) => setTimeout(r, 80));
      running = false;
      mo.disconnect();
      const finalImg = cell.querySelector('img');
      return {
        origSrc,
        finalSrc: finalImg?.getAttribute('src') || null,
        naturalWidth: finalImg?.naturalWidth || 0,
        blankFrames,
        srcCleared,
        noimgSeen,
        stats: okDevelop.instance.stripStats(),
      };
    })()`);
    assert(res.finalSrc && res.finalSrc !== res.origSrc, `thumbnail URL did not update: ${JSON.stringify(res)}`);
    assert(res.naturalWidth > 0, `final thumbnail not decoded: ${JSON.stringify(res)}`);
    assert(res.blankFrames === 0, `observed ${res.blankFrames} blank frames during real edit replacement`);
    assert(res.srcCleared === 0, `connected img src was cleared ${res.srcCleared} times`);
    assert(res.noimgSeen === false, "cell flashed .noimg during replacement");
    assert(res.stats.replacementCompleted >= 1, `expected replacementCompleted >= 1: ${JSON.stringify(res.stats)}`);
  });

  await h.check("real daemon: rapid A->B->A reopen with delayed close & unsaved edit avoids session_gone", async () => {
    const aId = raws[2].id;
    const bId = raws[3].id;
    await page.eval(`okDevelop.instance.revealStrip(${aId}); okDevelop.instance.revealStrip(${bId}); true`);
    await page.eval(`(() => {
      window.__origFetch = window.fetch.bind(window);
      window.fetch = (url, init) => {
        if (typeof url === 'string' && url.includes('/api/develop/close')) {
          return new Promise((r) => setTimeout(r, 40)).then(() => window.__origFetch(url, init));
        }
        return window.__origFetch(url, init);
      };
    })()`);
    try {
      await page.eval(`okDevelop.instance.setParam('exposure', 1.35); document.querySelector('.filmstrip-cell[data-id="${bId}"]').click();`);
      await sleep(5);
      await page.eval(`document.querySelector('.filmstrip-cell[data-id="${aId}"]').click();`);
      await page.waitFor(`okDevelop.state?.id === ${aId} && okDevelop.state?.mode === 'edit' && okDevelop.state?.renderBusy === false`, {timeout: 10000, what: "reopened A after delayed close"});
      await sleep(120);
      await page.eval("okDevelop.instance.setParam('contrast', 12);");
      await page.eval("okDevelop.instance.flush()");
      await page.waitFor("okDevelop.state?.renderBusy === false", {timeout: 10000, what: "render after delayed close"});
      const state = await page.eval("({exp: okDevelop.state.params.exposure, con: okDevelop.state.params.contrast, errs: okDevelop.errors.slice()})");
      assert(state.exp === 1.35 && state.con === 12, `unsaved edit lost on rapid reopen: ${JSON.stringify(state)}`);
      assert(!state.errs.some((e) => e.code === "session_gone"), `session_gone during rapid A->B->A: ${JSON.stringify(state.errs)}`);
    } finally {
      await page.eval("if (window.__origFetch) { window.fetch = window.__origFetch; delete window.__origFetch; } true");
    }
  });

  // Seeded library includes a few damaged/video assets whose /img/thumb legitimately answers 503.
  await h.clean(page, "real daemon Develop perf/filmstrip", {
    allow: (f) => f.status === 503 && f.url.startsWith("/img/"),
  });
  await page.close();

  // ---- Part 2: Controlled HTTP slow/failed/rapid replacement & quick navigation -----------------
  const ctl = {
    defaultThumbDelayMs: 15,
    thumbRules: new Map(), // exact path -> {delayMs, status}
    inFlightThumbs: 0,
    maxInFlightThumbs: 0,
    thumbReqs: [],
    previewReqs: [],
    reset() {
      this.thumbRules.clear();
      this.inFlightThumbs = 0;
      this.maxInFlightThumbs = 0;
      this.thumbReqs.length = 0;
      this.previewReqs.length = 0;
    },
  };

  httpServer = createServer(async (req, res) => {
    const path = new URL(req.url, "http://localhost").pathname;
    if (path.startsWith("/img/thumb/")) {
      const rule = ctl.thumbRules.get(path) || {delayMs: ctl.defaultThumbDelayMs, status: 200};
      const rec = {path, status: rule.status, delayMs: rule.delayMs, aborted: false, t: Date.now()};
      ctl.thumbReqs.push(rec);
      ctl.inFlightThumbs++;
      if (ctl.inFlightThumbs > ctl.maxInFlightThumbs) ctl.maxInFlightThumbs = ctl.inFlightThumbs;
      let done = false;
      const finish = () => {
        if (done) return;
        done = true;
        ctl.inFlightThumbs = Math.max(0, ctl.inFlightThumbs - 1);
      };
      const timer = setTimeout(() => {
        if (done) return;
        finish();
        if (rule.status !== 200) {
          res.writeHead(rule.status, {"Content-Type": "text/plain", "Cache-Control": "no-store"}).end("injected error");
        } else {
          res.writeHead(200, {
            "Content-Type": "image/png",
            "Cache-Control": "private, max-age=31536000, immutable",
          }).end(PNG_1X1);
        }
      }, rule.delayMs);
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
      ctl.previewReqs.push({path, t: Date.now()});
      setTimeout(() => {
        if (res.writableEnded) return;
        res.writeHead(200, {
          "Content-Type": "image/png",
          "Cache-Control": "private, max-age=31536000, immutable",
        }).end(PNG_1X1);
      }, 15);
      return;
    }
    const file = path === "/" ? "index.html" : path.replace(/^\/static\//, "");
    const type = {html: "text/html", js: "text/javascript", css: "text/css", woff2: "font/woff2", svg: "image/svg+xml"}[file.split(".").pop()];
    try {
      if (!type || !/^[\w.-]+(\/[\w.-]+)*$/.test(file)) throw Error();
      const body = await readFile(new URL(file, STATIC_ROOT));
      res.writeHead(200, {"Content-Type": type, "Cache-Control": "no-store"}).end(body);
    } catch { res.writeHead(404).end(); }
  });
  await new Promise((resolve) => httpServer.listen(0, "127.0.0.1", resolve));
  const mockBase = `http://127.0.0.1:${httpServer.address().port}`;

  const mp = await h.page(`${mockBase}/?mock=1&mock_assets=2000&mock_speed=20#library/grid`, {
    width: 1280,
    height: 800,
    ready: "!!globalThis.okphotosMock && !!globalThis.okphotosLibrary",
  });

  // Route /img/* to our controlled HTTP server and log /api/develop/prefetch calls.
  await mp.eval(`(async () => {
    const api = await import('/static/api.js');
    const m = globalThis.okphotosMock;
    window.__prefetchLog = [];
    window.__holdPrefetch = false;
    api.setBackend({
      mode: 'mock',
      EventSource: m.EventSource,
      imageURL: (p) => p,
      fetch: async (path, init) => {
        if (path === '/api/develop/prefetch') {
          const entry = {ids: JSON.parse(init.body).asset_ids, aborted: false, priority: init.priority || null, t: performance.now()};
          init.signal?.addEventListener('abort', () => { entry.aborted = true; });
          window.__prefetchLog.push(entry);
          if (window.__holdPrefetch) {
            return new Promise((_, reject) => init.signal?.addEventListener('abort', () => reject(init.signal.reason || new DOMException('aborted', 'AbortError'))));
          }
        }
        return m.fetch(path, init);
      },
    });
  })()`);

  // Find a folder with >= 30 photos and >= 8 developable RAWs.
  const folder = await mp.eval(`(async () => {
    const fs = (await okphotosMock.fetch('/api/folders').then((r) => r.json())).folders;
    for (const f of fs) {
      const ids = (await okphotosMock.fetch('/api/assets/ids?folder=' + f.id).then((r) => r.json())).ids;
      if (ids.length < 30) continue;
      const items = (await okphotosMock.fetch('/api/assets/batch', {
        method: 'POST', headers: {'X-OKPhotos': '1', 'Content-Type': 'application/json'},
        body: JSON.stringify({ids: ids.slice(0, 30)}),
      }).then((r) => r.json())).items;
      const raws = items.filter((a) => a.develop?.ok);
      if (raws.length >= 8) return {id: f.id, total: ids.length, firstId: ids[0], lastId: ids.at(-1), raws: raws.slice(0, 8)};
    }
    return null;
  })()`);
  assert(folder, "need mock folder with >= 30 photos and >= 8 RAWs");

  const active = folder.raws[0];
  await mp.eval(`location.hash = '#develop?id=${active.id}&folder=${folder.id}'`);
  await mp.waitFor(`okDevelop.state?.id === ${active.id} && okDevelop.state?.mode === 'edit' && Number(document.querySelector('.dev-canvas')?.dataset.frames) >= 1`, {timeout: 15000, what: "mock Develop active photo"});
  await mp.waitFor(`(() => {
    const img = document.querySelector('.filmstrip-cell[data-id="${active.id}"] img');
    return Boolean(img && img.getAttribute('src') && img.complete && img.naturalWidth > 0 && !img.hidden);
  })()`, {timeout: 10000, what: "active filmstrip cell loaded"});

  await h.check("slow replacement (350 ms): prior bitmap stays visible continuously until new rev decodes", async () => {
    const curRev = await mp.eval("okDevelop.state.rev");
    const nextRev = curRev + 1;
    const oldPath = `/img/thumb/${active.sha}/${curRev}`;
    const newPath = `/img/thumb/${active.sha}/${nextRev}`;
    ctl.thumbRules.set(newPath, {delayMs: 350, status: 200});

    const res = await mp.eval(`(async () => {
      const cell = document.querySelector('.filmstrip-cell[data-id="${active.id}"]');
      let blankFrames = 0;
      let srcCleared = 0;
      let noimgSeen = false;
      let midSrc = null;
      let midNaturalWidth = 0;
      let running = true;
      const mo = new MutationObserver((recs) => {
        for (const m of recs) {
          if (m.type === 'attributes' && m.attributeName === 'src' && m.target.isConnected && !m.target.getAttribute('src')) srcCleared++;
          if (cell.classList.contains('noimg')) noimgSeen = true;
        }
      });
      mo.observe(cell, {subtree: true, attributes: true, childList: true});
      const raf = () => {
        const img = cell.querySelector('img');
        if (!img || !img.getAttribute('src') || img.hidden || !img.complete || img.naturalWidth === 0 || cell.classList.contains('noimg')) blankFrames++;
        if (running) requestAnimationFrame(raf);
      };
      requestAnimationFrame(raf);

      okDevelop.instance.setParam('exposure', 0.45);
      await okDevelop.instance.flush();
      // Sample mid-flight (120 ms into 350 ms delay): MUST still display old rev bitmap!
      await new Promise((r) => setTimeout(r, 120));
      const midImg = cell.querySelector('img');
      midSrc = midImg?.getAttribute('src') || null;
      midNaturalWidth = midImg?.naturalWidth || 0;

      // Wait for slow rev to finish & swap atomically.
      const end = performance.now() + 4000;
      while (performance.now() < end) {
        const img = cell.querySelector('img');
        if (img && img.getAttribute('src') === ${JSON.stringify(newPath)} && img.complete && img.naturalWidth > 0) break;
        await new Promise((r) => setTimeout(r, 15));
      }
      running = false;
      mo.disconnect();
      const finImg = cell.querySelector('img');
      return {midSrc, midNaturalWidth, finalSrc: finImg?.getAttribute('src') || null, finalW: finImg?.naturalWidth || 0, blankFrames, srcCleared, noimgSeen};
    })()`);

    assert(res.midSrc === oldPath && res.midNaturalWidth > 0, `expected prior bitmap (${oldPath}) mid-flight, got ${JSON.stringify(res)}`);
    assert(res.finalSrc === newPath && res.finalW > 0, `expected swapped bitmap (${newPath}), got ${JSON.stringify(res)}`);
    assert(res.blankFrames === 0 && res.srcCleared === 0 && !res.noimgSeen, `flashed during slow replacement: ${JSON.stringify(res)}`);
  });

  await h.check("failed replacement (HTTP 500): prior bitmap stays visible without flashing empty or .noimg", async () => {
    const curRev = await mp.eval("okDevelop.state.rev");
    const failRev = curRev + 1;
    const prevPath = `/img/thumb/${active.sha}/${curRev}`;
    const failPath = `/img/thumb/${active.sha}/${failRev}`;
    ctl.thumbRules.set(failPath, {delayMs: 30, status: 500});

    const beforeFailed = await mp.eval("okDevelop.instance.stripStats().replacementFailed");
    const res = await mp.eval(`(async () => {
      const cell = document.querySelector('.filmstrip-cell[data-id="${active.id}"]');
      let blankFrames = 0;
      let noimgSeen = false;
      let running = true;
      const raf = () => {
        const img = cell.querySelector('img');
        if (!img || !img.getAttribute('src') || img.hidden || !img.complete || img.naturalWidth === 0 || cell.classList.contains('noimg')) blankFrames++;
        if (cell.classList.contains('noimg')) noimgSeen = true;
        if (running) requestAnimationFrame(raf);
      };
      requestAnimationFrame(raf);
      okDevelop.instance.setParam('exposure', 0.95);
      await okDevelop.instance.flush();
      await new Promise((r) => setTimeout(r, 220));
      running = false;
      const img = cell.querySelector('img');
      return {
        src: img?.getAttribute('src') || null,
        hidden: img?.hidden,
        naturalWidth: img?.naturalWidth || 0,
        noimg: cell.classList.contains('noimg'),
        blankFrames,
        noimgSeen,
        replacementFailed: okDevelop.instance.stripStats().replacementFailed,
      };
    })()`);

    assert(res.src === prevPath && res.naturalWidth > 0 && !res.hidden && !res.noimg, `failed replacement did not keep prior bitmap: ${JSON.stringify(res)}`);
    assert(res.blankFrames === 0 && !res.noimgSeen, `flashed on failed replacement: ${JSON.stringify(res)}`);
    assert(res.replacementFailed > beforeFailed, `expected replacementFailed to increment: ${JSON.stringify(res)}`);
  });

  await h.check("rapid edits (slow rev superseded by fast rev): keeps prior until latest decodes, late response never clobbers", async () => {
    const curRev = await mp.eval("okDevelop.state.rev");
    const slowRev = curRev + 1;
    const fastRev = curRev + 2;
    const slowPath = `/img/thumb/${active.sha}/${slowRev}`;
    const fastPath = `/img/thumb/${active.sha}/${fastRev}`;
    ctl.thumbRules.set(slowPath, {delayMs: 420, status: 200});
    ctl.thumbRules.set(fastPath, {delayMs: 25, status: 200});

    const res = await mp.eval(`(async () => {
      const cell = document.querySelector('.filmstrip-cell[data-id="${active.id}"]');
      let blankFrames = 0;
      let running = true;
      const raf = () => {
        const img = cell.querySelector('img');
        if (!img || !img.getAttribute('src') || img.hidden || !img.complete || img.naturalWidth === 0 || cell.classList.contains('noimg')) blankFrames++;
        if (running) requestAnimationFrame(raf);
      };
      requestAnimationFrame(raf);

      // Edit 1 (slow 420ms thumb)
      okDevelop.instance.setParam('contrast', 15);
      await okDevelop.instance.flush();
      await new Promise((r) => setTimeout(r, 35));
      // Edit 2 (fast 25ms thumb) supersedes Edit 1 while Edit 1 is still in flight!
      okDevelop.instance.setParam('contrast', 35);
      await okDevelop.instance.flush();

      const end = performance.now() + 3000;
      while (performance.now() < end) {
        const img = cell.querySelector('img');
        if (img && img.getAttribute('src') === ${JSON.stringify(fastPath)} && img.complete && img.naturalWidth > 0) break;
        await new Promise((r) => setTimeout(r, 15));
      }
      const afterFast = cell.querySelector('img')?.getAttribute('src') || null;
      // Wait past slowPath's 420ms delay to ensure late slowPath NEVER overwrites fastPath!
      await new Promise((r) => setTimeout(r, 500));
      running = false;
      const afterLate = cell.querySelector('img')?.getAttribute('src') || null;
      return {afterFast, afterLate, blankFrames};
    })()`);

    assert(res.afterFast === fastPath, `fast rev did not swap in: ${JSON.stringify(res)}`);
    assert(res.afterLate === fastPath, `late slow rev clobbered newer rev: ${JSON.stringify(res)}`);
    assert(res.blankFrames === 0, `observed ${res.blankFrames} blank frames during rapid edits`);
  });

  await h.check("cell recycle during slow replacement & quick navigation abort stale work cleanly", async () => {
    // 1. Start a slow replacement on active photo, then immediately scroll strip to far end (recycling cell).
    const curRev = await mp.eval("okDevelop.state.rev");
    const recycleRev = curRev + 1;
    const slowPath = `/img/thumb/${active.sha}/${recycleRev}`;
    ctl.thumbRules.set(slowPath, {delayMs: 350, status: 200});

    await mp.eval("okDevelop.instance.setParam('highlights', -25); okDevelop.instance.flush();");
    await sleep(30);
    await mp.eval("(() => { const l = document.querySelector('.filmstrip-list'); l.scrollLeft = l.scrollWidth; })()");
    await mp.waitFor(`!!document.querySelector('.filmstrip-cell[data-id="${folder.lastId}"] img[src]')`, {timeout: 10000, what: "far-end cell mounted after scroll"});
    await sleep(420);
    const leaked = await mp.eval(`[...document.querySelectorAll('.filmstrip-cell img')].some((img) => img.getAttribute('src') === ${JSON.stringify(slowPath)})`);
    assert(!leaked, "stale slow replacement leaked into a recycled filmstrip cell");

    // 2. Quick navigation: hold prefetch open, step rapidly 5 times -> old prefetches abort, final photo lands cleanly!
    const navStart = folder.raws[1];
    ctl.maxInFlightThumbs = 0;
    await mp.eval("window.__prefetchLog.length = 0; window.__holdPrefetch = true;");
    await mp.eval(`okDevelop.instance.revealStrip(${navStart.id}); document.querySelector('.filmstrip-cell[data-id="${navStart.id}"]').click();`);
    await mp.waitFor(`okDevelop.state?.id === ${navStart.id} && okDevelop.state?.mode === 'edit' && okDevelop.state?.renderBusy === false`, {timeout: 10000});
    await mp.waitFor("window.__prefetchLog.length >= 1", {timeout: 5000, what: "initial prefetch sent"});

    for (let k = 0; k < 5; k++) {
      await mp.press("ArrowRight");
      await sleep(25);
    }
    await mp.waitFor("window.__prefetchLog[0]?.aborted === true", {timeout: 5000, what: "stale prefetch aborted on quick nav"});
    await mp.eval("window.__holdPrefetch = false;");
    await mp.waitFor("okDevelop.state?.mode === 'edit' && okDevelop.state?.renderBusy === false && !document.querySelector('.dev-opening img')", {timeout: 10000, what: "final photo settled after quick nav"});
    await mp.waitFor("window.__prefetchLog.length >= 2", {timeout: 5000, what: "new prefetch sent for landed photo"});

    const navState = await mp.eval(`({
      id: okDevelop.state.id,
      prefetch: window.__prefetchLog,
      stripStats: okDevelop.instance.stripStats(),
    })`);
    assert(navState.id !== navStart.id, "quick navigation moved to new photo");
    assert(navState.prefetch[0].aborted === true, "earlier prefetch was aborted");
    const lastPrefetch = navState.prefetch.at(-1);
    assert(lastPrefetch.ids.length >= 1 && lastPrefetch.ids.length <= 3, `bounded prefetch window: ${JSON.stringify(lastPrefetch)}`);
    assert(lastPrefetch.priority === "low", `prefetch sent at low priority: ${JSON.stringify(lastPrefetch)}`);
    assert(ctl.maxInFlightThumbs <= 3, `filmstrip HTTP concurrency exceeded during quick nav: ${ctl.maxInFlightThumbs}`);
  });

  // Allow the intentional injected HTTP 500 thumbnail failure from the failed-replacement test.
  await h.clean(mp, "controlled HTTP Develop replacement & quick-nav", {
    allow: (f) => f.status === 500 && f.url.startsWith("/img/thumb/"),
  });
  await mp.close();
} finally {
  if (httpServer) await new Promise((r) => httpServer.close(r));
  await h.finish();
}
