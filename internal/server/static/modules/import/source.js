// modules/import/source.js - choosing the source directory: the typed path (validated through
// GET /api/fs/list, errors shown under the field), the shortcuts of GET /api/import/sources
// (cards, drives, home, recent; keys 1-9), and the directory browser over GET /api/fs/list.
//
// The browser is a listbox with one tab stop (aria-activedescendant): arrows move, Enter or
// Right opens a folder, Left or Backspace goes up. Opening a folder makes it the source; the
// listing the module starts with (the home directory) does not, so nothing is scanned by
// accident.
import {el, uid} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {bytes, count, plural} from "../../lib/format.js";
import {setTip, badge} from "../../lib/components.js";
import {tidyPath, crumbs, parentOf} from "./model.js";

const SOURCE_ICON = {card: "card", drive: "drive", home: "home", recent: "pending"};
const KIND_TEXT = {card: "Card", drive: "Drive", home: "Home", recent: "Recent"};

// Error codes of GET /api/fs/list and POST /api/import/scan as a line under the field.
export function fsErrorText(err, path) {
  switch (err?.code) {
    case "bad_request": return `Not an absolute path: type a path that starts with "/".`;
    case "fs_not_found": return `${path} does not exist.`;
    case "fs_denied": return `${path} is not readable (permission denied).`;
    case "fs_not_dir": return `${path} is a file, not a folder.`;
    case "source_in_state": return err.message || "The source is inside OKPhotos' own STATE, CACHE, backup or previews folder.";
    case "network": return "The daemon does not answer.";
    default: return err?.message || String(err);
  }
}

