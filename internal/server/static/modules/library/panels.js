// modules/library/panels.js - the side panels. Left: the source (all photographs, the folder
// tree with counts, collections) and the saved filters. Right: metadata of the active photo and
// its keywords, plus the keyword list. Data comes in through set*(); user actions go out
// through the callbacks; nothing here talks to the API.
import {el, setText} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {panelSection, iconButton, setTip, textInput} from "../../lib/components.js";
import {count, bytes, stamp} from "../../lib/format.js";
import {shutterText} from "./views.js";

const EXPANDED_KEY = "okphotos.library.expanded";

export function createLeftPanel({onSource, onRecursive, onSaved, onSaveCurrent, onSavedMenu, onCollectionMenu}) {
  let expanded = new Set();
  try { expanded = new Set(JSON.parse(localStorage.getItem(EXPANDED_KEY) || "[]")); } catch { /* none */ }
  const saveExpanded = () => { try { localStorage.setItem(EXPANDED_KEY, JSON.stringify([...expanded])); } catch { /* private */ } };

  const allRow = el("button.lib-tree-row.lib-all", {type: "button", dataset: {source: "all"}}, icon("library"), el("span.lib-tree-name", "All photographs"), el("span.lib-tree-count"));
  allRow.addEventListener("click", () => onSource({folder: null, collection: null}));
  const tree = el("div.lib-tree", {role: "list", "aria-label": "Folders"});
  const recursive = el("input", {type: "checkbox"});
  recursive.addEventListener("change", () => onRecursive(recursive.checked));
  const recursiveLabel = el("label.check.lib-recursive", recursive, el("span", "Include subfolders"));
  const folders = panelSection("Folders", el("div", allRow, tree, recursiveLabel), {id: "lib-folders"});

  const colList = el("div.lib-tree", {role: "list", "aria-label": "Collections"});
  const collections = panelSection("Collections", colList, {id: "lib-collections"});

  const savedList = el("div.lib-tree", {role: "list", "aria-label": "Saved filters"});
  const saveBtn = iconButton("plus", "Save the current filter", () => onSaveCurrent(), {cls: "small"});
  const saved = panelSection("Saved filters", savedList, {id: "lib-saved", actions: [saveBtn]});

  const node = el("div.lib-left", folders, collections, saved);
  let data = {folders: [], total: 0};
  let current = {folder: null, collection: null, recursive: true, savedId: null};

  function paintTree() {
    const byParent = new Map();
    for (const f of data.folders) {
      const k = f.parent_id ?? 0;
      if (!byParent.has(k)) byParent.set(k, []);
      byParent.get(k).push(f);
    }
    const frag = document.createDocumentFragment();
    const walk = (parent, depth) => {
      for (const f of byParent.get(parent) || []) {
        const kids = byParent.has(f.id);
        const open = expanded.has(f.id);
        const caret = el("span.lib-caret", {dataset: {toggle: String(f.id)}, "aria-hidden": "true"}, kids ? (open ? "▾" : "▸") : "");
        const row = el("button.lib-tree-row", {type: "button", dataset: {folder: String(f.id)}, role: "listitem", "aria-expanded": kids ? String(open) : null},
          caret, icon(open ? "folder-open" : "folder"), el("span.lib-tree-name", f.name), el("span.lib-tree-count", count(f.count_recursive)));
        row.style.paddingLeft = `${6 + depth * 14}px`;
        setTip(row, `${f.path} · ${count(f.count)} here, ${count(f.count_recursive)} with subfolders`);
        if (current.folder === f.id) row.setAttribute("aria-current", "true");
        frag.append(row);
        if (kids && open) walk(f.id, depth + 1);
      }
    };
    walk(0, 0);
    tree.replaceChildren(frag);
    setText(allRow.querySelector(".lib-tree-count"), count(data.total));
    if (current.folder == null && current.collection == null && current.savedId == null) allRow.setAttribute("aria-current", "true"); else allRow.removeAttribute("aria-current");
  }

  tree.addEventListener("click", (e) => {
    const t = e.target.closest("[data-toggle]");
    const row = e.target.closest("[data-folder]");
    if (!row) return;
    const id = Number(row.dataset.folder);
    if (t && t.textContent) {
      if (expanded.has(id)) expanded.delete(id); else expanded.add(id);
      saveExpanded();
      paintTree();
      return;
    }
    onSource({folder: id, collection: null});
  });
  tree.addEventListener("dblclick", (e) => {
    const row = e.target.closest("[data-folder]");
    if (!row) return;
    const id = Number(row.dataset.folder);
    if (expanded.has(id)) expanded.delete(id); else expanded.add(id);
    saveExpanded();
    paintTree();
  });

  function setFolders(d) { data = d; paintTree(); }

  let cols = [];
  function paintCollections() {
    colList.replaceChildren(...cols.map((c) => {
      const row = el("button.lib-tree-row", {type: "button", dataset: {collection: String(c.id)}, role: "listitem"}, icon("collection"), el("span.lib-tree-name", c.name), el("span.lib-tree-count", count(c.count)));
      if (current.collection === c.id) row.setAttribute("aria-current", "true");
      return row;
    }));
    if (!cols.length) colList.append(el("p.muted.lib-none", "No collections"));
  }
  colList.addEventListener("click", (e) => {
    const row = e.target.closest("[data-collection]");
    if (row) onSource({folder: null, collection: Number(row.dataset.collection)});
  });
  colList.addEventListener("contextmenu", (e) => {
    const row = e.target.closest("[data-collection]");
    if (!row) return;
    e.preventDefault();
    onCollectionMenu(cols.find((c) => c.id === Number(row.dataset.collection)), e);
  });
  function setCollections(list) { cols = list; paintCollections(); }

  let filters = [];
  function paintSaved() {
    savedList.replaceChildren(...filters.map((f) => {
      const more = el("span.lib-row-more", {dataset: {menu: String(f.id)}, "aria-label": `Options for ${f.name}`}, icon("more"));
      const row = el("button.lib-tree-row", {type: "button", dataset: {saved: String(f.id)}, role: "listitem"}, icon("filter"), el("span.lib-tree-name", f.name), more);
      setTip(row, f.query || "(no conditions)");
      if (current.savedId === f.id) row.setAttribute("aria-current", "true");
      return row;
    }));
    if (!filters.length) savedList.append(el("p.muted.lib-none", "No saved filters"));
  }
  savedList.addEventListener("click", (e) => {
    const row = e.target.closest("[data-saved]");
    if (!row) return;
    const f = filters.find((x) => x.id === Number(row.dataset.saved));
    if (e.target.closest("[data-menu]")) { onSavedMenu(f, e.target.closest("[data-menu]")); return; }
    onSaved(f);
  });
  savedList.addEventListener("contextmenu", (e) => {
    const row = e.target.closest("[data-saved]");
    if (!row) return;
    e.preventDefault();
    onSavedMenu(filters.find((x) => x.id === Number(row.dataset.saved)), e);
  });
  function setSaved(list) { filters = list; paintSaved(); }

  function setCurrent(c) {
    current = c;
    recursive.checked = c.recursive;
    recursiveLabel.hidden = c.folder == null;
    paintTree();
    paintCollections();
    paintSaved();
  }

  // Reveal the current folder: expand its ancestors.
  function reveal(folderId) {
    let f = data.folders.find((x) => x.id === folderId);
    let changed = false;
    while (f?.parent_id) { if (!expanded.has(f.parent_id)) { expanded.add(f.parent_id); changed = true; } f = data.folders.find((x) => x.id === f.parent_id); }
    if (changed) { saveExpanded(); paintTree(); }
  }

  return {node, setFolders, setCollections, setSaved, setCurrent, reveal};
}

