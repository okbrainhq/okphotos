// modules/import/model.js - the pure logic of the Import module (no DOM; unit-tested under Node
// in tests/ui/import.test.mjs):
//
//   - filesystem and library path helpers (docs/API.md 1.6, 4.2 name rules, 7 fs/list);
//   - where a scanned file lands (destination folder + the source's subfolders + dest_name);
//   - the status badge of a scan item, and the reason a file is not imported (API.md 7);
//   - the selection of a scan result (per file, per folder, all / none) and the shortest
//     `exclude` list for POST /api/import ("dir/" covers a directory and everything below it);
//   - the space check, the transfer rate, the back-pressure reason and the result summary;
//   - which job to re-attach to after a reload, from the saved session and the job list;
//   - the damaged-file report as copyable text.

import {bytes as fmtBytes, count} from "../../lib/format.js";

export const STATUSES = ["new", "duplicate", "damaged", "collision"];
export const FILTERS = ["all", "new", "duplicate", "damaged", "collision"];
export const KIND_LABELS = {raw: "RAW", jpeg: "JPEG", video: "Video", other: "Other"};

// ---- paths -------------------------------------------------------------------------------------

// An absolute, clean OS path: leading "/", no "//", no "." or ".." segments, no trailing "/".
export function isCleanAbs(p) {
  if (typeof p !== "string" || !p.startsWith("/")) return false;
  if (p === "/") return true;
  if (p.endsWith("/") || p.includes("//") || p.includes("\0")) return false;
  return p.split("/").slice(1).every((s) => s !== "." && s !== "..");
}

// Tidies a typed path: trims spaces, collapses "//", drops a trailing "/" and "." segments, and
// resolves ".." (a typed path is a request to go there, so "/a/b/.." is "/a"). Expands a leading
// "~" with `home`. Returns null for a relative path.
export function tidyPath(raw, home = null) {
  let p = String(raw ?? "").trim();
  if (!p) return null;
  if (home && (p === "~" || p.startsWith("~/"))) p = home + p.slice(1);
  if (!p.startsWith("/")) return null;
  const out = [];
  for (const seg of p.split("/")) {
    if (!seg || seg === ".") continue;
    if (seg === "..") out.pop(); else out.push(seg);
  }
  return `/${out.join("/")}`;
}

export const parentOf = (p) => { const i = p.lastIndexOf("/"); return i <= 0 ? "/" : p.slice(0, i); };
export const baseOf = (p) => (p === "/" ? "/" : p.slice(p.lastIndexOf("/") + 1));

// "/media/me/CARD" → [{name: "/", path: "/"}, {name: "media", path: "/media"}, …]
export function crumbs(path) {
  const out = [{name: "/", path: "/"}];
  if (!path || path === "/") return out;
  let acc = "";
  for (const seg of path.split("/").slice(1)) {
    acc += `/${seg}`;
    out.push({name: seg, path: acc});
  }
  return out;
}

// Library folder name rules (API.md 4.2): 1-255 bytes of UTF-8, no "/", no control characters,
// not "." or "..", no leading ".", no leading or trailing space.
export function folderNameError(name) {
  if (!name) return "a folder name is empty (two \"/\" in a row?)";
  if (utf8Length(name) > 255) return `"${name.slice(0, 20)}…" is longer than 255 bytes`;
  if (/[\u0000-\u001f\u007f]/.test(name)) return `"${name}" contains a control character`;
  if (name === "." || name === "..") return `"${name}" is not a folder name`;
  if (name.startsWith(".")) return `"${name}" starts with "." (hidden names are not allowed)`;
  if (name !== name.trim()) return `"${name}" starts or ends with a space`;
  return null;
}

function utf8Length(s) {
  let n = 0;
  for (const ch of s) { const c = ch.codePointAt(0); n += c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4; }
  return n;
}

