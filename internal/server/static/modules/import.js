// modules/import.js - D1 placeholder for the Import module (WP-D4 replaces this file).
import {placeholderPage, liveCard} from "./placeholder.js";
import {table} from "../lib/components.js";
import {bytes} from "../lib/format.js";

export default {
  async mount(root, ctx) {
    const sources = liveCard("Sources", async () => {
      const {sources} = await ctx.api.get("/api/import/sources", {quiet: true, signal: ctx.signal});
      return table([
        {key: "kind", label: "Kind", cls: "state-col"},
        {key: "label", label: "Label"},
        {key: "path", label: "Path"},
        {key: "free", label: "Free", cls: "size-col", render: (s) => (s.free_bytes == null ? "–" : bytes(s.free_bytes))},
      ], sources, {dense: true, empty: "No sources."});
    }, {description: "Live from GET /api/import/sources."});
    root.append(placeholderPage("import", {extra: [sources]}));
  },
};
