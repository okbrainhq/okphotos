// modules/settings/picker.js - reusable local folder picker modal over GET /api/fs/list.
// Works with or without a library (API.md 1.5), never writes anything, and lets the user
// browse folders, jump via typed path or breadcrumbs, and select the current directory.
import {el, render} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {button, textInput} from "../../lib/components.js";
import {errorText} from "../storage/shared.js";

function crumbsOf(p) {
  if (!p || p === "/") return [{name: "/", path: "/"}];
  const parts = p.split("/").filter(Boolean);
  const out = [{name: "/", path: "/"}];
  let cur = "";
  for (const part of parts) {
    cur += `/${part}`;
    out.push({name: part, path: cur});
  }
  return out;
}

function cleanLocal(raw) {
  const s = String(raw || "").trim();
  if (!s.startsWith("/")) return "";
  if (s.length > 1 && s.endsWith("/")) return s.replace(/\/+$/, "") || "/";
  return s;
}

export async function openFolderPicker(ctx, {title = "Choose folder", initialPath = "", note = null} = {}) {
  let currentPath = "";
  let homePath = "";
  let reqSeq = 0;

  const pathIn = textInput({placeholder: "/path/to/folder", label: "Folder path"});
  pathIn.classList.add("st-picker-input");
  const goBtn = button("Open", () => load(pathIn.value, {fromField: true}), {kind: "small"});
  const homeBtn = button("Home", () => load(homePath || ""), {kind: "small", glyph: "home"});
  const upBtn = button("Up", () => { if (parentPath) load(parentPath); }, {kind: "small", glyph: "arrow-up"});
  const crumbs = el("nav.st-picker-crumbs", {"aria-label": "Current folder path"});
  const errLine = el("p.st-picker-error.error", {role: "alert", hidden: true});
  const list = el("div.st-picker-list", {role: "listbox", "aria-label": "Subfolders"});
  const chosenLine = el("div.st-picker-chosen", el("span.muted", "Selected: "), el("code.st-picker-current", "Loading…"));
  const body = el("div.st-picker",
    note ? el("p.muted.st-picker-note", note) : null,
    el("div.st-picker-bar", pathIn, goBtn, upBtn, homeBtn),
    crumbs,
    errLine,
    list,
    chosenLine);

  let parentPath = null;
  let dlg = null;

  function setErr(text) {
    errLine.textContent = text || "";
    errLine.hidden = !text;
  }

  function updateConfirm() {
    if (!dlg) return;
    const btn = dlg.buttons[1];
    if (!btn) return;
    const ok = !!currentPath;
    btn.disabled = !ok;
    btn.dataset.disabled = ok ? "0" : "1";
  }

  async function load(rawPath, {fromField = false, fallbackHome = false} = {}) {
    const seq = ++reqSeq;
    setErr("");
    list.setAttribute("aria-busy", "true");
    const cleaned = cleanLocal(rawPath);
    if (fromField && !cleaned) {
      list.removeAttribute("aria-busy");
      setErr("Enter an absolute local path starting with /.");
      return;
    }
    const qs = cleaned ? ctx.api.query({path: cleaned}) : "";
    try {
      const r = await ctx.api.get(`/api/fs/list${qs}`, {quiet: true, signal: ctx.signal});
      if (seq !== reqSeq) return;
      currentPath = r.path;
      if (!homePath && !cleaned) homePath = r.path;
      parentPath = r.parent || null;
      upBtn.disabled = !parentPath;
      pathIn.value = r.path;
      chosenLine.querySelector(".st-picker-current").textContent = r.path;
      render(crumbs, crumbsOf(r.path).flatMap((c, i, all) => {
        const b = el("button.st-picker-crumb", {type: "button", "aria-current": i === all.length - 1 ? "location" : null}, c.name);
        b.addEventListener("click", () => load(c.path));
        return i > 1 ? [el("span.muted", "/"), b] : [b];
      }));
      const dirs = (r.entries || []).filter((e) => e.dir);
      if (!dirs.length) {
        render(list, el("p.muted.st-picker-empty", "No subfolders here. You can select this folder."));
      } else {
        render(list, dirs.map((e) => {
          const b = el("button.st-picker-row", {
            type: "button",
            role: "option",
            disabled: !e.readable,
            dataset: {path: e.path},
          }, icon("folder"), el("span.st-picker-name", e.name), e.readable ? null : el("span.muted", "no access"));
          if (e.readable) b.addEventListener("click", () => load(e.path));
          return b;
        }));
      }
      updateConfirm();
    } catch (err) {
      if (err?.name === "AbortError" || seq !== reqSeq) return;
      if (fallbackHome && cleaned) {
        return load("", {fallbackHome: false});
      }
      const why = {
        fs_not_found: "Folder does not exist.",
        fs_not_dir: "This path is a file, not a folder.",
        fs_denied: "Permission denied.",
      }[err?.code];
      setErr(why || errorText(err));
    } finally {
      if (seq === reqSeq) list.removeAttribute("aria-busy");
    }
  }

  pathIn.addEventListener("keydown", (e) => {
    if (e.key === "Enter") {
      e.preventDefault();
      e.stopPropagation();
      load(pathIn.value, {fromField: true});
    }
  });

  dlg = ctx.ui.dialog({
    title,
    body,
    size: "md",
    cls: "st-picker-dialog",
    dismissValue: null,
    actions: [
      {label: "Cancel", value: null},
      {label: "Use this folder", kind: "primary", disabled: true, run: () => currentPath || null},
    ],
    initialFocus: pathIn,
  });

  const start = cleanLocal(initialPath);
  load(start, {fallbackHome: !!start});
  return dlg.result;
}