// Normalises a typed destination ("/2026//Kyoto/" → "2026/Kyoto") and checks it (API.md 1.6:
// relative, "/"-separated, no leading or trailing slash; "" is the top level).
export function parseDest(raw) {
  const s = String(raw ?? "").trim().replace(/^\/+|\/+$/g, "");
  if (!s) return {path: "", error: null};
  const segs = s.split("/");
  for (const seg of segs) {
    const e = folderNameError(seg);
    if (e) return {path: s, error: e};
  }
  return {path: segs.join("/"), error: null};
}

// A destination suggestion for a source: its last path segment, made a valid folder name.
export function suggestDest(source) {
  if (!source || source === "/") return "";
  const name = baseOf(source).replace(/[\u0000-\u001f\u007f]/g, "_").trim().replace(/^\.+/, "");
  return folderNameError(name) ? "" : name;
}

export const dirOf = (rel) => { const i = rel.lastIndexOf("/"); return i < 0 ? "" : rel.slice(0, i); };
export const joinLib = (...parts) => parts.filter(Boolean).join("/");

// Where a scanned file lands: the destination folder, the file's source subfolders, its name.
export function landsIn(dest, rel, destName = null) {
  const dir = dirOf(rel);
  const name = destName ?? rel.slice(rel.lastIndexOf("/") + 1);
  return joinLib(dest, dir, name);
}

// Before a scan: what the destination does with the source's layout, as one example line.
export function landsInHint(dest, source) {
  const top = dest ? `${dest}/` : "";
  const src = source ? baseOf(source) : "source";
  return `${top}<subfolders of ${src}>/<file>`;
}

// Existing folders matching what was typed: exact first, then prefix, then substring
// (case-insensitive), at most `limit`. folders: [{id, path, count_recursive}].
export function matchFolders(folders, typed, limit = 40) {
  const q = String(typed || "").trim().replace(/^\/+|\/+$/g, "").toLowerCase();
  if (!q) return folders.slice(0, limit);
  const exact = [];
  const prefix = [];
  const inner = [];
  for (const f of folders) {
    const p = f.path.toLowerCase();
    if (p === q) exact.push(f);
    else if (p.startsWith(q)) prefix.push(f);
    else if (p.includes(q)) inner.push(f);
  }
  return [...exact, ...prefix, ...inner].slice(0, limit);
}

// The library folder `path` names: {exists, folder, existingPrefix} (folder paths compare
// case-insensitively, as sibling names do in API.md 4.2).
export function destInfo(folders, path) {
  if (path === "") return {exists: true, folder: null, top: true, existingPrefix: ""};
  const byLower = new Map(folders.map((f) => [f.path.toLowerCase(), f]));
  const hit = byLower.get(path.toLowerCase());
  if (hit) return {exists: true, folder: hit, top: false, existingPrefix: hit.path};
  const segs = path.split("/");
  let existingPrefix = "";
  for (let i = segs.length - 1; i > 0; i--) {
    const f = byLower.get(segs.slice(0, i).join("/").toLowerCase());
    if (f) { existingPrefix = f.path; break; }
  }
  return {exists: false, folder: null, top: false, existingPrefix};
}

// Default parent folder id when creating a new folder from the Import Destination section:
// if the current destination names an existing folder, nest under it; else if a prefix folder
// exists, nest under that prefix; otherwise default to top level (null).
export function defaultNewFolderParentId(folders, path) {
  const list = folders || [];
  const d = destInfo(list, path || "");
  if (d.exists && d.folder) return d.folder.id;
  if (d.existingPrefix) {
    const low = d.existingPrefix.toLowerCase();
    const hit = list.find((f) => f.path.toLowerCase() === low);
    if (hit) return hit.id;
  }
  return null;
}

// ---- scan items ----------------------------------------------------------------------------------

