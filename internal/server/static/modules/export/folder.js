// modules/export/folder.js - a minimal folder chooser for the export destination over
// GET /api/fs/list (API.md 7): directories only, crumbs, a listbox with one tab stop. D4's source
// browser (modules/import/source.js) is built around the import source (shortcuts, files, scan
// hints) and its styles live in import.css, so this is a small one of its own.
//
// Keys inside the list: Up/Down/Home/End move, Enter or Right opens the folder, Left or Backspace
// goes up. Mod+Enter chooses the folder shown; Esc closes without choosing.
import {el, uid, render} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {crumbs, parentOf} from "../import/model.js";
import {destProblem} from "./model.js";

const fsErrorText = (err, path) => {
  switch (err?.code) {
    case "fs_not_found": return `${path} does not exist.`;
    case "fs_denied": return `${path} is not readable (permission denied).`;
    case "fs_not_dir": return `${path} is a file, not a folder.`;
    case "bad_request": return `${path} is not an absolute path.`;
    default: return err?.message || String(err);
  }
};

// Resolves to the chosen absolute path, or null.
export function chooseFolder(ctx, {start = null, status = null, title = "Choose the export folder"} = {}) {
  const api = ctx.api;
  const crumbBar = el("nav.exp-crumbs", {"aria-label": "Path"});
  const listId = uid("exp-dirs");
  const list = el("div.exp-dirlist", {role: "listbox", tabindex: "0", id: listId, "aria-label": "Folders"});
  const note = el("p.exp-browse-note", {hidden: true});
  const error = el("p.error.exp-browse-error", {role: "alert", hidden: true});
  const body = el("div.exp-browser", crumbBar, note, error, list);
  let listing = null;
  let rows = [];
  let active = 0;
  let seq = 0;

  const d = ctx.ui.dialog({
    title, body, size: "md", cls: "exp-folder-dialog", initialFocus: list,
    actions: [
      {label: "Cancel", value: null},
      {label: "Choose this folder", kind: "primary", run: () => {
        if (!listing) throw new Error("No folder is shown.");
        const problem = blocked(listing);
        if (problem) throw new Error(problem);
        return listing.path;
      }},
    ],
  });

  function blocked(l) {
    if (l.in_root) return `This folder is inside the ${l.in_root.role} storage folder; export writes outside the storage folders.`;
    return destProblem(l.path, status);
  }

  async function open(path, {fallback = true} = {}) {
    const n = ++seq;
    list.setAttribute("aria-busy", "true");
    try {
      const r = await api.get(`/api/fs/list${api.query({path, files: 0})}`, {quiet: true});
      if (n !== seq) return;
      listing = r;
      error.hidden = true;
      paint();
    } catch (err) {
      if (n !== seq) return;
      // A typed destination that does not exist yet: show its nearest existing parent.
      if (fallback && err?.code === "fs_not_found" && path && path !== "/") return open(parentOf(path), {fallback: true});
      if (fallback && path && listing === null) return open(null, {fallback: false});
      error.textContent = fsErrorText(err, path || "the home folder");
      error.hidden = false;
    } finally {
      if (n === seq) list.removeAttribute("aria-busy");
    }
  }

  function paint() {
    const l = listing;
    render(crumbBar, crumbs(l.path).map((c, i, all) => [
      i > 1 ? el("span.exp-crumb-sep", "/") : null,
      el("button.quiet.small.exp-crumb", {type: "button", "aria-current": i === all.length - 1 ? "location" : null, onclick: () => open(c.path, {fallback: false})}, c.name),
    ]));
    const problem = blocked(l);
    note.hidden = !problem;
    note.textContent = problem || "";
    note.classList.toggle("error", !!problem);
    rows = [];
    if (l.parent) rows.push({name: "..", path: l.parent, up: true, readable: true});
    for (const e of l.entries) if (e.dir) rows.push(e);
    active = 0;
    render(list, rows.length ? rows.map((r, i) => {
      const row = el("div.exp-dir", {role: "option", id: `${listId}-${i}`, "aria-selected": "false", dataset: {path: r.path, index: String(i)}, class: r.readable === false ? "unreadable" : null},
        icon(r.up ? "chevron" : "folder"), el("span", r.up ? "Parent folder" : r.name));
      row.addEventListener("click", () => setActive(i));
      row.addEventListener("dblclick", () => enter(i));
      return row;
    }) : el("p.muted.exp-empty", "No folders here. The export creates the folder you type if it does not exist."));
    if (l.truncated) list.append(el("p.muted.exp-empty", "Only the first 5000 entries are shown."));
    list.dataset.path = l.path;
    setActive(0);
  }

  function setActive(i) {
    if (!rows.length) { list.removeAttribute("aria-activedescendant"); return; }
    active = Math.max(0, Math.min(rows.length - 1, i));
    for (const n of list.querySelectorAll(".exp-dir")) n.setAttribute("aria-selected", String(Number(n.dataset.index) === active));
    const node = list.querySelector(`#${CSS.escape(`${listId}-${active}`)}`);
    list.setAttribute("aria-activedescendant", node.id);
    node.scrollIntoView({block: "nearest"});
  }
  function enter(i) {
    const r = rows[i];
    if (r && r.readable !== false) open(r.path, {fallback: false});
  }

  list.addEventListener("keydown", (e) => {
    if (e.ctrlKey || e.metaKey || e.altKey) return;
    const page = Math.max(1, Math.floor(list.clientHeight / 30));
    const keys = {
      ArrowDown: () => setActive(active + 1), ArrowUp: () => setActive(active - 1), Home: () => setActive(0), End: () => setActive(rows.length - 1),
      PageDown: () => setActive(active + page), PageUp: () => setActive(active - page),
      Enter: () => enter(active), ArrowRight: () => { if (!rows[active]?.up) enter(active); },
      ArrowLeft: () => { if (listing?.parent) open(listing.parent, {fallback: false}); }, Backspace: () => { if (listing?.parent) open(listing.parent, {fallback: false}); },
    };
    if (!keys[e.key]) return;
    e.preventDefault();
    keys[e.key]();
  });
  list.dataset.nativeKeys = "up down left right home end pageup pagedown enter backspace";

  open(start || null);
  return d.result;
}
