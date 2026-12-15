// modules/library/folders.js - Library Folders pure logic, tree section (inline rename on
// re-click of selected label, create folder/subfolder, move folder under another folder or root
// via dialog and drag-and-drop) and API controller. Isolated from the rest of Library panels so
// concurrent work outside Folders has minimal overlap.
import {el, setText} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {panelSection, iconButton, setTip} from "../../lib/components.js";
import {count} from "../../lib/format.js";

const EXPANDED_KEY = "okphotos.library.expanded";
const AUTO_EXPAND_MS = 550;

export const ASSET_DRAG_MIME = "application/x-okphotos-assets";
export const FOLDER_DRAG_MIME = "application/x-okphotos-folder";

// ---- pure helpers (unit-tested under Node without DOM) -----------------------------------------

// Resolves which asset ids are dragged when the user drags `draggedId`: if `draggedId` is part of
// the current selection, every selected photo is dragged (ordered by `indexOf` when provided);
// otherwise only `[draggedId]`.
export function draggedAssetIds(selection, draggedId, indexOf = null) {
  if (!Number.isSafeInteger(draggedId) || draggedId <= 0) return [];
  if (selection?.has?.(draggedId) && selection.ids?.size > 0) {
    const out = [];
    const seen = new Set();
    for (const id of selection.ids) {
      if (Number.isSafeInteger(id) && id > 0 && !seen.has(id)) {
        seen.add(id);
        out.push(id);
      }
    }
    if (typeof indexOf === "function") {
      out.sort((a, b) => {
        const ia = indexOf(a);
        const ib = indexOf(b);
        return (ia < 0 ? Number.MAX_SAFE_INTEGER : ia) - (ib < 0 ? Number.MAX_SAFE_INTEGER : ib);
      });
    }
    return out;
  }
  return [draggedId];
}

// Parses a JSON id array stored under ASSET_DRAG_MIME in a DataTransfer.
export function parseAssetDragData(raw) {
  if (!raw || typeof raw !== "string") return [];
  try {
    const parsed = JSON.parse(raw);
    if (!Array.isArray(parsed)) return [];
    const out = [];
    const seen = new Set();
    for (const v of parsed) {
      const id = Number(v);
      if (Number.isSafeInteger(id) && id > 0 && !seen.has(id)) {
        seen.add(id);
        out.push(id);
      }
    }
    return out;
  } catch {
    return [];
  }
}

// Validates dropping `assetIds` onto `targetFolderId`, returning which ids actually need moving.
// Assets must belong to a folder (targetFolderId == null is refused). If every dragged photo is
// already in `targetFolderId`, returns `{ok: true, noop: true, moveIds: [], error: null}`.
// When `getCopyOf` is provided, virtual copies cannot be moved independently of their master
// (matching MoveAssets); moving a master (directly or via stack expansion) moves its copies too.
export function canMoveAssetsToFolder(folders, assetIds, targetFolderId, {
  getFolderId = null,
  getCopyOf = null,
  getStack = null,
  currentFolderId = null,
  recursive = true,
} = {}) {
  const uniq = [];
  const seen = new Set();
  for (const v of assetIds || []) {
    if (Number.isSafeInteger(v) && v > 0 && !seen.has(v)) {
      seen.add(v);
      uniq.push(v);
    }
  }
  if (!uniq.length) return {ok: false, noop: false, moveIds: [], error: "No photos selected."};
  if (targetFolderId == null) {
    return {ok: false, noop: false, moveIds: [], error: "Photos must be moved into a folder."};
  }
  const target = (folders || []).find((f) => f.id === targetFolderId);
  if (!target) {
    return {ok: false, noop: false, moveIds: [], error: "Destination folder not found."};
  }
  const moveIds = [];
  for (const id of uniq) {
    const fid = typeof getFolderId === "function" ? getFolderId(id) : null;
    if (fid != null) {
      if (fid !== targetFolderId) moveIds.push(id);
    } else if (!(currentFolderId === targetFolderId && !recursive)) {
      moveIds.push(id);
    }
  }
  if (!moveIds.length) {
    return {ok: true, noop: true, moveIds: [], error: null};
  }
  if (typeof getCopyOf === "function") {
    const moveSet = new Set(moveIds);
    const draggedStackIds = new Set();
    let hasUnknownStackExpansion = false;
    if (typeof getStack === "function") {
      for (const id of moveIds) {
        const st = getStack(id);
        if (st && st.id != null && st.count > 1) {
          draggedStackIds.add(st.id);
          hasUnknownStackExpansion = true;
        }
      }
    }
    for (const id of moveIds) {
      const masterId = getCopyOf(id);
      if (!masterId) continue;
      if (moveSet.has(masterId)) continue;
      if (typeof getStack === "function") {
        const masterStack = getStack(masterId);
        if (masterStack && masterStack.id != null && draggedStackIds.has(masterStack.id)) continue;
        // If the master is not cached (e.g., hidden member of a collapsed stack) and a multi-member
        // stack is in the drag set, defer to the server's stack expansion check.
        if (masterStack === undefined && hasUnknownStackExpansion) continue;
      }
      return {ok: false, noop: false, moveIds: [], error: "Virtual copies stay in their original photo's folder."};
    }
  }
  return {ok: true, noop: false, moveIds, error: null};
}