// The badge of a scan item and why it is (not) imported.
export function itemBadge(it) {
  switch (it.status) {
    case "duplicate":
      return {key: "duplicate", text: "DUP", tone: "dim", tip: `Duplicate: the same bytes are already in the library${it.duplicate_of != null ? ` (asset ${it.duplicate_of})` : " (or earlier in this scan)"}. Skipped.`};
    case "damaged":
      return it.damaged === "empty"
        ? {key: "empty", text: "EMPTY", tone: "error", tip: "Damaged: empty file (0 bytes). Reported, not imported."}
        : {key: "truncated", text: "TRUNC", tone: "error", tip: `Damaged: truncated. Imported and flagged, never promoted${it.dest_name !== it.name ? `; name taken, imported as ${it.dest_name}` : ""}.`};
    case "collision":
      return {key: "collision", text: "RENAMED", tone: "attention", tip: `Name collision: the destination already has ${it.name} with different content. Imported as ${it.dest_name}.`};
    default:
      return {key: "new", text: "", tone: "good", tip: "New: will be imported."};
  }
}

// Why a file is not imported although it is listed, or null when it is importable.
export function notImportedReason(it) {
  if (it.import) return null;
  if (it.status === "duplicate") return "already in the library";
  if (it.damaged === "empty") return "empty file";
  return "not importable";
}

// Counts per kind of the loaded items: {raw, jpeg, video, other, noPreview}.
export function kindCounts(items) {
  const c = {raw: 0, jpeg: 0, video: 0, other: 0, noPreview: 0};
  for (const it of items) {
    c[it.kind in c ? it.kind : "other"]++;
    if (!it.preview) c.noPreview++;
  }
  return c;
}

// The positions of `items` shown for a status filter and an optional folder (exact `rel` dir).
export function filterPositions(items, {status = "all", folder = null} = {}) {
  const out = [];
  for (let i = 0; i < items.length; i++) {
    const it = items[i];
    if (status !== "all" && it.status !== status) continue;
    if (folder != null && dirOf(it.rel) !== folder) continue;
    out.push(i);
  }
  return out;
}

// ---- selection ------------------------------------------------------------------------------------

// What the owner deselected in a scan result. Items are the scan's files (API.md 7, ordered by
// rel); only importable ones (`import: true`) can be selected. Everything importable starts
// selected; duplicates and empty files are never imported, whatever the selection says.
export class ScanSelection {
  constructor(items = []) {
    this.excluded = new Set(); // rel of deselected importable files
    this.setItems(items);
  }

  setItems(items) {
    this.items = items;
    this.byRel = new Map();
    this.dirs = new Map(); // dir rel → {files: [positions] directly in it}
    for (let i = 0; i < items.length; i++) {
      const it = items[i];
      this.byRel.set(it.rel, i);
      const d = dirOf(it.rel);
      if (!this.dirs.has(d)) this.dirs.set(d, []);
      this.dirs.get(d).push(i);
    }
    for (const rel of [...this.excluded]) if (!this.byRel.has(rel)) this.excluded.delete(rel);
    this.version = (this.version || 0) + 1;
  }

  importable(i) { return !!this.items[i]?.import; }
  included(i) { const it = this.items[i]; return !!it?.import && !this.excluded.has(it.rel); }

  toggle(i) { return this.set(i, !this.included(i)); }
  set(i, on) {
    const it = this.items[i];
    if (!it?.import) return false;
    if (on) this.excluded.delete(it.rel); else this.excluded.add(it.rel);
    this.version++;
    return true;
  }

  // Files directly in `dir` (API.md 7 `folders[].rel`); recursive: everything below it too.
  positionsIn(dir, {recursive = false} = {}) {
    if (!recursive) return this.dirs.get(dir) || [];
    if (dir === "") return this.items.map((_, i) => i);
    const out = [];
    const pre = `${dir}/`;
    for (const [d, list] of this.dirs) if (d === dir || d.startsWith(pre)) out.push(...list);
    return out;
  }

  // "all" | "none" | "some" | "empty" (no importable file) for a folder.
  folderState(dir, opts) {
    let on = 0;
    let n = 0;
    for (const i of this.positionsIn(dir, opts)) {
      if (!this.importable(i)) continue;
      n++;
      if (this.included(i)) on++;
    }
    return !n ? "empty" : on === n ? "all" : on === 0 ? "none" : "some";
  }

