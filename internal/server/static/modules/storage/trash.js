// modules/storage/trash.js - the trash (API.md 4.6, 8.7): trashed photos (GET /api/assets?trashed=1)
// in a virtual list with a selection, Restore (POST /api/assets/trash, trashed: false), and Empty
// trash: a separate, explicitly confirmed job that removes the files under .okphotos/trash/ on
// the tier roots that are online. A root that is offline is skipped; with both offline nothing is
// sent. The UI never says the space was freed: the server behind the folder may keep its own bin.
import {el, setText, render} from "../../lib/dom.js";
import {button, badge} from "../../lib/components.js";
import {bytes, count, plural, ago, stamp} from "../../lib/format.js";
import * as M from "./model.js";
import {createVirtualList} from "./vlist.js";
import {followJob, jobPanel, confirmExplicit, errorText, notice} from "./shared.js";

export function createTrash(ctx, {roots, keys = {}}) {
  const selected = new Set();
  let folders = new Map();
  let matched = null;
  let emptyJob = null;
  const countNode = el("strong.st-trash-count", "–");
  const selNode = el("span.st-trash-sel.muted");
  const restoreBtn = button("Restore selected", () => restoreSelected(), {glyph: "undo", keys: keys.restore || null, cls: "st-restore"});
  const allBtn = button("Select all", () => selectAll(), {kind: "small quiet", keys: keys.all || null});
  const noneBtn = button("Select none", () => { selected.clear(); paintSel(); list.repaint(); }, {kind: "small quiet"});
  const emptyBtn = button("Empty trash…", () => emptyTrash(), {kind: "destructive", glyph: "trash", keys: keys.empty || null, cls: "st-empty"});
  const reasonNode = el("p.st-trash-reason.attention", {hidden: true});
  const messages = el("div.st-trash-messages");
  const panel = jobPanel({title: "Empty trash"});
  panel.hidden = true;

  const list = createVirtualList({
    fetchPage: (after, limit, signal) => fetchPage(after, limit, signal),
    total: null, rowHeight: 30, height: 420, pageSize: 200, label: "Trashed photos (Space toggles the selection)", empty: "The trash is empty.",
    key: (a) => a.id, renderRow, selectable: true, cls: "st-trash-list",
    onActivate: (a) => { if (selected.has(a.id)) selected.delete(a.id); else selected.add(a.id); paintSel(); list.repaint(); },
  });
  const node = el("div.st-trash",
    el("div.card",
      el("div.card-head.split",
        el("div", el("h2", "Trash"), el("p", "Trashed photos are moved into .okphotos/trash/ on their root when the plan is applied; nothing is deleted until you empty the trash. Restoring before that cancels the trash move; after it, a move brings the file back.")),
        el("div.actions", emptyBtn)),
      el("div.inset.st-trash-tools", countNode, selNode, el("span.st-spacer"), allBtn, noneBtn, restoreBtn),
      el("div.inset.st-trash-notes", reasonNode, messages, panel),
      el("div.st-op-row.st-trash-row.st-op-headrow", {"aria-hidden": "true"}, el("span", ""), el("span", "Photo"), el("span", "Folder"), el("span", "Size"), el("span", "Root"), el("span", "State"), el("span", "Trashed")),
      list.node));

  async function fetchPage(after, limit, signal) {
    if (!folders.size) await loadFolders();
    const r = await ctx.api.get(`/api/assets${ctx.api.query({trashed: 1, sort: "name:asc", after, limit})}`, {quiet: true, signal});
    if (!after) { matched = r.matched; setText(countNode, plural(r.matched ?? 0, "trashed photo")); countNode.dataset.n = String(r.matched ?? 0); }
    return r;
  }
  async function loadFolders() {
    try {
      const r = await ctx.api.get("/api/folders", {quiet: true, signal: ctx.signal});
      folders = new Map(r.folders.map((f) => [f.id, f.path]));
    } catch { /* paths shown as ids */ }
  }

  function renderRow(row, a) {
    row.className = "st-vrow st-op-row st-trash-row";
    if (!a) { render(row, el("span"), el("span.muted", "Loading…")); return; }
    const on = selected.has(a.id);
    row.dataset.id = String(a.id);
    row.classList.toggle("selected", on);
    const done = a.pending?.kind !== "trash"; // the trash move already ran (or nothing pending)
    const box = el("input", {type: "checkbox", tabindex: "-1", "aria-label": `Select ${a.name}`});
    box.checked = on;
    box.addEventListener("change", () => { if (box.checked) selected.add(a.id); else selected.delete(a.id); paintSel(); list.repaint(); });
    render(row, 
      el("span", box),
      el("span.st-op-name", a.name),
      el("span.muted.st-op-where", folders.get(a.folder_id) ?? `folder ${a.folder_id}`),
      el("span.muted", bytes(a.size)),
      el("span.muted", a.tier),
      el("span", done ? badge("in trash", "dim", {title: "In .okphotos/trash/ on its root"}) : badge(`trash ${a.pending.state}`, "attention", {title: "The trash move has not run yet"})),
      el("span.muted", {title: stamp(a.trashed_at)}, ago(a.trashed_at)));
  }

  function paintSel() {
    setText(selNode, selected.size ? `${plural(selected.size, "photo")} selected` : "");
    restoreBtn.disabled = !selected.size;
    const st = roots.states();
    const online = M.TIER_ROLES.filter((r) => M.isOnline(st, r));
    const running = emptyJob && !M.isTerminalJob(emptyJob);
    emptyBtn.disabled = !online.length || running || matched === 0;
    const off = M.TIER_ROLES.filter((r) => !M.isOnline(st, r));
    reasonNode.hidden = !off.length;
    reasonNode.textContent = !online.length
      ? `Empty trash is not possible now: ${off.map((r) => `${r} root ${st.get(r) || "unknown"}`).join(", ")}. Nothing is attempted on a root that is not online.`
      : off.length ? `The ${off.join(" and ")} root is ${off.map((r) => st.get(r)).join("/")}: emptying skips it, and its trashed photos stay until a later run.` : "";
  }

  async function selectAll() {
    try {
      const r = await ctx.api.get("/api/assets/ids?trashed=1&sort=name:asc", {quiet: true, signal: ctx.signal});
      for (const id of r.ids) selected.add(id);
      paintSel();
      list.repaint();
    } catch (err) {
      render(messages, notice("error", errorText(err)));
    }
  }

  async function restoreSelected() {
    const ids = [...selected];
    if (!ids.length) return;
    try {
      for (let i = 0; i < ids.length; i += 50000) {
        await ctx.api.post("/api/assets/trash", {ids: ids.slice(i, i + 50000), trashed: false});
      }
      selected.clear();
      render(messages, notice("good", `${plural(ids.length, "photo")} restored from the trash. Photos whose trash move already ran come back with a move in the next plan.`));
      reload();
    } catch (err) {
      render(messages, notice("error", `Restore failed: ${errorText(err)}`));
    }
  }

  async function emptyTrash() {
    const st = roots.states();
    const online = M.TIER_ROLES.filter((r) => M.isOnline(st, r));
    if (!online.length) { paintSel(); return; }
    const skipped = M.TIER_ROLES.filter((r) => !online.includes(r));
    const ok = await confirmExplicit(ctx.ui, {
      title: "Empty the trash?",
      message: `Every file under .okphotos/trash/ on the ${online.join(" and ")} root${online.length > 1 ? "s" : ""} is removed, and trashed photos whose trash move has completed leave the catalog. This cannot be undone from OKPhotos.`,
      body: el("div",
        skipped.length ? el("p.attention", `The ${skipped.join(" and ")} root is not online and is skipped.`) : null,
        el("p.muted", "The server behind the folder may keep its own recycle bin, so OKPhotos cannot tell whether this frees space.")),
      confirmLabel: "Empty trash",
    });
    if (!ok) return;
    try {
      const r = await ctx.api.post("/api/storage/trash/empty", {confirm: true}, {expect: ["job_running"]});
      watch(r.job_id);
    } catch (err) {
      if (err?.code === "job_running") watch(err.data?.job_id);
      else render(messages, notice("error", `Empty trash failed to start: ${errorText(err)}`));
    }
  }

  function watch(jobId) {
    panel.hidden = false;
    messages.replaceChildren();
    followJob(ctx, jobId, (j) => {
      emptyJob = j;
      panel.update(j);
      paintSel();
      if (j.state === "done" && j.result) {
        render(messages, notice("good", `Removed ${plural(j.result.files, "file")} (${bytes(j.result.bytes)}); ${plural(j.result.assets, "photo")} left the catalog. Whether the server behind the folder freed the space depends on its own recycle bin.`));
        messages.dataset.result = JSON.stringify(j.result);
        reload();
      }
    });
  }

  function reload() {
    matched = null;
    paintSel();
    return list.reset({total: null});
  }

  roots.on(paintSel);
  ctx.events.on("assets", (ev) => { if (node.isConnected && (ev.reason === "trash" || ev.reason === "restore" || ev.ids === null)) reloadSoon(); });
  let t = 0;
  const reloadSoon = () => { clearTimeout(t); t = setTimeout(() => reload(), 400); };
  ctx.onCleanup(() => clearTimeout(t));

  return {node, reload, restoreSelected, emptyTrash, selectAll, list, get selected() { return selected; }};
}
