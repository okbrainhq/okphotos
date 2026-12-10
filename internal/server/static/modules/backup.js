// modules/backup.js - D1 placeholder for the Backup module (WP-D5 replaces this file).
import {placeholderPage, liveCard, kv} from "./placeholder.js";
import {bytes, stamp, count} from "../lib/format.js";
import {button} from "../lib/components.js";

export default {
  async mount(root, ctx) {
    const facts = liveCard("Catalog backups", async () => {
      const b = await ctx.api.get("/api/backup", {quiet: true, signal: ctx.signal});
      return kv([
        ["State", b.state],
        ["Backup root", b.root ? `${b.root.path ?? "not set"} (${b.root.state})` : "–"],
        ["Schedule", b.schedule ? `${b.schedule.mode}${b.schedule.mode === "daily" ? ` at ${b.schedule.at}` : ""}` : "–"],
        ["Last", b.last ? `${b.last.name} · ${bytes(b.last.size)} · ${stamp(b.last.at)}` : "never"],
        ["Next", stamp(b.next_at)],
        ["Snapshots", count(b.snapshots?.length ?? 0)],
      ]);
    }, {description: "Live from GET /api/backup."});
    const run = button("Back up now", async () => {
      try {
        const {job_id} = await ctx.api.post("/api/backup/run", {}, {expect: []});
        ctx.ui.job(job_id, {title: "Back up catalog"});
      } catch { /* reported by the API error toast */ }
    }, {glyph: "backup"});
    root.append(placeholderPage("backup", {lead: run, extra: [facts]}));
    ctx.events.on("backup", () => facts.reload());
  },
};