  setFolder(dir, on, opts) {
    let changed = 0;
    for (const i of this.positionsIn(dir, opts)) if (this.importable(i) && this.included(i) !== on && this.set(i, on)) changed++;
    return changed;
  }
  toggleFolder(dir, opts) { return this.setFolder(dir, this.folderState(dir, opts) !== "all", opts); }

  setAll(on) {
    if (on) this.excluded.clear();
    else for (const it of this.items) if (it.import) this.excluded.add(it.rel);
    this.version++;
  }

  // {files, bytes, excluded, importable}: what an import would copy now.
  totals() {
    let files = 0;
    let bytes = 0;
    let importable = 0;
    for (const it of this.items) {
      if (!it.import) continue;
      importable++;
      if (this.excluded.has(it.rel)) continue;
      files++;
      bytes += it.size;
    }
    return {files, bytes, importable, excluded: importable - files};
  }

  // The shortest exclude list (API.md 7 POST /api/import): a directory whose every importable
  // file below it is deselected becomes "dir/"; other deselected files are listed by rel.
  excludeList() {
    if (!this.excluded.size) return [];
    // For each directory (and its ancestors): importable files below it, and how many are excluded.
    const below = new Map(); // dir → {n, x}
    for (const it of this.items) {
      if (!it.import) continue;
      const x = this.excluded.has(it.rel) ? 1 : 0;
      let d = dirOf(it.rel);
      while (d) {
        const e = below.get(d) || {n: 0, x: 0};
        e.n++;
        e.x += x;
        below.set(d, e);
        d = dirOf(d);
      }
    }
    const full = new Set([...below].filter(([, e]) => e.n > 0 && e.n === e.x).map(([d]) => d));
    // Keep only the outermost fully excluded directories.
    const top = [...full].filter((d) => { for (let p = dirOf(d); p; p = dirOf(p)) if (full.has(p)) return false; return true; });
    const covered = (rel) => { for (let p = dirOf(rel); p; p = dirOf(p)) if (full.has(p)) return true; return false; };
    const out = top.sort().map((d) => `${d}/`);
    for (const rel of [...this.excluded].sort()) if (!covered(rel)) out.push(rel);
    return out;
  }

  // Restores a selection from an exclude list (a saved session).
  applyExcludeList(list) {
    this.excluded.clear();
    for (const e of list || []) {
      if (e.endsWith("/")) {
        for (const it of this.items) if (it.import && it.rel.startsWith(e)) this.excluded.add(it.rel);
      } else if (this.byRel.has(e) && this.items[this.byRel.get(e)].import) this.excluded.add(e);
    }
    this.version++;
  }
}

// Files at the top of the source need a destination folder (the catalog has no top-level
// files; WP-B5 Prepare refuses dest_folder "" for them with 400 bad_request param dest_folder).
export function topLevelProblem(dest, sel) {
  if (dest !== "") return false;
  for (const i of sel.positionsIn("")) if (sel.included(i)) return true;
  return false;
}

// ---- space, rate, back-pressure --------------------------------------------------------------------

// The inbox check of a scan (API.md 7 `space`) for the bytes the selection would copy.
export function spaceCheck(space, bytes) {
  if (!space) return null;
  const room = Math.max(0, (space.inbox_free ?? 0) - (space.inbox_min_free ?? 0));
  return {bytes, room, free: space.inbox_free, keep: space.inbox_min_free, fits: bytes <= room};
}

