// modules/library/panels.js - the side panels. Left: the source (all photographs, the folder
// tree with counts, collections) and the saved filters. Right: metadata of the active photo and
// its keywords, plus the keyword list. Data comes in through set*(); user actions go out
// through the callbacks; nothing here talks to the API.
import {el, setText} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {panelSection, iconButton, setTip, textInput} from "../../lib/components.js";
import {count, bytes, stamp} from "../../lib/format.js";
import {shutterText} from "./views.js";
import {createFoldersSection} from "./folders.js";

export function createLeftPanel({
  onSource, onRecursive, onSaved, onSaveCurrent, onSavedMenu, onCollectionMenu,
  onQuickClear, onQuickMenu,
  onCreateFolder = null, onRenameFolder = null, onMoveFolder = null, onFolderMenu = null,
  getDraggedAssets = null, canDropAssets = null, onDropAssets = null,
}) {
  const foldersSec = createFoldersSection({
    onSource,
    onRecursive,
    onCreate: onCreateFolder,
    onRename: onRenameFolder,
    onMove: onMoveFolder,
    onMenu: onFolderMenu,
    getDraggedAssets,
    canDropAssets,
    onDropAssets,
  });
  const folders = foldersSec.node;

  const quickCountNode = el("span.lib-tree-count", "0");
  const quickBtn = el("button.lib-tree-row.lib-quick", {type: "button", dataset: {source: "quick"}}, icon("collection"), el("span.lib-tree-name", "Quick Collection"), quickCountNode);
  setTip(quickBtn, "Temporary Quick Collection for this session · press B to add or remove selected photos");
  quickBtn.addEventListener("click", () => onSource({quick: true}));
  quickBtn.addEventListener("contextmenu", (e) => { e.preventDefault(); onQuickMenu?.(e); });
  const quickClearBtn = iconButton("x", "Clear Quick Collection (photos are not deleted)", () => onQuickClear?.(), {cls: "small quiet lib-quick-clear"});
  quickClearBtn.hidden = true;
  const quickRow = el("div.lib-quick-row", quickBtn, quickClearBtn);

  const colList = el("div.lib-tree", {role: "list", "aria-label": "Collections"});
  const collections = panelSection("Collections", el("div", quickRow, colList), {id: "lib-collections"});

  const savedList = el("div.lib-tree", {role: "list", "aria-label": "Saved filters"});
  const saveBtn = iconButton("plus", "Save the current filter", () => onSaveCurrent(), {cls: "small"});
  const saved = panelSection("Saved filters", savedList, {id: "lib-saved", actions: [saveBtn]});

  const node = el("div.lib-left", folders, collections, saved);
  let current = {folder: null, collection: null, quick: false, recursive: true, savedId: null};

  function setFolders(d) { foldersSec.setFolders(d); }

  let quickCount = 0;
  function paintQuick() {
    setText(quickCountNode, count(quickCount));
    quickBtn.setAttribute("aria-label", `Quick Collection, ${count(quickCount)} ${quickCount === 1 ? "photo" : "photos"}`);
    if (current.quick) quickBtn.setAttribute("aria-current", "true"); else quickBtn.removeAttribute("aria-current");
    quickClearBtn.hidden = quickCount === 0;
  }
  function setQuickCount(n) { quickCount = Math.max(0, Number(n) || 0); paintQuick(); }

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
    foldersSec.setCurrent(c);
    paintQuick();
    paintCollections();
    paintSaved();
  }

  // Reveal the current folder: expand its ancestors.
  function reveal(folderId) { foldersSec.reveal(folderId); }
  function expandFolder(folderId) { foldersSec.expand(folderId); }
  function startFolderRename(folderId) { return foldersSec.startRename(folderId); }
  function clearDropState() { foldersSec.clearDropState(); }

  return {node, setFolders, setCollections, setSaved, setCurrent, setQuickCount, reveal, expandFolder, startFolderRename, clearDropState};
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
      d.copy_of ? ["Virtual copy", `${d.copy_name || "Copy"}${d.copy_master_name ? ` · shares ${d.copy_master_name}` : " · shares original file"}`] : null,
      d.virtual_copies?.length ? ["Virtual copies", String(d.virtual_copies.length)] : null,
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
