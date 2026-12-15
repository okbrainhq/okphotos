// modules/import/dest.js - choosing the destination: a library folder path, existing or new
// (POST /api/import/scan creates it on import, API.md 7), typed into a combobox whose list
// offers the existing folders of GET /api/folders. Up and Down move in the list, Enter takes the
// highlighted folder, Esc closes the list. Under the field: whether the folder exists and an
// example of where a file lands, so it is clear what the import will do.
import {el, uid} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {count} from "../../lib/format.js";
import {parseDest, matchFolders, destInfo, landsInHint} from "./model.js";

export function createDest({onChange, onLeave = null, onCreateFolder = null}) {
  const listId = uid("imp-dest-list");
  const input = el("input.imp-dest", {type: "text", spellcheck: "false", autocomplete: "off", role: "combobox",
    "aria-autocomplete": "list", "aria-expanded": "false", "aria-controls": listId, placeholder: "2026/2026-12 Kyoto", "aria-label": "Destination folder in the library"});
  input.id = uid("imp-dest");
  const toggleBtn = el("button.icon-button.small.imp-dest-toggle", {type: "button", tabindex: "-1", "aria-label": "Show existing library folders", "aria-expanded": "false", "aria-controls": listId}, icon("chevron-down"));
  const newFolderBtn = onCreateFolder
    ? el("button.small.imp-dest-new", {type: "button", dataset: {destAction: "create-folder"}, title: "Create a new folder in the library"}, icon("folder-plus"), el("span", "New folder…"))
    : null;
  const list = el("div.imp-dest-list", {role: "listbox", id: listId, "aria-label": "Existing folders", hidden: true});
  const error = el("p.imp-field-error.error", {role: "alert", hidden: true});
  const info = el("div.imp-dest-info");
  const lands = el("p.imp-lands");
  const headRow = el("div.imp-dest-head",
    el("label.field-label", {for: input.id}, "Destination folder"),
    newFolderBtn);
  const field = el("div.imp-field",
    headRow,
    el("div.imp-combo", el("div.imp-combo-row", input, toggleBtn), list),
    error, info, lands);

  let folders = [];
  let matches = [];
  let active = -1;
  let touched = false;   // the owner typed or picked: no more automatic suggestions
  let showAll = false;   // true when browsing all existing folders rather than filtering by input
  let value = "";
  let problem = null;
  let source = null;
  let example = null;    // {rel, destName} of a scanned file

  function setFolders(list_) {
    folders = list_ || [];
    paint();
    if (!list.hidden) fill();
  }

  function fill() {
    const query = showAll ? "" : input.value;
    const limit = Math.max(folders.length, 500);
    matches = matchFolders(folders, query, limit);
    const curLower = value.toLowerCase();
    list.replaceChildren(...matches.map((f, i) => {
      const empty = (f.count_recursive ?? 0) === 0;
      const opt = el("div.imp-dest-opt", {
        role: "option",
        id: `${listId}-${i}`,
        dataset: {index: String(i), path: f.path, folderId: String(f.id), empty: String(empty), current: curLower && f.path.toLowerCase() === curLower ? "true" : null},
        "aria-selected": "false",
        title: `${f.path} · ${empty ? "empty folder" : `${count(f.count_recursive)} photos`}`,
      }, icon("folder"), el("span.imp-dest-path", f.path), el("span.imp-dest-count", empty ? "empty" : count(f.count_recursive)));
      return opt;
    }));
    if (!matches.length) list.append(el("div.imp-dest-none.muted", !showAll && input.value.trim() ? "No existing folder matches: a new one will be created." : "The library has no folders yet."));
    setActive(-1);
  }

  function openList({all = false} = {}) {
    showAll = all;
    fill();
    list.hidden = false;
    input.setAttribute("aria-expanded", "true");
    toggleBtn.setAttribute("aria-expanded", "true");
  }
  function closeList() {
    showAll = false;
    list.hidden = true;
    input.setAttribute("aria-expanded", "false");
    toggleBtn.setAttribute("aria-expanded", "false");
    input.removeAttribute("aria-activedescendant");
    active = -1;
  }

  function setActive(i) {
    active = matches.length ? Math.max(-1, Math.min(matches.length - 1, i)) : -1;
    for (const n of list.querySelectorAll("[aria-selected=true]")) n.setAttribute("aria-selected", "false");
    if (active < 0) { input.removeAttribute("aria-activedescendant"); return; }
    const node = list.children[active];
    node.setAttribute("aria-selected", "true");
    input.setAttribute("aria-activedescendant", node.id);
    node.scrollIntoView({block: "nearest"});
  }

  function take(i) {
    const f = matches[i];
    if (!f) return;
    touched = true;
    set(f.path, {user: true});
    closeList();
  }

  function set(v, {user = false} = {}) {
    input.value = v;
    if (user) touched = true;
    commit();
  }

  function commit() {
    const r = parseDest(input.value);
    value = r.path;
    problem = r.error;
    paint();
    onChange?.(value, problem);
  }

  function paint() {
    error.textContent = problem ? `Not a valid folder path: ${problem}.` : "";
    error.hidden = !problem;
    input.setAttribute("aria-invalid", problem ? "true" : "false");
    if (problem) { info.replaceChildren(); lands.textContent = ""; return; }
    const d = destInfo(folders, value);
    info.dataset.state = d.top ? "top" : d.exists ? "existing" : "new";
    if (d.top) info.replaceChildren(icon("library"), el("span", "Top level of the library: each source subfolder becomes a top-level folder."));
    else if (d.exists) {
      const empty = (d.folder.count_recursive ?? 0) === 0;
      info.replaceChildren(icon("folder"), el("span", "Existing folder ", el("strong", d.folder.path), empty ? " · 0 photos (empty)" : ` · ${count(d.folder.count_recursive)} photos`));
    }
    else info.replaceChildren(icon("plus"), el("span", "New folder ", el("strong", value), d.existingPrefix ? ` inside ${d.existingPrefix}` : "", ": created by the import"));
    lands.replaceChildren(el("span.muted", "Files land in "), el("code", example ? exampleText() : landsInHint(value, source)));
  }

  function exampleText() {
    const dir = example.rel.includes("/") ? example.rel.slice(0, example.rel.lastIndexOf("/")) : "";
    return [value, dir, example.destName].filter(Boolean).join("/");
  }

  input.addEventListener("input", () => { touched = true; showAll = false; commit(); if (document.activeElement === input) { list.hidden ? openList({all: false}) : fill(); } });
  input.addEventListener("focus", () => openList({all: !touched}));
  input.addEventListener("blur", () => setTimeout(() => { if (document.activeElement !== input) closeList(); }, 120));
  toggleBtn.addEventListener("pointerdown", (e) => e.preventDefault());
  toggleBtn.addEventListener("click", () => {
    const wasAllOpen = !list.hidden && showAll;
    if (document.activeElement !== input) input.focus();
    if (wasAllOpen) closeList();
    else openList({all: true});
  });
  input.addEventListener("keydown", (e) => {
    if (e.isComposing) return;
    if (e.key === "ArrowDown") { e.preventDefault(); if (list.hidden) openList({all: !touched}); else setActive(active + 1); }
    else if (e.key === "ArrowUp") { e.preventDefault(); if (!list.hidden) setActive(active - 1); }
    else if (e.key === "Enter" && !(e.ctrlKey || e.metaKey)) {
      if (!list.hidden && active >= 0) { e.preventDefault(); take(active); }
      else if (!list.hidden) { e.preventDefault(); closeList(); }
    } else if (e.key === "Escape" && !list.hidden) { e.preventDefault(); e.stopPropagation(); closeList(); }
    else if (e.key === "Escape" && onLeave) { e.preventDefault(); e.stopPropagation(); onLeave(); }
  });
  list.addEventListener("pointerdown", (e) => e.preventDefault()); // keep the focus in the field
  list.addEventListener("click", (e) => {
    const opt = e.target.closest(".imp-dest-opt");
    if (opt) take(Number(opt.dataset.index));
  });

  if (newFolderBtn) {
    newFolderBtn.addEventListener("click", () => {
      closeList();
      onCreateFolder();
    });
  }

  return {
    field, input, newFolderBtn,
    get value() { return value; },
    get problem() { return problem; },
    get touched() { return touched; },
    set, setFolders, closeList,
    setCreateDisabled(disabled) { if (newFolderBtn) newFolderBtn.disabled = !!disabled; },
    // A suggestion for a new source, unless the owner already chose.
    suggest(v) { if (!touched) { input.value = v; commit(); } },
    setSource(path) { source = path; paint(); },
    setExample(ex) { example = ex; paint(); },
    restore(v, {touched: t = true} = {}) { input.value = v; touched = t; commit(); },
    info: () => destInfo(folders, value),
  };
}