// A transfer rate over a sliding window of samples {t (ms), files, bytes}.
export class RateMeter {
  constructor(windowMs = 6000) { this.windowMs = windowMs; this.samples = []; }
  reset() { this.samples = []; }
  add(t, files, bytes) {
    const last = this.samples.at(-1);
    if (last && (files < last.files || bytes < last.bytes)) this.samples = []; // a new job
    this.samples.push({t, files, bytes});
    while (this.samples.length > 2 && t - this.samples[0].t > this.windowMs) this.samples.shift();
  }
  // {bytesPerSec, filesPerSec, etaSec (for `remaining` bytes)} or null without enough data.
  rate(remainingBytes = null) {
    const s = this.samples;
    if (s.length < 2) return null;
    const a = s[0];
    const b = s.at(-1);
    const dt = (b.t - a.t) / 1000;
    if (dt <= 0.2) return null;
    const bytesPerSec = (b.bytes - a.bytes) / dt;
    const filesPerSec = (b.files - a.files) / dt;
    const etaSec = remainingBytes != null && bytesPerSec > 0 ? remainingBytes / bytesPerSec : null;
    return {bytesPerSec, filesPerSec, etaSec};
  }
}

// Why an import waits (the `import` event's inbox_paused, API.md 2), from what the UI knows:
// the cache body (API.md 8.5) and the working root's state. Returns {title, detail, root}.
export function pauseReason({cache = null, working = null} = {}) {
  const inbox = cache?.inbox;
  const disk = cache?.disks?.state;
  const parts = [];
  if (inbox) parts.push(`Inbox: ${count(inbox.count)} file${inbox.count === 1 ? "" : "s"}, ${fmtBytes(inbox.bytes)}`);
  if (disk && inbox) parts.push(`STATE disk: ${fmtBytes(disk.free_bytes)} free, at least ${fmtBytes(inbox.min_free_bytes)} kept free`);
  const offline = working && working !== "online";
  return {
    title: "Paused: the inbox is full",
    detail: offline
      ? `The working root is ${working}, so files in the inbox cannot be stored and the inbox does not drain. The import continues when the root is online again.`
      : "Each file waits in the inbox until it is stored on the working root. The import continues by itself as stored files leave the inbox.",
    facts: parts,
    root: working,
  };
}

// ---- results ------------------------------------------------------------------------------------------

// The lines of a job result of POST /api/import (API.md 7), for the summary.
export function resultSummary(result) {
  if (!result) return null;
  return {
    imported: result.imported ?? 0,
    duplicates: result.duplicates ?? 0,
    excluded: result.excluded ?? 0,
    damaged: result.damaged?.length ?? 0,
    truncated: (result.damaged || []).filter((d) => d.damaged === "truncated").length,
    empty: (result.damaged || []).filter((d) => d.damaged === "empty").length,
    collisions: result.collisions?.length ?? 0,
    failed: result.failed?.length ?? 0,
  };
}

const REASON_TEXT = {empty: "empty file (0 bytes): not imported", truncated: "truncated: imported, flagged, never promoted"};

// The damaged-file report: from scan items ({rel, damaged, size}) or a job result's `damaged`
// list ({rel, damaged, asset_id}). Tab-separated, one file per line, ready to paste.
export function damagedReport(entries, {source = null} = {}) {
  const rows = (entries || []).filter((e) => e.damaged);
  const lines = [];
  if (source) lines.push(`# ${rows.length} damaged file${rows.length === 1 ? "" : "s"} in ${source}`);
  for (const e of rows) {
    const extra = e.asset_id != null ? `\tasset ${e.asset_id}` : e.size != null ? `\t${e.size} bytes` : "";
    lines.push(`${e.rel}\t${e.damaged}\t${REASON_TEXT[e.damaged] || e.damaged}${extra}`);
  }
  return lines.join("\n");
}

// ---- reload and re-attach --------------------------------------------------------------------------

const ACTIVE = new Set(["queued", "running"]);
export const isActive = (job) => !!job && ACTIVE.has(job.state);