function utf8Length(s) {
  let n = 0;
  for (const ch of s) {
    const c = ch.codePointAt(0);
    n += c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
  }
  return n;
}

// Validates a single library folder name against docs/API.md 4.2 and catalog.checkName:
// 1-255 UTF-8 bytes, no "/", no control chars (C0, DEL, C1), not "." or "..", no leading ".",
// no leading or trailing space.
export function folderNameError(name) {
  if (typeof name !== "string" || !name) return "Enter a folder name.";
  if (utf8Length(name) > 255) return "Folder name must be at most 255 bytes.";
  if (name.includes("/")) return "Folder name must not contain '/'.";
  if (name === "." || name === "..") return "Folder name cannot be '.' or '..'.";
  if (name.startsWith(".")) return "Folder name cannot start with '.'.";
  if (name.startsWith(" ") || name.endsWith(" ")) return "Folder name cannot start or end with a space.";
  if (/[\u0000-\u001f\u007f-\u009f]/.test(name)) return "Folder name cannot contain control characters.";
  return null;
}

// Returns the colliding sibling folder (case-insensitive) under parentId (null = root), or null.
export function siblingCollision(folders, parentId, name, excludeId = null) {
  const parent = parentId ?? null;
  const needle = String(name ?? "").toLowerCase();
  if (!needle) return null;
  for (const f of folders || []) {
    if ((f.parent_id ?? null) === parent && f.id !== excludeId && String(f.name || "").toLowerCase() === needle) {
      return f;
    }
  }
  return null;
}

// Returns a Set containing folderId and every descendant folder id.
export function folderDescendantIds(folders, folderId) {
  const out = new Set();
  if (folderId == null) return out;
  out.add(folderId);
  const byParent = new Map();
  for (const f of folders || []) {
    const p = f.parent_id ?? null;
    if (!byParent.has(p)) byParent.set(p, []);
    byParent.get(p).push(f.id);
  }
  const queue = [folderId];
  while (queue.length) {
    const cur = queue.shift();
    for (const childId of byParent.get(cur) || []) {
      if (!out.has(childId)) {
        out.add(childId);
        queue.push(childId);
      }
    }
  }
  return out;
}

// Returns ancestor ids of folderId (nearest parent first), guarded against cycles.
export function ancestorIds(folders, folderId) {
  const byId = new Map((folders || []).map((f) => [f.id, f]));
  const out = [];
  const seen = new Set([folderId]);
  let cur = byId.get(folderId);
  while (cur?.parent_id != null && !seen.has(cur.parent_id)) {
    seen.add(cur.parent_id);
    out.push(cur.parent_id);
    cur = byId.get(cur.parent_id);
  }
  return out;
}

// Validates moving folderId under targetParentId (null = top level / root).
export function canMoveFolderTo(folders, folderId, targetParentId) {
  const list = folders || [];
  const folder = list.find((f) => f.id === folderId);
  if (!folder) return {ok: false, noop: false, error: "Folder not found."};
  const target = targetParentId ?? null;
  let parent = null;
  if (target !== null) {
    parent = list.find((f) => f.id === target);
    if (!parent) return {ok: false, noop: false, error: "Destination folder not found."};
    if (folderDescendantIds(list, folderId).has(target)) {
      return {ok: false, noop: false, error: "A folder cannot be moved into itself or one of its subfolders."};
    }
  }
  if ((folder.parent_id ?? null) === target) {
    return {ok: true, noop: true, error: null};
  }
  const clash = siblingCollision(list, target, folder.name, folderId);
  if (clash) {
    const where = parent ? `“${parent.path}”` : "the top level";
    return {ok: false, noop: false, error: `A folder named “${clash.name}” already exists in ${where}.`};
  }
  return {ok: true, noop: false, error: null};
}

// Lists move destinations (root + every non-descendant folder), flagging current parent and
// sibling name collisions.
export function validMoveTargets(folders, folderId) {
  const list = folders || [];
  const folder = list.find((f) => f.id === folderId);
  if (!folder) return [];
  const desc = folderDescendantIds(list, folderId);
  const currentParent = folder.parent_id ?? null;
  const out = [{
    id: null,
    path: "",
    label: "Top level (root)",
    depth: 0,
    current: currentParent === null,
    collision: currentParent !== null && !!siblingCollision(list, null, folder.name, folderId),
  }];
  for (const f of list) {
    if (desc.has(f.id)) continue;
    const isCurrent = currentParent === f.id;
    out.push({
      id: f.id,
      path: f.path,
      label: f.path,
      depth: f.path.split("/").length,
      current: isCurrent,
      collision: !isCurrent && !!siblingCollision(list, f.id, folder.name, folderId),
    });
  }
  return out;
}