export function createSource({api, signal, onChoose, onListing, onSubmitted, onLeave = null}) {
  // ---- typed path -------------------------------------------------------------------------------
  const input = el("input.imp-path", {type: "text", spellcheck: "false", autocomplete: "off", placeholder: "/media/me/CARD", "aria-label": "Source folder path", "aria-describedby": null});
  const errorId = uid("imp-src-err");
  const error = el("p.imp-field-error.error", {id: errorId, role: "alert", hidden: true});
  input.setAttribute("aria-describedby", errorId);
  const goBtn = el("button.small", {type: "button"}, "Open");
  setTip(goBtn, "Open the typed path", "Enter");
  const field = el("div.imp-field",
    el("label.field-label", {for: input.id || (input.id = uid("imp-src"))}, "Folder to import from"),
    el("div.imp-path-row", input, goBtn),
    error);

  // ---- shortcuts --------------------------------------------------------------------------------
  const shortcutList = el("div.imp-shortcuts", {role: "list", "aria-label": "Shortcuts"});
  let shortcuts = [];

  // ---- browser ----------------------------------------------------------------------------------
  const crumbBar = el("nav.imp-crumbs", {"aria-label": "Path"});
  const rootNote = el("div.imp-browse-note", {hidden: true});
  const listId = uid("imp-dirs");
  const list = el("div.imp-dirlist", {role: "listbox", tabindex: "0", id: listId, "aria-label": "Folders"});
  const filesNote = el("p.imp-files-note.muted");
  const browseError = el("p.imp-browse-error.error", {hidden: true});
  const browser = el("div.imp-browser", el("div.imp-browser-head", crumbBar), rootNote, browseError, list, filesNote);

  let listing = null;   // the last GET /api/fs/list body shown
  let rows = [];        // [{name, path, dir, readable, parent?}]
  let activeRow = 0;
  let chosen = null;    // the chosen source path (validated)
  let reqSeq = 0;
  let ctl = null;

  function showError(text) {
    error.textContent = text || "";
    error.hidden = !text;
    input.setAttribute("aria-invalid", text ? "true" : "false");
  }

  // Lists `path`. choose: make it the source when the listing succeeds. Resolves to the listing
  // or null (error shown in the field when fromField, else in the browser).
  async function open(path, {choose = true, fromField = false, focusList = false} = {}) {
    const seq = ++reqSeq;
    ctl?.abort();
    ctl = new AbortController();
    const onAbort = () => ctl?.abort();
    signal?.addEventListener("abort", onAbort, {once: true});
    list.setAttribute("aria-busy", "true");
    try {
      const r = await api.get(`/api/fs/list${api.query({path, files: 1})}`, {quiet: true, signal: ctl.signal});
      if (seq !== reqSeq) return null;
      const keepName = listing && r.path === parentOf(listing.path) ? listing.path : null;
      setListing(r, {keepPath: keepName});
      browseError.hidden = true;
      if (choose) {
        chosen = r.path;
        input.value = r.path;
        showError("");
        onChoose?.(r.path, r);
      }
      if (focusList) list.focus();
      return r;
    } catch (err) {
      if (err?.name === "AbortError" || seq !== reqSeq) return null;
      const text = fsErrorText(err, path);
      if (fromField) showError(text);
      else { browseError.textContent = text; browseError.hidden = false; }
      return null;
    } finally {
      if (seq === reqSeq) list.removeAttribute("aria-busy");
      signal?.removeEventListener("abort", onAbort);
    }
  }

  function setListing(r, {keepPath = null} = {}) {
    listing = r;
    onListing?.(r);
    crumbBar.replaceChildren(...crumbs(r.path).flatMap((c, i, all) => {
      const last = i === all.length - 1;
      const b = el("button.imp-crumb", {type: "button", tabindex: "-1", "aria-current": last ? "location" : null}, c.name);
      b.addEventListener("click", () => open(c.path, {choose: true, focusList: true}));
      return i > 1 ? [el("span.imp-crumb-sep", {"aria-hidden": "true"}, "/"), b] : [b];
    }));
    const dirs = r.entries.filter((e) => e.dir);
    const files = r.entries.filter((e) => !e.dir);
    rows = [];
    if (r.parent) rows.push({name: "..", path: r.parent, dir: true, readable: true, parent: true});
    rows.push(...dirs);
    list.replaceChildren(...rows.map((e, i) => {
      const row = el("div.imp-dir", {role: "option", id: `${listId}-${i}`, dataset: {path: e.path, index: String(i)}, "aria-selected": "false", class: e.readable ? null : "denied"},
        icon(e.parent ? "undo" : "folder"),
        el("span.imp-dir-name", e.parent ? "Parent folder" : e.name),
        e.readable ? null : el("span.imp-dir-meta", "no access"));
      return row;
    }));
    if (!dirs.length) list.append(el("div.imp-dir-empty.muted", "No subfolders."));
    let start = rows.findIndex((e) => !e.parent);
    if (keepPath) { const k = rows.findIndex((e) => e.path === keepPath); if (k >= 0) start = k; }
    setActiveRow(start < 0 ? 0 : start, {scroll: true});
    // Files here, by extension.
    const ext = new Map();
    for (const f of files) {
      const dot = f.name.lastIndexOf(".");
      const x = dot > 0 ? f.name.slice(dot + 1).toUpperCase() : "no extension";
      ext.set(x, (ext.get(x) || 0) + 1);
    }
    const parts = [...ext].sort((a, b) => b[1] - a[1]).slice(0, 6).map(([x, n]) => `${count(n)} ${x}`);
    filesNote.textContent = files.length
      ? `${plural(files.length, "file")} directly in this folder${parts.length ? ` (${parts.join(", ")}${ext.size > 6 ? ", …" : ""})` : ""}${r.truncated ? "; listing cut at 5,000 entries" : ""}. Subfolders are scanned too.`
      : `${plural(dirs.length, "subfolder")}, no files directly here. The scan includes every subfolder.`;
    // Inside a storage root?
    if (r.in_root) {
      rootNote.hidden = false;
      rootNote.replaceChildren(icon("storage"), el("span",
        r.in_root.role === "backup" || r.in_root.role === "previews"
          ? `This is inside the ${r.in_root.role} root: it cannot be imported.`
          : `Inside the ${r.in_root.role} root${r.in_root.folder ? ` (library folder ${r.in_root.folder})` : ""}: files here are already stored. Use “Add in place” instead of copying them.`));
      rootNote.dataset.role = r.in_root.role;
    } else rootNote.hidden = true;
  }

  function setActiveRow(i, {scroll = true} = {}) {
    if (!rows.length) { list.removeAttribute("aria-activedescendant"); return; }
    activeRow = Math.max(0, Math.min(rows.length - 1, i));
    for (const n of list.querySelectorAll(".imp-dir[aria-selected=true]")) n.setAttribute("aria-selected", "false");
    const node = list.children[activeRow];
    if (!node) return;
    node.setAttribute("aria-selected", "true");
    list.setAttribute("aria-activedescendant", node.id);
    if (scroll) node.scrollIntoView({block: "nearest"});
  }

  list.addEventListener("click", (e) => {
    const row = e.target.closest(".imp-dir");
    if (!row) return;
    setActiveRow(Number(row.dataset.index), {scroll: false});
    list.focus();
  });
  list.addEventListener("dblclick", (e) => {
    const row = e.target.closest(".imp-dir");
    if (row) openActive();
  });

  function openActive() {
    const r = rows[activeRow];
    if (r) open(r.path, {choose: true, focusList: true});
  }
  function goUp() {
    if (listing?.parent) open(listing.parent, {choose: true, focusList: true});
  }

  async function submitField() {
    const raw = input.value;
    const home = shortcuts.find((s) => s.kind === "home")?.path || null;
    const path = tidyPath(raw, home);
    if (!path) { showError(raw.trim() ? `Not an absolute path: type a path that starts with "/".` : "Type a folder path, browse, or pick a shortcut."); return null; }
    return open(path, {choose: true, fromField: true});
  }
  goBtn.addEventListener("click", () => submitField());
  input.addEventListener("keydown", (e) => {
    if (e.key === "Enter" && !e.isComposing && !(e.ctrlKey || e.metaKey)) { e.preventDefault(); submitField().then((r) => { if (r) onSubmitted?.(r); }); }
    else if (e.key === "ArrowDown" && !e.altKey) { e.preventDefault(); list.focus(); }
    else if (e.key === "Escape" && onLeave) { e.preventDefault(); e.stopPropagation(); onLeave(); }
  });
  input.addEventListener("input", () => {
    if (chosen !== null && input.value !== chosen) { chosen = null; onChoose?.(null, null); }
    if (!error.hidden) showError("");
  });

  // Mounts can change without a library event. Poll only while Import is visible,
  // scheduling after each response so a slow drive never backs up requests.
  let shortcutTimer = 0;
  let loadingShortcuts = false;
  let shortcutSnapshot = null;
  document.addEventListener("visibilitychange", loadShortcuts, {signal});
  window.addEventListener("focus", loadShortcuts, {signal});
  signal?.addEventListener("abort", () => clearTimeout(shortcutTimer), {once: true});

  async function loadShortcuts() {
    clearTimeout(shortcutTimer);
    if (loadingShortcuts || signal?.aborted || document.hidden) return;
    loadingShortcuts = true;
    try {
      const r = await api.get("/api/import/sources", {quiet: true, signal});
      const next = r.sources || [];
      const snapshot = JSON.stringify(next);
      if (signal?.aborted || snapshot === shortcutSnapshot) return;
      shortcuts = next;
      shortcutSnapshot = snapshot;
    } catch (err) {
      // Keep the last good list during a transient failure. The next poll retries.
      if (err?.name === "AbortError" || shortcutSnapshot !== null) return;
      shortcutList.replaceChildren(el("p.muted", `Shortcuts unavailable: ${err.message}`));
      return;
    } finally {
      loadingShortcuts = false;
      if (!signal?.aborted && !document.hidden) shortcutTimer = setTimeout(loadShortcuts, 1000);
    }
    const focused = shortcutList.contains(document.activeElement) ? document.activeElement.dataset : null;
    shortcutList.replaceChildren(...shortcuts.map((s, i) => {
      const n = i < 9 ? String(i + 1) : null;
      const b = el("button.imp-shortcut", {type: "button", role: "listitem", dataset: {path: s.path, kind: s.kind}},
        el("span.imp-sc-key", n ? el("kbd", n) : null),
        icon(SOURCE_ICON[s.kind] || "folder"),
        el("span.imp-sc-main",
          el("span.imp-sc-label", s.label, s.read_only ? el("span.imp-sc-ro", " · read-only") : null),
          el("span.imp-sc-path", s.path)),
        el("span.imp-sc-meta", s.total_bytes != null ? `${bytes(s.free_bytes)} free of ${bytes(s.total_bytes)}` : KIND_TEXT[s.kind] || s.kind));
      setTip(b, `${KIND_TEXT[s.kind] || s.kind}: ${s.path}`, n);
      b.addEventListener("click", () => useShortcut(i));
      return b;
    }));
    if (!shortcuts.length) shortcutList.append(el("p.muted", "No cards or drives are mounted."));
    markChosen();
    if (focused) {
      const i = shortcuts.findIndex((s) => s.path === focused.path && s.kind === focused.kind);
      (shortcutList.children[i] || input).focus({preventScroll: true});
    }
  }

  function useShortcut(i, {focusList = false} = {}) {
    const s = shortcuts[i];
    if (!s) return false;
    open(s.path, {choose: true, focusList});
    return true;
  }

  function markChosen() {
    for (const b of shortcutList.querySelectorAll(".imp-shortcut")) b.classList.toggle("chosen", b.dataset.path === chosen);
  }

  return {
    field, input, shortcutList, browser, list,
    open, openActive, goUp, submitField, useShortcut, loadShortcuts, showError, markChosen,
    move(delta) { setActiveRow(activeRow + delta); },
    moveTo(i) { setActiveRow(i < 0 ? rows.length - 1 : i); },
    get pageRows() { return Math.max(1, Math.floor(list.clientHeight / 30)); },
    get chosen() { return chosen; },
    get listing() { return listing; },
    get shortcuts() { return shortcuts; },
    // Sets the field without listing (a restored session); the source counts as chosen.
    restore(path) { chosen = path; input.value = path; markChosen(); },
    clear() { chosen = null; input.value = ""; markChosen(); },
    badgeFor(kind) { return badge(KIND_TEXT[kind] || kind, "dim"); },
  };
}