// Which job the module follows after a (re)load. saved: the session kept in localStorage
// ({importJob, importId, scanJob, inPlaceJob, …}); jobs: queued and running jobs (newest first)
// plus whatever the saved job ids resolved to. Returns {kind: "import"|"in_place"|"scan"|null,
// job, own} where `own` says the job belongs to the saved session.
export function pickAttach(saved, jobs) {
  const list = jobs || [];
  const byId = new Map(list.map((j) => [j.id, j]));
  const running = (kind) => list.find((j) => j.kind === kind && isActive(j)) || null;
  // An import runs: it is ours if the job ids match, or if it carries our import_id in its refs
  // (API.md 2.3: an import resumed after a restart is a new job with the same refs.import_id).
  const imp = running("import");
  if (imp) return {kind: "import", job: imp, own: !!saved && (saved.importJob === imp.id || sameImport(saved.importId, imp))};
  const inPlace = running("import_in_place");
  if (inPlace) return {kind: "in_place", job: inPlace, own: !!saved && saved.inPlaceJob === inPlace.id};
  // A saved id names our job only if the kind matches (ids of another daemon state are reused).
  const saved_ = (id, kind) => (id && byId.get(id)?.kind === kind ? byId.get(id) : null);
  if (saved_(saved?.importJob, "import")) return {kind: "import", job: saved_(saved.importJob, "import"), own: true};
  if (saved_(saved?.inPlaceJob, "import_in_place")) return {kind: "in_place", job: saved_(saved.inPlaceJob, "import_in_place"), own: true};
  if (saved_(saved?.scanJob, "import_scan")) return {kind: "scan", job: saved_(saved.scanJob, "import_scan"), own: true};
  return {kind: null, job: null, own: false};
}

// The job works on the import `importId` (its refs.import_id, API.md 2.3).
export const sameImport = (importId, job) => !!importId && job?.kind === "import" && job.refs?.import_id === importId;

// A finished job older than `maxAgeMs` (default 1 hour, as long as the daemon keeps a scan).
export function isStale(job, now, maxAgeMs = 3600000) {
  const t = Date.parse(job?.finished_at || "");
  return Number.isFinite(t) && now - t > maxAgeMs;
}

// ---- formatting --------------------------------------------------------------------------------------

export function eta(sec) {
  if (sec == null || !Number.isFinite(sec)) return "–";
  const s = Math.max(0, Math.round(sec));
  if (s < 60) return `${s} s`;
  if (s < 3600) return `${Math.floor(s / 60)} min ${String(s % 60).padStart(2, "0")} s`;
  return `${Math.floor(s / 3600)} h ${String(Math.floor((s % 3600) / 60)).padStart(2, "0")} min`;
}

// ---- grid geometry -------------------------------------------------------------------------------

// The preview grid: `count` cells in a viewport `width` wide, about `size` px per cell. The image
// box is 4:3; the footer (check box, name, badge) is 40 px.
export function gridGeometry(width, size, count, {gap = 4, pad = 8, foot = 40} = {}) {
  const inner = Math.max(1, width - pad * 2);
  const cols = Math.max(1, Math.floor((inner + gap) / (size + gap)));
  const cellW = Math.floor((inner - gap * (cols - 1)) / cols);
  const cellH = Math.round(cellW * 0.75) + foot;
  const rows = Math.ceil(count / cols);
  const height = rows ? pad * 2 + rows * cellH + (rows - 1) * gap : 0;
  return {cols, cellW, cellH, rows, gap, pad, height, count};
}

// Index range [first, last] of cells in view, with `overscan` rows either side.
export function visibleRange(scrollTop, viewH, g, overscan = 2) {
  if (!g.count) return {first: 0, last: -1};
  const pitch = g.cellH + g.gap;
  const firstRow = Math.max(0, Math.floor((scrollTop - g.pad) / pitch) - overscan);
  const lastRow = Math.min(g.rows - 1, Math.floor((scrollTop + viewH - g.pad) / pitch) + overscan);
  return {first: firstRow * g.cols, last: Math.min(g.count - 1, (lastRow + 1) * g.cols - 1)};
}

export function cellPosition(index, g) {
  const row = Math.floor(index / g.cols);
  const col = index % g.cols;
  return {x: g.pad + col * (g.cellW + g.gap), y: g.pad + row * (g.cellH + g.gap), row, col};
}
