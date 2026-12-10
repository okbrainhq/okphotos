// modules/storage.js - D1 placeholder for the Storage module (WP-D5 replaces this file).
import {placeholderPage, liveCard} from "./placeholder.js";
import {table, badge} from "../lib/components.js";
import {bytes, count} from "../lib/format.js";

const TONE = {online: "good", offline: "error", stalled: "attention", foreign: "error", unset: "dim"};

export default {
  async mount(root, ctx) {
    const roots = liveCard("Storage folders", async () => {
      const r = await ctx.api.get("/api/storage/roots", {quiet: true, signal: ctx.signal});
      return table([
        {key: "role", label: "Role", cls: "state-col"},
        {key: "path", label: "Path", render: (x) => x.path || "not set"},
        {key: "state", label: "State", cls: "state-col", render: (x) => badge(x.state, TONE[x.state] || "")},
        {key: "assets", label: "Photos", cls: "size-col", render: (x) => count(x.assets)},
        {key: "bytes", label: "Size", cls: "size-col", render: (x) => bytes(x.bytes)},
      ], r.roots, {dense: true});
    }, {description: "Live from GET /api/storage/roots."});
    const plan = liveCard("Pending plan", async () => {
      const p = await ctx.api.get("/api/storage/plan", {quiet: true, signal: ctx.signal});
      return table([
        {key: "kind", label: "Operation"},
        {key: "count", label: "Count", cls: "size-col", render: (g) => count(g.count)},
        {key: "bytes", label: "Size", cls: "size-col", render: (g) => bytes(g.bytes)},
        {key: "held", label: "Held", cls: "size-col", render: (g) => (g.held ? badge("held", "attention") : "no")},
      ], p.groups, {dense: true});
    }, {description: "Live from GET /api/storage/plan; it follows marks through plan events."});
    root.append(placeholderPage("storage", {extra: [roots, plan]}));
    let t = 0;
    ctx.events.on("plan", () => { clearTimeout(t); t = setTimeout(() => plan.reload(), 300); });
    ctx.events.on("root", () => roots.reload());
    ctx.onCleanup(() => clearTimeout(t));
  },
};
