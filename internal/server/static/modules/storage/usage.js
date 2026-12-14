// modules/storage/usage.js - tier usage (API.md 8.1: what each root holds, the inbox from status)
// and cache usage (8.5: five kinds with caps and pins, the inbox high-water mark, the STATE and
// CACHE disks), live from `cache` events. Eviction is per kind; thumbnails are never evicted.
import {el, render} from "../../lib/dom.js";
import {button, badge, progressBar} from "../../lib/components.js";
import {bytes, count, plural} from "../../lib/format.js";
import {errorText, notice, ROLE_TITLE, rootBadge} from "./shared.js";

const KIND_TEXT = {
  thumbs: "Thumbnails (384 px), kept for every photo",
  previews: "Rendered previews (2048 px)",
  embedded: "Camera-embedded previews",
  originals: "Originals fetched from the roots",
  proxies: "Develop proxies",
};

export function createUsage(ctx, {roots}) {
  const tiers = el("div.st-tiers");
  const cacheBody = el("div.st-cache");
  const messages = el("div.st-usage-messages");
  const node = el("div.st-usage",
    el("div.card", el("div.card-head", el("h2", "Tier usage"), el("p", "What the catalog stores on each root. Free space is what the filesystem reports and may mean little on a network mount.")), el("div.inset", tiers)),
    el("div.card", el("div.card-head", el("h2", "SSD cache and inbox"), el("p", "Caches regenerate and can be evicted. The inbox holds imported originals not yet verified on a root: it is never evicted.")), el("div.inset", messages, cacheBody)));
  let cache = null;
  // The same rule as the Import view (import/model.js pauseReason): a full inbox drains only
  // while the working root is online.
  const workingState = () => roots.roots.find((r) => r.role === "working")?.state || null;
  const inboxPausedText = () => {
    const w = workingState();
    return w && w !== "online" ? `import paused: inbox full, working root ${w}` : "import paused: inbox full";
  };

  function paintTiers() {
    const status = ctx.store.get().status?.library;
    const rows = roots.roots.filter((r) => r.role === "working" || r.role === "picked").map((r) => {
      const free = r.free_bytes_hint;
      const bar = progressBar({label: `${r.role} usage`});
      if (free != null && r.bytes != null) bar.set({done: r.bytes, total: r.bytes + free});
      else bar.set({done: 0, total: 1});
      return el("div.st-tier", {dataset: {role: r.role, state: r.state}},
        el("div.st-tier-head", el("strong", ROLE_TITLE[r.role]), rootBadge(r.state), el("span.muted", r.path || "not set")),
        bar,
        el("div.st-tier-nums", el("span", `${count(r.assets ?? 0)} photos`), el("span", bytes(r.bytes ?? 0)), el("span.muted", free != null ? `${bytes(free)} free (reported)` : "free space unknown")));
    });
    if (status) {
      rows.push(el("div.st-tier", {dataset: {role: "inbox"}},
        el("div.st-tier-head", el("strong", "Inbox"), status.inbox.count ? badge(workingState() === "online" ? "waiting for the working root" : `not draining: working root ${workingState() || "not set"}`, "attention") : badge("empty", "good"), el("span.muted", "under STATE")),
        el("div.st-tier-nums", el("span", `${count(status.inbox.count)} photos`), el("span", bytes(status.inbox.bytes)), el("span.muted", `${count(status.picked)} of ${count(status.assets)} photos are on the picked root`))));
    }
    render(tiers, ...rows);
  }

  function paintCache() {
    if (!cache) return;
    const rows = cache.kinds.map((k) => {
      const bar = progressBar({label: `${k.kind} cache`});
      if (k.cap_bytes > 0) bar.set({done: k.bytes, total: k.cap_bytes, tone: k.bytes > k.cap_bytes * 0.95 ? "attention" : ""});
      else if (k.cap_bytes === 0) bar.set({done: k.bytes > 0 ? 1 : 0, total: 1});
      else bar.set({done: 0, total: 1});
      const evict = k.evictable ? button("Evict", () => evict(k), {kind: "small quiet", glyph: "trash", disabled: k.bytes - k.pinned_bytes <= 0}) : null;
      if (evict) evict.dataset.kind = k.kind;
      const capLabel = k.cap_bytes === 0 ? " (on-demand only)" : k.cap_bytes != null ? ` of ${bytes(k.cap_bytes)}` : " (no cap)";
      return el("div.st-cache-row", {dataset: {kind: k.kind}},
        el("div.st-cache-head", el("strong", k.kind), el("span.muted", KIND_TEXT[k.kind] || ""), el("span.st-spacer"), evict),
        bar,
        el("div.st-tier-nums", el("span", `${bytes(k.bytes)}${capLabel}`), el("span.muted", `${count(k.count)} files`), k.pinned_bytes ? el("span.muted", `${bytes(k.pinned_bytes)} pinned`) : null));
    });
    const inbox = cache.inbox;
    const disk = (name, d) => el("div.st-disk", el("strong", name), el("span.muted", d.path), el("span", `${bytes(d.free_bytes)} free of ${bytes(d.total_bytes)}`));
    render(cacheBody, ...rows,
      el("div.st-cache-row", {dataset: {kind: "inbox"}},
        el("div.st-cache-head", el("strong", "inbox"), el("span.muted", "Imported originals not yet verified on the working root"), el("span.st-spacer"), inbox.paused ? badge(inboxPausedText(), "attention") : null),
        el("div.st-tier-nums", el("span", `${bytes(inbox.bytes)} · ${plural(inbox.count, "file")}`), el("span.muted", `import pauses below ${bytes(inbox.min_free_bytes)} free on the STATE disk`))),
      el("div.st-disks", disk("STATE", cache.disks.state), disk("CACHE", cache.disks.cache)));
  }

  async function evict(k) {
    const ok = await ctx.ui.confirm({title: `Evict the ${k.kind} cache?`, message: `Unpinned ${k.kind} (${bytes(k.bytes - k.pinned_bytes)}) are removed from the SSD. They are fetched or rendered again when needed${k.kind === "originals" ? ", which reads the originals through the mount" : ""}.`, confirmLabel: "Evict"});
    if (!ok) return;
    try {
      const r = await ctx.api.post("/api/storage/cache/evict", {kinds: [k.kind]});
      render(messages, notice("good", `Freed ${bytes(r.freed_bytes)} of ${k.kind}.`));
      load();
    } catch (err) {
      render(messages, notice("error", `Evict failed: ${errorText(err)}`));
    }
  }

  async function load() {
    try {
      cache = await ctx.api.get("/api/storage/cache", {quiet: true, signal: ctx.signal});
      paintCache();
    } catch (err) {
      if (err?.name !== "AbortError") render(cacheBody, notice("error", errorText(err)));
    }
  }

  ctx.events.on("cache", (body) => { cache = body; paintCache(); });
  roots.on(() => { paintTiers(); paintCache(); });
  ctx.onCleanup(ctx.store.select((s) => s.status, paintTiers));
  return {node, load: () => { paintTiers(); return load(); }};
}
