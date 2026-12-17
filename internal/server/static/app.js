// app.js - boot: choose the backend (daemon or in-browser mock), then start the shell.
//
//   ?mock=1   use the mock API (mock/index.js) for everything
//   ?mock=0   always use the daemon
//   (none)    use the daemon, unless it answers 501 not_implemented for the library
//             (GET /api/folders), that is, before WP-C2 has landed
// Mock options: mock_assets=N (default 100000), mock_library=0 (first-run state, no library),
// mock_latency=ms (per response), mock_speed=x (job speed multiplier).
import {setBackend, HEADER, consumeRootsCap} from "./api.js";
import {startShell} from "./shell.js";

async function daemonWantsMock() {
  try {
    const res = await fetch("/api/folders", {headers: {[HEADER]: "1"}, credentials: "omit", cache: "no-store"});
    return res.status === 501;
  } catch {
    return false; // unreachable: stay on the daemon and show it as offline
  }
}

async function boot() {
  // Capture and immediately strip any per-launch macOS roots capability fragment before routing
  // or making any network request.
  consumeRootsCap();
  const params = new URLSearchParams(location.search);
  const choice = params.get("mock");
  const useMock = choice === "1" || (choice !== "0" && await daemonWantsMock());
  let mode = "real";
  if (useMock) {
    const {createMock} = await import("./mock/index.js");
    const num = (name, fallback) => (params.has(name) && Number.isFinite(Number(params.get(name))) ? Number(params.get(name)) : fallback);
    const mock = await createMock({
      assets: num("mock_assets", 100000),
      library: params.get("mock_library") !== "0",
      latency: num("mock_latency", 0),
      speed: num("mock_speed", 1),
    });
    setBackend({mode: "mock", fetch: mock.fetch, EventSource: mock.EventSource, imageURL: mock.imageURL});
    globalThis.okphotosMock = mock; // dev hooks: okphotosMock.control.setRootState("picked", "offline")
    mode = "mock";
  }
  document.documentElement.dataset.backend = mode;
  globalThis.okphotos = startShell({mode});
}

boot().catch((err) => {
  console.error("OKPhotos failed to start", err);
  const main = document.getElementById("main");
  if (main) main.textContent = `OKPhotos failed to start: ${err?.message || err}`;
});