export function previewFolderPath(folders, parentId, name) {
  if (!name) return "";
  if (parentId == null) return name;
  const parent = (folders || []).find((f) => f.id === parentId);
  return parent ? `${parent.path}/${name}` : name;
}

// ---- Folders panel section ---------------------------------------------------------------------

export function createFoldersSection({
  onSource,
  onRecursive,
  onCreate = null,
  onRename = null,
  onMove = null,
  onMenu = null,
  getDraggedAssets = null,
  canDropAssets = null,
  onDropAssets = null,
}) {
  let expanded = new Set();
  try { expanded = new Set(JSON.parse(localStorage.getItem(EXPANDED_KEY) || "[]")); } catch { /* none */ }
  const saveExpanded = () => {
    try { localStorage.setItem(EXPANDED_KEY, JSON.stringify([...expanded])); } catch { /* private */ }
  };

  const allRow = el("button.lib-tree-row.lib-all", {type: "button", dataset: {source: "all"}},
    icon("library"), el("span.lib-tree-name", "All photographs"), el("span.lib-tree-count"));
  allRow.addEventListener("click", () => {
    clearError();
    onSource({folder: null, collection: null});
  });

  const rootDrop = el("div.lib-folder-root-drop", {hidden: true, dataset: {dropRoot: "true"}},
    icon("arrow-up"), el("span", "Drop here to move to top level"));

  const errorText = el("span.lib-folder-error-text");
  const errorClose = el("button.icon-button.quiet.lib-folder-error-x", {type: "button", "aria-label": "Dismiss folder error"}, icon("x"));
  const errorBar = el("div.lib-folder-error", {role: "alert", hidden: true}, errorText, errorClose);
  errorClose.addEventListener("pointerdown", (e) => e.preventDefault());
  errorClose.addEventListener("click", () => clearError());

  const tree = el("div.lib-tree.lib-folder-tree", {role: "list", "aria-label": "Folders"});
  const recursive = el("input", {type: "checkbox"});
  recursive.addEventListener("change", () => onRecursive(recursive.checked));
  const recursiveLabel = el("label.check.lib-recursive", recursive, el("span", "Include subfolders"));

  const newBtn = iconButton("folder-plus", "New folder…", () => {
    clearError();
    onCreate?.(current.folder ?? null);
  }, {cls: "small"});
  newBtn.dataset.folderAction = "create";

  const moveBtn = iconButton("swap", "Move selected folder…", () => {
    if (current.folder == null) return;
    clearError();
    onMove?.(current.folder);
  }, {cls: "small", disabled: true});
  moveBtn.dataset.folderAction = "move";

  const actions = [];
  if (onCreate) actions.push(newBtn);
  if (onMove) actions.push(moveBtn);

  const section = panelSection("Folders", el("div.lib-folders-body", allRow, rootDrop, errorBar, tree, recursiveLabel), {
    id: "lib-folders",
    actions: actions.length ? actions : null,
  });

  let data = {folders: [], total: 0};
  let current = {folder: null, collection: null, quick: false, recursive: true, savedId: null};
  let editingId = null;
  let editingSaving = false;
  let editingInput = null;
  let dragId = null;
  let expandTimer = 0;
  let expandTargetId = null;

  function showError(message) {
    setText(errorText, message || "");
    errorBar.hidden = !message;
  }
  function clearError() {
    showError("");
  }

  function updateActionButtons() {
    const hasSelected = current.folder != null && data.folders.some((f) => f.id === current.folder);
    moveBtn.disabled = !hasSelected;
  }

  function focusRow(folderId) {
    const row = tree.querySelector(`.lib-folder-row[data-folder="${folderId}"]`);
    row?.focus({preventScroll: true});
  }

  function paintTree() {
    updateActionButtons();
    const byParent = new Map();
    for (const f of data.folders) {
      const k = f.parent_id ?? 0;
      if (!byParent.has(k)) byParent.set(k, []);
      byParent.get(k).push(f);
    }
    const frag = document.createDocumentFragment();
    let mountedInput = null;

    const walk = (parent, depth) => {
      for (const f of byParent.get(parent) || []) {
        const kids = byParent.has(f.id);
        const open = expanded.has(f.id);
        const isEditing = editingId === f.id;
        const caret = el("span.lib-caret", {dataset: {toggle: String(f.id)}, "aria-hidden": "true"}, kids ? (open ? "▾" : "▸") : "");
        const row = el("div.lib-tree-row.lib-folder-row", {
          role: "listitem",
          tabindex: isEditing ? "-1" : "0",
          draggable: !isEditing && !!onMove ? "true" : "false",
          dataset: {folder: String(f.id), path: f.path, nativeKeys: "enter space"},
          "aria-expanded": kids ? String(open) : null,
        });
        row.style.paddingLeft = `${6 + depth * 14}px`;
        if (current.folder === f.id && current.collection == null && !current.quick) row.setAttribute("aria-current", "true");
        if (isEditing) row.classList.add("is-editing");
        setTip(row, `${f.path} · ${count(f.count)} here, ${count(f.count_recursive)} with subfolders`);

        row.append(caret, icon(open ? "folder-open" : "folder"));

        if (isEditing) {
          const input = el("input.lib-folder-edit", {
            type: "text",
            autocomplete: "off",
            spellcheck: "false",
            "aria-label": `Rename folder ${f.name}`,
          });
          input.value = f.name;
          attachRenameHandlers(input, f.id);
          row.append(input);
          mountedInput = input;
        } else {
          row.append(el("span.lib-tree-name", f.name));
        }

        row.append(el("span.lib-tree-count", count(f.count_recursive)));

        if (!isEditing && onMenu) {
          const more = el("button.lib-row-more.lib-folder-more", {
            type: "button",
            dataset: {folderMenu: String(f.id)},
            "aria-label": `Folder options for ${f.name}`,
          }, icon("more"));
          row.append(more);
        }

        frag.append(row);
        if (kids && open) walk(f.id, depth + 1);
      }
    };

    walk(0, 0);
    if (!data.folders.length) frag.append(el("p.muted.lib-none", "No folders yet"));
    tree.replaceChildren(frag);
    editingInput = mountedInput;

    setText(allRow.querySelector(".lib-tree-count"), count(data.total));
    if (current.folder == null && current.collection == null && !current.quick && current.savedId == null) {
      allRow.setAttribute("aria-current", "true");
    } else {
      allRow.removeAttribute("aria-current");
    }
  }

  function attachRenameHandlers(input, folderId) {
    let closed = false;
    const cancel = ({focus = true} = {}) => {
      if (closed || editingSaving) return;
      closed = true;
      editingId = null;
      editingInput = null;
      clearError();
      paintTree();
      if (focus) focusRow(folderId);
    };

    const commit = async ({fromBlur = false} = {}) => {
      if (closed || editingSaving || editingId !== folderId) return;
      const folder = data.folders.find((x) => x.id === folderId);
      if (!folder) { cancel({focus: false}); return; }
      const nextName = input.value;
      if (nextName === folder.name) {
        cancel({focus: !fromBlur});
        return;
      }
      const nameErr = folderNameError(nextName);
      if (nameErr) {
        showError(nameErr);
        if (!fromBlur) {
          input.setAttribute("aria-invalid", "true");
          input.focus();
          return;
        }
        closed = true;
        editingId = null;
        editingInput = null;
        paintTree();
        return;
      }
      const clash = siblingCollision(data.folders, folder.parent_id ?? null, nextName, folder.id);
      if (clash) {
        showError(`A folder named “${clash.name}” already exists here.`);
        if (!fromBlur) {
          input.setAttribute("aria-invalid", "true");
          input.focus();
          return;
        }
        closed = true;
        editingId = null;
        editingInput = null;
        paintTree();
        return;
      }

      editingSaving = true;
      input.disabled = true;
      try {
        await onRename?.(folder, nextName);
        closed = true;
        editingId = null;
        editingSaving = false;
        editingInput = null;
        clearError();
        paintTree();
        if (!fromBlur) focusRow(folderId);
      } catch (err) {
        editingSaving = false;
        showError(err?.message || "Could not rename folder.");
        if (!fromBlur && input.isConnected) {
          input.disabled = false;
          input.setAttribute("aria-invalid", "true");
          input.focus();
          input.select();
        } else {
          closed = true;
          editingId = null;
          editingInput = null;
          paintTree();
        }
      }
    };

    input.addEventListener("input", () => {
      input.removeAttribute("aria-invalid");
      if (!errorBar.hidden) clearError();
    });
    input.addEventListener("keydown", (e) => {
      if (e.isComposing) return;
      if (e.key === "Escape") {
        e.preventDefault();
        e.stopPropagation();
        cancel({focus: true});
      } else if (e.key === "Enter") {
        e.preventDefault();
        e.stopPropagation();
        commit({fromBlur: false});
      }
    });
    input.addEventListener("blur", () => {
      commit({fromBlur: true});
    });
  }

  function startRename(folderId) {
    if (!onRename) return false;
    const f = data.folders.find((x) => x.id === folderId);
    if (!f) return false;
    reveal(folderId);
    clearError();
    editingId = folderId;
    editingSaving = false;
    paintTree();
    if (editingInput) {
      editingInput.focus();
      editingInput.select();
    }
    return true;
  }

  // ---- pointer & keyboard events on the tree ---------------------------------------------------

  tree.addEventListener("click", (e) => {
    if (e.target.closest(".lib-folder-edit")) return;
    const menuBtn = e.target.closest("[data-folder-menu]");
    if (menuBtn) {
      e.stopPropagation();
      const f = data.folders.find((x) => x.id === Number(menuBtn.dataset.folderMenu));
      if (f) onMenu?.(f, menuBtn);
      return;
    }
    const toggle = e.target.closest("[data-toggle]");
    const row = e.target.closest("[data-folder]");
    if (!row) return;
    const id = Number(row.dataset.folder);
    if (toggle && toggle.textContent) {
      if (expanded.has(id)) expanded.delete(id); else expanded.add(id);
      saveExpanded();
      paintTree();
      return;
    }
    const onLabel = !!e.target.closest(".lib-tree-name");
    const alreadySelected = current.folder === id && current.collection == null && !current.quick;
    if (alreadySelected && onLabel && onRename && editingId == null && e.detail <= 1 && !e.metaKey && !e.ctrlKey && !e.shiftKey && !e.altKey) {
      startRename(id);
      return;
    }
    clearError();
    onSource({folder: id, collection: null});
  });

  tree.addEventListener("dblclick", (e) => {
    if (editingId != null || e.target.closest(".lib-folder-edit, [data-folder-menu]")) return;
    const row = e.target.closest("[data-folder]");
    if (!row) return;
    const id = Number(row.dataset.folder);
    if (expanded.has(id)) expanded.delete(id); else expanded.add(id);
    saveExpanded();
    paintTree();
  });

  tree.addEventListener("keydown", (e) => {
    if (e.target.closest(".lib-folder-edit, [data-folder-menu]")) return;
    const row = e.target.closest(".lib-folder-row");
    if (!row) return;
    const id = Number(row.dataset.folder);
    if (e.key === "Enter" || e.key === " ") {
      e.preventDefault();
      clearError();
      onSource({folder: id, collection: null});
    } else if (e.key === "ArrowRight" && row.getAttribute("aria-expanded") === "false") {
      e.preventDefault();
      expanded.add(id);
      saveExpanded();
      paintTree();
      focusRow(id);
    } else if (e.key === "ArrowLeft" && row.getAttribute("aria-expanded") === "true") {
      e.preventDefault();
      expanded.delete(id);
      saveExpanded();
      paintTree();
      focusRow(id);
    }
  });

  tree.addEventListener("contextmenu", (e) => {
    if (!onMenu || e.target.closest(".lib-folder-edit")) return;
    const row = e.target.closest("[data-folder]");
    if (!row) return;
    const f = data.folders.find((x) => x.id === Number(row.dataset.folder));
    if (!f) return;
    e.preventDefault();
    onMenu(f, e);
  });

  // ---- drag-and-drop move (folders and photos) -------------------------------------------------

  function cancelAutoExpand() {
    clearTimeout(expandTimer);
    expandTimer = 0;
    expandTargetId = null;
  }

  function scheduleAutoExpand(row, folderId) {
    if (row.getAttribute("aria-expanded") !== "false") {
      cancelAutoExpand();
      return;
    }
    if (expandTargetId === folderId && expandTimer) return;
    cancelAutoExpand();
    expandTargetId = folderId;
    expandTimer = setTimeout(() => {
      expandTimer = 0;
      const target = expandTargetId;
      expandTargetId = null;
      if (target != null && !expanded.has(target)) {
        expanded.add(target);
        saveExpanded();
        if (editingId == null) paintTree();
      }
    }, AUTO_EXPAND_MS);
  }

  function clearDropHighlights() {
    for (const n of section.querySelectorAll(".lib-folder-drop-ok, .lib-folder-drop-bad")) {
      n.classList.remove("lib-folder-drop-ok", "lib-folder-drop-bad");
    }
  }
  function clearDropState() {
    cancelAutoExpand();
    clearDropHighlights();
  }
  function endDrag() {
    dragId = null;
    rootDrop.hidden = true;
    clearDropState();
    for (const n of tree.querySelectorAll(".is-dragging")) n.classList.remove("is-dragging");
  }

  function hasAssetDragType(e) {
    const types = e?.dataTransfer?.types;
    if (!types) return false;
    return typeof types.includes === "function" ? types.includes(ASSET_DRAG_MIME) : Array.from(types).includes(ASSET_DRAG_MIME);
  }

  function draggedAssetList(e) {
    const live = getDraggedAssets?.();
    if (Array.isArray(live) && live.length) return live;
    if (e?.dataTransfer) {
      const parsed = parseAssetDragData(e.dataTransfer.getData(ASSET_DRAG_MIME));
      if (parsed.length) return parsed;
    }
    return [];
  }

  function isAssetDrag(e) {
    if (dragId != null || !onDropAssets) return false;
    const live = getDraggedAssets?.();
    return (Array.isArray(live) && live.length > 0) || hasAssetDragType(e);
  }

  async function handleDrop(targetParentId) {
    const id = dragId;
    endDrag();
    if (id == null || !onMove) return;
    const check = canMoveFolderTo(data.folders, id, targetParentId);
    if (!check.ok) {
      showError(check.error);
      return;
    }
    if (check.noop) return;
    clearError();
    try {
      await onMove(id, targetParentId);
    } catch (err) {
      showError(err?.message || "Could not move folder.");
    }
  }

  async function handleAssetDrop(ids, targetFolderId) {
    clearDropState();
    if (!ids.length || !onDropAssets) return;
    const check = canDropAssets
      ? canDropAssets(ids, targetFolderId)
      : canMoveAssetsToFolder(data.folders, ids, targetFolderId);
    if (!check.ok) {
      showError(check.error);
      return;
    }
    if (check.noop) return;
    clearError();
    try {
      await onDropAssets(check.moveIds, targetFolderId);
    } catch (err) {
      showError(err?.message || "Could not move photos.");
    }
  }

  tree.addEventListener("dragstart", (e) => {
    if (!onMove || editingId != null || e.target.closest(".lib-folder-edit")) {
      e.preventDefault();
      return;
    }
    const row = e.target.closest(".lib-folder-row[data-folder]");
    if (!row) return;
    const id = Number(row.dataset.folder);
    const f = data.folders.find((x) => x.id === id);
    if (!f) return;
    dragId = id;
    row.classList.add("is-dragging");
    if (e.dataTransfer) {
      e.dataTransfer.effectAllowed = "move";
      e.dataTransfer.setData(FOLDER_DRAG_MIME, String(id));
      e.dataTransfer.setData("text/plain", String(id));
    }
    if (f.parent_id != null) rootDrop.hidden = false;
  });

  tree.addEventListener("dragend", () => endDrag());

  tree.addEventListener("dragover", (e) => {
    const row = e.target.closest(".lib-folder-row[data-folder]");
    if (dragId != null) {
      if (!row) { clearDropState(); return; }
      const targetId = Number(row.dataset.folder);
      scheduleAutoExpand(row, targetId);
      const check = canMoveFolderTo(data.folders, dragId, targetId);
      clearDropHighlights();
      e.preventDefault();
      if (check.ok && !check.noop) {
        if (e.dataTransfer) e.dataTransfer.dropEffect = "move";
        row.classList.add("lib-folder-drop-ok");
      } else if (!check.ok) {
        if (e.dataTransfer) e.dataTransfer.dropEffect = "none";
        row.classList.add("lib-folder-drop-bad");
      }
      return;
    }
    if (!isAssetDrag(e)) return;
    if (!row) { clearDropState(); return; }
    const targetId = Number(row.dataset.folder);
    scheduleAutoExpand(row, targetId);
    const ids = draggedAssetList(e);
    clearDropHighlights();
    if (!ids.length) {
      e.preventDefault();
      if (e.dataTransfer) e.dataTransfer.dropEffect = "move";
      row.classList.add("lib-folder-drop-ok");
      return;
    }
    const check = canDropAssets
      ? canDropAssets(ids, targetId)
      : canMoveAssetsToFolder(data.folders, ids, targetId);
    if (check.ok && !check.noop) {
      e.preventDefault();
      if (e.dataTransfer) e.dataTransfer.dropEffect = "move";
      row.classList.add("lib-folder-drop-ok");
    } else if (!check.ok) {
      e.preventDefault();
      if (e.dataTransfer) e.dataTransfer.dropEffect = "none";
      row.classList.add("lib-folder-drop-bad");
    } else if (e.dataTransfer) {
      e.dataTransfer.dropEffect = "none";
    }
  });

  tree.addEventListener("dragleave", (e) => {
    const row = e.target.closest(".lib-folder-row[data-folder]");
    if (row && !row.contains(e.relatedTarget)) {
      row.classList.remove("lib-folder-drop-ok", "lib-folder-drop-bad");
      if (expandTargetId === Number(row.dataset.folder)) cancelAutoExpand();
    }
  });

  tree.addEventListener("drop", (e) => {
    const row = e.target.closest(".lib-folder-row[data-folder]");
    if (dragId != null) {
      if (!row) return;
      e.preventDefault();
      handleDrop(Number(row.dataset.folder));
      return;
    }
    if (!isAssetDrag(e)) return;
    if (!row) { clearDropState(); return; }
    const ids = draggedAssetList(e);
    if (!ids.length) { clearDropState(); return; }
    e.preventDefault();
    handleAssetDrop(ids, Number(row.dataset.folder));
  });

  for (const rootZone of [allRow, rootDrop]) {
    rootZone.addEventListener("dragover", (e) => {
      if (dragId == null) return;
      const check = canMoveFolderTo(data.folders, dragId, null);
      clearDropHighlights();
      e.preventDefault();
      if (check.ok && !check.noop) {
        if (e.dataTransfer) e.dataTransfer.dropEffect = "move";
        rootZone.classList.add("lib-folder-drop-ok");
      } else if (!check.ok) {
        if (e.dataTransfer) e.dataTransfer.dropEffect = "none";
        rootZone.classList.add("lib-folder-drop-bad");
      }
    });
    rootZone.addEventListener("dragleave", (e) => {
      if (!rootZone.contains(e.relatedTarget)) {
        rootZone.classList.remove("lib-folder-drop-ok", "lib-folder-drop-bad");
      }
    });
    rootZone.addEventListener("drop", (e) => {
      if (dragId == null) return;
      e.preventDefault();
      handleDrop(null);
    });
  }

  // ---- public methods --------------------------------------------------------------------------

  function expand(folderId) {
    if (folderId == null || expanded.has(folderId)) return;
    expanded.add(folderId);
    saveExpanded();
    if (editingId == null) paintTree();
  }

  function reveal(folderId) {
    let changed = false;
    for (const anc of ancestorIds(data.folders, folderId)) {
      if (!expanded.has(anc)) {
        expanded.add(anc);
        changed = true;
      }
    }
    if (changed) {
      saveExpanded();
      if (editingId == null) paintTree();
    }
  }

  function setFolders(d) {
    data = {folders: d?.folders || [], total: d?.total ?? 0};
    if (editingId != null) {
      if (!data.folders.some((f) => f.id === editingId)) {
        editingId = null;
        editingInput = null;
      } else if (editingInput && editingInput.isConnected && document.activeElement === editingInput) {
        updateActionButtons();
        setText(allRow.querySelector(".lib-tree-count"), count(data.total));
        return;
      }
    }
    paintTree();
  }

  function setCurrent(c) {
    current = c;
    recursive.checked = c.recursive;
    recursiveLabel.hidden = c.folder == null;
    if (editingId != null && editingInput && editingInput.isConnected && document.activeElement === editingInput) {
      updateActionButtons();
      return;
    }
    paintTree();
  }

  return {
    node: section,
    setFolders,
    setCurrent,
    reveal,
    expand,
    startRename,
    showError,
    clearError,
    clearDropState,
  };
}