// ---- right panel -----------------------------------------------------------------------------------

const TIER_TEXT = {working: "working", picked: "picked", inbox: "inbox (not stored yet)"};

export function createRightPanel({onAddKeyword, onRemoveKeyword, onKeywordFilter, onFolder}) {
  const meta = el("dl.kv.lib-meta");
  const metaNote = el("p.muted.lib-none", "No photo selected");
  const metaSec = panelSection("Metadata", el("div", metaNote, meta), {id: "lib-meta"});

  const chips = el("div.lib-chips");
  const add = textInput({placeholder: "Add keyword…", label: "Add a keyword to the selected photos"});
  add.classList.add("lib-kw-input");
  add.addEventListener("keydown", (e) => {
    if (e.key === "Enter" && add.value.trim()) { e.preventDefault(); onAddKeyword(add.value.trim()); add.value = ""; }
    if (e.key === "Escape") { e.preventDefault(); e.stopPropagation(); add.blur(); }
  });
  const target = el("p.muted.lib-kw-target");
  const allKw = el("div.lib-kw-list");
  const kwSec = panelSection("Keywords", el("div.lib-kw", chips, add, target, el("p.eyebrow.lib-kw-head", "Keyword list"), allKw), {id: "lib-keywords"});
  const node = el("div.lib-right", metaSec, kwSec);

  chips.addEventListener("click", (e) => {
    const x = e.target.closest("[data-remove]");
    if (x) onRemoveKeyword(Number(x.dataset.remove));
  });
  allKw.addEventListener("click", (e) => {
    const b = e.target.closest("[data-keyword]");
    if (b) onKeywordFilter(Number(b.dataset.keyword));
  });
  meta.addEventListener("click", (e) => {
    const b = e.target.closest("[data-folder]");
    if (b) onFolder(Number(b.dataset.folder));
  });

  function setAsset(d, {targets = 0} = {}) {
    metaNote.hidden = !!d;
    meta.hidden = !d;
    setText(target, targets > 1 ? `Adds to ${count(targets)} selected photos` : "");
    if (!d) { meta.replaceChildren(); chips.replaceChildren(); return; }
    const rows = [
      ["File", d.name],
      ["Folder", d.folder != null ? el("button.lib-link", {type: "button", dataset: {folder: String(d.folder_id)}}, d.folder || "(top level)") : null],
      ["Captured", d.captured_at ? `${d.captured_at.replace("T", " ")}${d.captured_offset ? ` ${d.captured_offset}` : ""}` : "unknown"],
      ["Camera", [d.make, d.model].filter(Boolean).join(" ") || "–"],
      ["Lens", d.lens || "–"],
      ["Exposure", [d.shutter ? shutterText(d.shutter) : null, d.aperture ? `f/${d.aperture}` : null, d.iso ? `ISO ${d.iso}` : null, d.focal ? `${d.focal} mm` : null].filter(Boolean).join("  ") || "–"],
      ["Size", `${d.width && d.height ? `${d.width}×${d.height} · ` : ""}${bytes(d.size)}`],
      ["Kind", `${d.kind}${d.develop && !d.develop.ok ? ` (no develop: ${d.develop.reason})` : ""}${d.damaged ? " · damaged" : ""}`],
      ["Marks", `${d.rating ? "★".repeat(d.rating) : "no stars"} · ${d.flag} · label ${d.label}`],
      ["Tier", `${TIER_TEXT[d.tier] || d.tier}${d.want_tier !== d.tier && d.tier !== "inbox" ? ` → ${d.want_tier}` : ""}`],
      ["Pending", d.pending ? `${d.pending.kind.replace("_", " ")} (${d.pending.state})` : "nothing"],
      ["Local copy", d.local],
      ["Stored", d.stored_path || "–"],
      d.want_path && d.want_path !== d.stored_path ? ["Moves to", d.want_path] : null,
      ["Imported", stamp(d.imported_at)],
      d.edited ? ["Edited", `yes (rev ${d.edit_rev})`] : null,
      d.stack ? ["Stack", `${d.stack.count} files${d.stack.top ? " (top)" : ""}`] : null,
      d.collections?.length ? ["Collections", d.collections.map((c) => c.name).join(", ")] : null,
    ].filter(Boolean);
    meta.replaceChildren(...rows.map(([k, v]) => [el("dt", k), el("dd", v ?? "–")]).flat());
    chips.replaceChildren(...(d.keywords || []).map((k) => el("span.lib-chip", k.name,
      el("button.quiet.lib-chip-x", {type: "button", dataset: {remove: String(k.id)}, "aria-label": `Remove keyword ${k.name}`}, icon("x")))));
    if (!d.keywords?.length) chips.append(el("span.muted.lib-none", "No keywords"));
  }

  function setKeywords(list, activeIds = []) {
    allKw.replaceChildren(...list.map((k) => el("button.lib-kw-item", {type: "button", dataset: {keyword: String(k.id)}, "aria-pressed": String(activeIds.includes(k.id))},
      el("span", k.name), el("span.lib-tree-count", count(k.count)))));
    if (!list.length) allKw.append(el("p.muted.lib-none", "No keywords yet"));
  }

  return {node, setAsset, setKeywords, focusAdd: () => add.focus()};
}
