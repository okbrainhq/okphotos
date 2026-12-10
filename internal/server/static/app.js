// app.js - the WP-00 shell: module switcher, daemon status and the synthetic chart.
// WP-D1 replaces this with the real shell; api.js and theme.css stay.
import {api, apiFrame} from "./api.js";

const $ = (selector) => document.querySelector(selector);
const text = (selector, value) => { $(selector).textContent = value; };

// ---- module switcher ----
const panels = [...document.querySelectorAll("[data-panel]")];
function showPanel() {
  const wanted = location.hash.slice(1);
  const name = panels.some((p) => p.dataset.panel === wanted) ? wanted : "system";
  for (const panel of panels) panel.hidden = panel.dataset.panel !== name;
  for (const link of document.querySelectorAll("[data-nav]")) {
    if (link.dataset.nav === name) link.setAttribute("aria-current", "page");
    else link.removeAttribute("aria-current");
  }
}
addEventListener("hashchange", showPanel);
showPanel();

// ---- status ----
function setConnection(ok, label) {
  $("#status-dot").className = `dot ${ok ? "good" : "error"}`;
  text("#status-text", label);
}

async function loadStatus() {
  const cards = $("#status-cards");
  cards.setAttribute("aria-busy", "true");
  try {
    const s = await api("GET", "/api/status");
    text("#m-version", s.version);
    text("#m-daemon", `API v${s.api} · pid ${s.pid} · port ${s.port} · up since ${s.started_at}`);
    text("#m-core", `${s.core.version}${s.core.stub ? " (stubs)" : ""}`);
    text("#m-core-detail", `ABI ${s.core.abi} · ${(s.core.caps || []).join(", ")}`);
    text("#m-state", s.state_dir);
    text("#m-cache", `cache ${s.cache_dir}`);
    text("#m-library", s.library ? `${s.library.assets} photos` : "No library yet");
    text("#m-library-detail", s.library ? s.library.library_id : "Storage folders are set up in Settings (WP-C4).");
    setConnection(true, "127.0.0.1 only");
  } catch (err) {
    setConnection(false, "Daemon unreachable");
    text("#m-daemon", err.message);
  } finally {
    cards.removeAttribute("aria-busy");
  }
}
$("#refresh-status").addEventListener("click", loadStatus);

// ---- synthetic chart: at most one request in flight and one pending (docs/API.md 6.3) ----
const canvas = $("#chart");
const ctx2d = canvas.getContext("2d");
const slider = $("#chart-exposure");
let inFlight = null;   // AbortController of the running request
let pending = false;   // a newer value arrived while a request was running

function setBadge(cls, label) {
  const badge = $("#chart-badge");
  badge.className = `badge ${cls}`.trim();
  badge.textContent = label;
}

async function renderChart() {
  if (inFlight) { pending = true; inFlight.abort(); return; }
  inFlight = new AbortController();
  const exposure = Number(slider.value);
  text("#chart-exposure-value", `${exposure >= 0 ? "+" : ""}${exposure.toFixed(2)} EV`);
  const started = performance.now();
  try {
    const frame = await apiFrame("GET", `/api/dev/chart?w=960&h=640&exposure=${exposure}`, undefined,
      {signal: inFlight.signal});
    if (canvas.width !== frame.width || canvas.height !== frame.height) {
      canvas.width = frame.width;
      canvas.height = frame.height;
    }
    ctx2d.putImageData(new ImageData(frame.pixels, frame.width, frame.height), 0, 0);
    setBadge("good", "rendered through cgo");
    text("#chart-timing", `${frame.width}×${frame.height} · ${(performance.now() - started).toFixed(0)} ms round trip`);
  } catch (err) {
    if (err?.name !== "AbortError") {
      setBadge("error", "failed");
      text("#chart-timing", err.message);
    }
  } finally {
    inFlight = null;
    if (pending) { pending = false; renderChart(); }
  }
}
slider.addEventListener("input", renderChart);
$("#chart-reset").addEventListener("click", () => { slider.value = "0"; renderChart(); });

loadStatus();
renderChart();