// ---- Dialogs -----------------------------------------------------------------------------------

export function openCreateFolderDialog({ui, folders, defaultParentId = null, onSubmit}) {
  const list = folders || [];
  const parentSel = el("select.lib-folder-parent", {"aria-label": "Parent folder"});
  parentSel.append(el("option", {value: ""}, "Top level (root)"));
  for (const f of list) {
    parentSel.append(el("option", {value: String(f.id)}, f.path));
  }
  const hasDefault = defaultParentId != null && list.some((f) => f.id === defaultParentId);
  parentSel.value = hasDefault ? String(defaultParentId) : "";

  const nameInput = el("input.lib-folder-name", {
    type: "text",
    placeholder: "2026-12 Kyoto",
    autocomplete: "off",
    spellcheck: "false",
  });
  const preview = el("p.lib-folder-preview.muted");

  const getParentId = () => (parentSel.value ? Number(parentSel.value) : null);
  const paintPreview = () => {
    const p = previewFolderPath(list, getParentId(), nameInput.value);
    if (!p) {
      preview.replaceChildren("Enter a name for the new folder.");
    } else {
      preview.replaceChildren("Creates ", el("code", p));
    }
  };
  parentSel.addEventListener("change", paintPreview);
  nameInput.addEventListener("input", paintPreview);
  paintPreview();

  const body = el("div.lib-folder-dialog",
    el("label.dialog-field", el("span.field-label", "Location"), parentSel),
    el("label.dialog-field", el("span.field-label", "Folder name"), nameInput),
    preview);

  let dialog;
  const run = async () => {
    const parentId = getParentId();
    const name = nameInput.value;
    const err = folderNameError(name);
    if (err) throw new Error(err);
    const clash = siblingCollision(list, parentId, name);
    if (clash) throw new Error(`A folder named “${clash.name}” already exists here.`);
    return onSubmit({parentId, name});
  };

  dialog = ui.dialog({
    title: "New folder",
    body,
    size: "sm",
    dismissValue: null,
    initialFocus: nameInput,
    cls: "lib-folder-create-dialog",
    actions: [
      {label: "Cancel", value: null},
      {label: "Create", kind: "primary", run},
    ],
  });
  nameInput.addEventListener("keydown", (e) => {
    if (e.key === "Enter" && !e.isComposing) {
      e.preventDefault();
      dialog.run("Create");
    }
  });
  return dialog.result;
}

