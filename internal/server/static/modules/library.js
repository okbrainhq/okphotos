// modules/library.js - D1 placeholder for the Library module (WP-D2 replaces this file).
import {placeholderPage, liveCard, kv} from "./placeholder.js";
import {count} from "../lib/format.js";

export default {
  async mount(root, ctx) {
    const facts = liveCard("Library", async () => {
      const [folders, page] = await Promise.all([
        ctx.api.get("/api/folders", {quiet: true, signal: ctx.signal}),
        ctx.api.get("/api/assets?limit=1", {quiet: true, signal: ctx.signal}),
      ]);
      return kv([
        ["Photos", count(folders.total)],
        ["Folders", count(folders.folders.length)],
        ["Listed", `${count(page.matched)} of ${count(page.total)} (default scope)`],
        ["View", ctx.route.path || "grid"],
      ]);
    }, {description: "Live from GET /api/folders and GET /api/assets."});
    root.append(placeholderPage("library", {extra: [facts]}));
    ctx.events.on("folders", () => facts.reload());
    ctx.events.on("reconnect", () => facts.reload());
  },
};
