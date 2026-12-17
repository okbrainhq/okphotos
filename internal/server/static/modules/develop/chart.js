// modules/develop/chart.js - the WP-00 synthetic chart card (GET /api/dev/chart, rendered by
// the C core through cgo and painted as raw RGBA8), kept on the Develop start page as the
// diagnostic of the browser → API → cgo → C path. Moved here from D1's placeholder unchanged in
// behaviour: it asks the daemon first, even under the mock, and falls back to the mock's chart
// only when the daemon cannot be reached. At most one request in flight and one pending.
import {slider} from "../../lib/components.js";
import {setText} from "../../lib/dom.js";

export function chartCard(ctx) {
  const card = document.getElementById("tpl-dev-chart").content.firstElementChild.cloneNode(true);
  const canvas = card.querySelector("#chart");
  const g = canvas.getContext("2d");
  const badge = card.querySelector("[data-chart-badge]");
  const timing = card.querySelector("[data-chart-timing]");
  const exposure = slider({label: "Exposure", min: -5, max: 5, step: 0.05, value: 0, reset: 0, format: (v) => `${v >= 0 ? "+" : ""}${v.toFixed(2)} EV`, onInput: () => renderChart()});
  card.querySelector("[data-chart-controls]").prepend(exposure);
  card.querySelector("[data-chart-reset]").addEventListener("click", () => { exposure.set(0); renderChart(); });

  let inFlight = null;
  let pending = false;
  let useReal = ctx.api.backendMode() !== "mock";
  let stopped = false;
  const setBadge = (cls, text) => { badge.className = `badge ${cls}`.trim(); setText(badge, text); };

  async function renderChart() {
    if (stopped) return;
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
        useReal = false;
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
      if (pending && !stopped) { pending = false; renderChart(); }
    }
  }
  renderChart();
  card.stop = () => { stopped = true; inFlight?.abort(); };
  return card;
}