export function openMoveFolderDialog({ui, folders, folderId, onSubmit}) {
  const list = folders || [];
  const folder = list.find((f) => f.id === folderId);
  if (!folder) return Promise.resolve(null);
  const targets = validMoveTargets(list, folderId);

  const targetSel = el("select.lib-folder-target", {"aria-label": "Move into"});
  for (const t of targets) {
    const suffix = t.current ? " (current)" : t.collision ? " (name already exists)" : "";
    targetSel.append(el("option", {value: t.id == null ? "" : String(t.id)}, `${t.label}${suffix}`));
  }
  targetSel.value = folder.parent_id == null ? "" : String(folder.parent_id);

  const preview = el("p.lib-folder-preview.muted");
  const getTargetId = () => (targetSel.value ? Number(targetSel.value) : null);
  const paintPreview = () => {
    const targetId = getTargetId();
    const check = canMoveFolderTo(list, folderId, targetId);
    if (!check.ok) {
      preview.className = "lib-folder-preview error";
      preview.textContent = check.error;
    } else if (check.noop) {
      preview.className = "lib-folder-preview muted";
      preview.replaceChildren("Already at ", el("code", folder.path));
    } else {
      preview.className = "lib-folder-preview muted";
      preview.replaceChildren("New path: ", el("code", previewFolderPath(list, targetId, folder.name)));
    }
  };
  targetSel.addEventListener("change", paintPreview);
  paintPreview();

  const body = el("div.lib-folder-dialog",
    el("p.lib-folder-moving", "Folder: ", el("code", folder.path)),
    el("label.dialog-field", el("span.field-label", "Move into"), targetSel),
    preview,
    folder.count_recursive > 0
      ? el("p.muted.lib-folder-note", `${count(folder.count_recursive)} photos keep their catalog data; stored files move on the roots when storage sync runs.`)
      : null);

  const run = async () => {
    const targetId = getTargetId();
    const check = canMoveFolderTo(list, folderId, targetId);
    if (!check.ok) throw new Error(check.error);
    if (check.noop) return null;
    return onSubmit({id: folderId, parentId: targetId});
  };

  return ui.dialog({
    title: "Move folder",
    body,
    size: "sm",
    dismissValue: null,
    initialFocus: targetSel,
    cls: "lib-folder-move-dialog",
    actions: [
      {label: "Cancel", value: null},
      {label: "Move", kind: "primary", run},
    ],
  }).result;
}

