// modules/settings/system.js - Settings → System: the WP-00 status page (GET /api/status), moved
// here unchanged from the D1 placeholder of modules/settings.js.
import {liveCard, kv} from "../placeholder.js";
import {count, stamp} from "../../lib/format.js";

// ---- System: the WP-00 status page ---------------------------------------------------------------
export function buildSystem(ctx, panel) {
  const card = liveCard("Daemon", async () => {
    const s = await ctx.api.get("/api/status", {quiet: true, signal: ctx.signal});
    return kv([
      ["Version", `${s.version} · API v${s.api}`],
      ["Process", `pid ${s.pid} · port ${s.port} · up since ${stamp(s.started_at)}`],
      ["Imaging core", `${s.core.version}${s.core.stub ? " (stubs)" : ""} · ABI ${s.core.abi} · ${(s.core.caps || []).join(", ")}`],
      ["State directory", s.state_dir],
      ["Cache directory", s.cache_dir],
      ["Library", s.library ? `${count(s.library.assets)} photos · ${count(s.library.picked)} picked · ${s.library.library_id}` : "No library yet"],
      ["Backend", ctx.api.backendMode() === "mock" ? "in-browser mock API" : "daemon"],
    ]);
  }, {description: "GET /api/status"});
  panel.append(card);
}
