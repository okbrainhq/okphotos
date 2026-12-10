// modules/develop.js - D1 placeholder for the Develop module (WP-D3 replaces this file).
// It keeps the WP-00 synthetic chart reachable: GET /api/dev/chart, rendered by the C core
// through cgo and painted as raw RGBA8, with at most one request in flight and one pending
// (API.md 6.3). The chart always asks the daemon first, even under the mock, because its point
// is to prove the cgo path; the mock's chart is used only when the daemon cannot be reached.
import {placeholderPage} from "./placeholder.js";
import {slider} from "../lib/components.js";
import {setText} from "../lib/dom.js";

export default {
  async mount(root, ctx) {
    const card = document.getElementById("tpl-dev-chart").content.firstElementChild.cloneNode(true);
    root.append(placeholderPage("develop", {extra: [card]}));
    const canvas = card.querySelector("#chart");
    const g = canvas.getContext("2d");
    const badge = card.querySelector("[data-chart-badge]");
    const timing = card.querySelector("[data-chart-timing]");
    const exposure = slider({label: "Exposure", min: -5, max: 5, step: 0.05, value: 0, reset: 0, format: (v) => `${v >= 0 ? "+" : ""}${v.toFixed(2)} EV`, onInput: () => renderChart()});
    card.querySelector("[data-chart-controls]").prepend(exposure);
    card.querySelector("[data-chart-reset]").addEventListener("click", () => { exposure.set(0); renderChart(); });

    let inFlight = null;
    let pending = false;
    let useReal = true;
    const setBadge = (cls, text) => { badge.className = `badge ${cls}`.trim(); setText(badge, text); };

    async function renderChart() {
      if (inFlight) { pending = true; inFlight.abort(); return; }
      inFlight = new AbortController();
      const ev = exposure.get();
      const started = performance.now();
      const path = `/api/dev/chart?w=960&h=640&exposure=${ev}`;
      try {
        let frame;
        try {
          frame = await ctx.api.apiFrame("GET", path, undefined, {signal: inFlight.signal, real: useReal, quiet: true});
        } catch (err) {
          if (err?.name === "AbortError" || !useReal || ctx.api.backendMode() !== "mock") throw err;
          useReal = false; // no daemon behind the mock: use the mock's chart
          frame = await ctx.api.apiFrame("GET", path, undefined, {signal: inFlight.signal, quiet: true});
        }
        if (canvas.width !== frame.width || canvas.height !== frame.height) { canvas.width = frame.width; canvas.height = frame.height; }
        g.putImageData(new ImageData(frame.pixels, frame.width, frame.height), 0, 0);
        setBadge("good", useReal ? "rendered through cgo" : "mock chart");
        setText(timing, `${frame.width}×${frame.height} · ${(performance.now() - started).toFixed(0)} ms round trip`);
      } catch (err) {
        if (err?.name !== "AbortError") { setBadge("error", "failed"); setText(timing, err.message); }
      } finally {
        inFlight = null;
        if (pending && !ctx.signal.aborted) { pending = false; renderChart(); }
      }
    }
    ctx.onCleanup(() => inFlight?.abort());
    renderChart();
  },
};