// ---- API controller wired by library.js --------------------------------------------------------

export function createFolderController({api, ui, getFolders, getLeft, onMutated}) {
  async function create(defaultParentId = null) {
    const created = await openCreateFolderDialog({
      ui,
      folders: getFolders(),
      defaultParentId,
      onSubmit: async ({parentId, name}) => {
        const r = await api.post("/api/folders", {op: "create", parent_id: parentId, name}, {quiet: true});
        return r.folder;
      },
    });
    if (!created) return null;
    if (created.parent_id != null) getLeft().expandFolder(created.parent_id);
    await onMutated({op: "create", folder: created, affected: 0});
    getLeft().reveal(created.id);
    ui.toast({kind: "success", id: "lib-folder", title: `Created folder “${created.path}”`, timeout: 2200});
    return created;
  }

  async function rename(folder, name) {
    const r = await api.post("/api/folders", {op: "rename", id: folder.id, name}, {quiet: true});
    await onMutated({op: "rename", folder: r.folder, affected: r.affected_assets || 0});
    getLeft().reveal(r.folder.id);
    return r.folder;
  }

  async function moveDirect(folderId, parentId) {
    const check = canMoveFolderTo(getFolders(), folderId, parentId);
    if (!check.ok) throw new Error(check.error);
    if (check.noop) return null;
    const r = await api.post("/api/folders", {op: "move", id: folderId, parent_id: parentId}, {quiet: true});
    if (parentId != null) getLeft().expandFolder(parentId);
    await onMutated({op: "move", folder: r.folder, affected: r.affected_assets || 0});
    getLeft().reveal(r.folder.id);
    ui.toast({kind: "success", id: "lib-folder", title: `Moved to “${r.folder.path}”`, timeout: 2200});
    return r.folder;
  }

  async function move(folderId, targetParentId) {
    if (targetParentId !== undefined) return moveDirect(folderId, targetParentId);
    const moved = await openMoveFolderDialog({
      ui,
      folders: getFolders(),
      folderId,
      onSubmit: async ({id, parentId}) => {
        const r = await api.post("/api/folders", {op: "move", id, parent_id: parentId}, {quiet: true});
        return r;
      },
    });
    if (!moved) return null;
    if (moved.folder.parent_id != null) getLeft().expandFolder(moved.folder.parent_id);
    await onMutated({op: "move", folder: moved.folder, affected: moved.affected_assets || 0});
    getLeft().reveal(moved.folder.id);
    ui.toast({kind: "success", id: "lib-folder", title: `Moved to “${moved.folder.path}”`, timeout: 2200});
    return moved.folder;
  }

  function menu(folder, at) {
    ui.contextMenu(at, [
      {label: "New subfolder…", glyph: "folder-plus", run: () => { create(folder.id); }},
      {label: "Rename", glyph: "edit", run: () => { getLeft().startFolderRename(folder.id); }},
      {label: "Move to…", glyph: "swap", run: () => { move(folder.id); }},
    ], {label: `Folder ${folder.name}`});
  }

  return {create, rename, move, menu};
}
