// modules/export/model.js - the pure logic of the Export dialog (WP-D6; docs/API.md 6.6): the
// options and their ranges, the remembered settings, what the core can do (GET /api/status
// core.caps), validation, the POST /api/export body for ids or a filter, where a server error
// belongs, the job result as people read it, and which job the dialog shows when it opens.
// No DOM: unit-tested under Node (tests/ui/export.test.mjs).
import {tidyPath} from "../import/model.js";
import {DEFAULT_NAMING, normaliseNaming, isDefaultNaming, validateNaming} from "./naming.js";

// ---- options (API.md 6.6, nothing more) --------------------------------------------------------

export const FORMATS = [
  {value: "jpeg", label: "JPEG"},
  {value: "tiff8", label: "TIFF, 8 bits per channel"},
  {value: "tiff16", label: "TIFF, 16 bits per channel"},
];
export const SUBSAMPLING = [
  {value: "420", label: "4:2:0 (smaller files)"},
  {value: "444", label: "4:4:4 (full colour detail)"},
];
export const SIZES = [
  {value: "full", label: "Full size"},
  {value: "long_edge", label: "Long edge in pixels"},
];
export const COLORSPACES = [{value: "srgb", label: "sRGB"}];
export const SHARPEN = [
  {value: "none", label: "None"},
  {value: "screen", label: "For screen"},
  {value: "print", label: "For print"},
];
export const METADATA = [
  {value: "all", label: "All"},
  {value: "no_gps", label: "All except location (GPS)"},
  {value: "none", label: "None"},
];
export const CONFLICTS = [
  {value: "suffix", label: "Keep both: add -2, -3, …"},
  {value: "skip", label: "Skip the photo"},
  {value: "replace", label: "Replace the file"},
];

export const LIMITS = {quality: [1, 100], long_edge: [16, 65535], ids: 50000};

export const DEFAULTS = Object.freeze({
  dest: "", format: "jpeg", gpu: true, reencode: false, quality: 90, subsampling: "420", size: "full", long_edge: 2048,
  colorspace: "srgb", sharpen: "screen", metadata: "all", on_conflict: "suffix",
});

const values = (list) => list.map((o) => o.value);
const CHOICES = {
  format: values(FORMATS), subsampling: values(SUBSAMPLING), size: values(SIZES), colorspace: values(COLORSPACES),
  sharpen: values(SHARPEN), metadata: values(METADATA), on_conflict: values(CONFLICTS),
};
const isInt = (v) => typeof v === "number" && Number.isInteger(v);
const inRange = (v, [lo, hi]) => isInt(v) && v >= lo && v <= hi;

// ---- remembered settings -------------------------------------------------------------------------

export const SETTINGS_KEY = "okphotos.export.settings";
export const JOBS_KEY = "okphotos.export.jobs";

// Stored settings (anything: old versions, hand edits) → a complete, valid settings object.
export function normaliseSettings(raw) {
  const s = {...DEFAULTS};
  if (!raw || typeof raw !== "object") return s;
  if (typeof raw.gpu === "boolean") s.gpu = raw.gpu;
  if (typeof raw.reencode === "boolean") s.reencode = raw.reencode;
  if (typeof raw.dest === "string") s.dest = raw.dest;
  for (const [k, list] of Object.entries(CHOICES)) if (list.includes(raw[k])) s[k] = raw[k];
  if (inRange(raw.quality, LIMITS.quality)) s.quality = raw.quality;
  if (inRange(raw.long_edge, LIMITS.long_edge)) s.long_edge = raw.long_edge;
  if (typeof raw.ask_dest === "boolean") {
    s.ask_dest = raw.ask_dest;
    if (s.ask_dest) s.dest = "";
  }
  if (raw.naming && typeof raw.naming === "object") s.naming = normaliseNaming(raw.naming);
  return s;
}

// The export jobs this browser started, newest first: [{id, dest, format, count, at, seen}].
export function rememberJob(list, entry, max = 20) {
  const rest = (Array.isArray(list) ? list : []).filter((e) => e && e.id !== entry.id);
  return [{seen: false, ...entry}, ...rest].slice(0, max);
}
export function markSeen(list, id) {
  return (Array.isArray(list) ? list : []).map((e) => (e.id === id ? {...e, seen: true} : e));
}

// ---- capabilities (GET /api/status core) -----------------------------------------------------------

// What the server's core can do for export. `exporter` is the C core's own exporter (okp_export,
// capability "export"): without it the daemon still writes JPEG through its render fallback (no
// ICC profile, EXIF or output sharpening; the job log warns) and TIFF items fail with
// not_implemented. Nothing here names a work package's state: it follows the report.
export function capabilities(status) {
  const caps = status?.core?.caps;
  const known = Array.isArray(caps);
  const exporter = known && caps.includes("export");
  const formats = {jpeg: true, tiff8: exporter, tiff16: exporter};
  let note = null;
  if (!known) note = "The daemon did not report its core capabilities: TIFF is offered only when the core reports its exporter.";
  else if (!exporter) note = "The core in this build has no exporter yet: JPEG files are rendered without an ICC profile, EXIF metadata or output sharpening, and TIFF is not available.";
  return {known, exporter, stub: !!status?.core?.stub, formats, note};
}

export const formatAvailable = (caps, format) => !!caps?.formats?.[format];

// Settings adjusted to what is available (a remembered TIFF falls back to JPEG).
export function fitSettings(settings, caps) {
  return formatAvailable(caps, settings.format) ? settings : {...settings, format: "jpeg"};
}

// ---- destination --------------------------------------------------------------------------------

const inside = (p, root) => !!root && (p === root || p.startsWith(root === "/" ? "/" : `${root}/`));

// The typed destination, tidied ("~" expands with home), or null when it is not absolute.
export const tidyDest = (raw, home = null) => tidyPath(raw, home);

// Why a destination is refused by the contract (inside a storage root, STATE or CACHE), or null.
export function destProblem(dest, status) {
  if (!dest || !status) return null;
  if (inside(dest, status.state_dir)) return `${dest} is inside OKPhotos' STATE folder (${status.state_dir}).`;
  if (inside(dest, status.cache_dir)) return `${dest} is inside OKPhotos' cache folder (${status.cache_dir}).`;
  for (const r of status.library?.roots || []) {
    if (r.path && inside(dest, r.path)) return `${dest} is inside the ${r.role} storage folder (${r.path}).`;
  }
  return null;
}

// ---- validation and the request ------------------------------------------------------------------

// The number typed in a field: an integer, or NaN.
export function parseIntField(text) {
  const t = String(text ?? "").trim();
  return /^\d+$/.test(t) ? Number(t) : NaN;
}

// settings → {field: message}; empty when the export may start. ctx: {caps, status, home, target}.
export function validate(settings, {caps = null, status = null, home = null, target = null, requireDest = !settings.ask_dest} = {}) {
  const errors = {};
  if (requireDest) {
    const raw = String(settings.dest ?? "").trim();
    const dest = tidyDest(raw, home);
    if (!raw) errors.dest = "Choose the folder to export to.";
    else if (!dest) errors.dest = "Type an absolute path: it starts with \"/\".";
    else {
      const problem = destProblem(dest, status);
      if (problem) errors.dest = `${problem} Export to a folder outside it.`;
    }
  }
  if (!CHOICES.format.includes(settings.format)) errors.format = "Choose a format.";
  else if (caps && !formatAvailable(caps, settings.format)) errors.format = "This format is not available in this build of the core.";
  if (settings.format === "jpeg" && !inRange(settings.quality, LIMITS.quality)) errors.quality = "Quality is a whole number from 1 to 100.";
  if (settings.size === "long_edge" && !inRange(settings.long_edge, LIMITS.long_edge)) errors.long_edge = "The long edge is a whole number of pixels from 16 to 65535.";
  if (settings.naming && typeof settings.naming === "object") {
    const ext = settings.format === "jpeg" ? ".jpg" : ".tif";
    Object.assign(errors, validateNaming(settings.naming, {ext}));
  }
  if (target) {
    if (target.scope === "ids" && !(target.ids?.length > 0)) errors.scope = "There are no photos to export.";
    else if (target.scope === "ids" && target.ids.length > LIMITS.ids) errors.scope = `At most ${LIMITS.ids.toLocaleString("en-US")} photos can be exported by id; export the filter instead.`;
    else if (target.scope === "filter" && target.count === 0) errors.scope = "The filter shows no photos.";
  }
  return errors;
}

// The POST /api/export body. target: {scope: "ids", ids} or {scope: "filter", filter} (a filter
// query string, API.md 3.5: no leading "?"). JPEG-only fields are left out for TIFF.
export function buildRequest(target, settings, {home = null, dest = null} = {}) {
  const body = target.scope === "filter" ? {filter: String(target.filter ?? "").replace(/^\?/, "")} : {ids: [...new Set(target.ids)]};
  body.dest = tidyDest(dest ?? settings.dest, home);
  body.format = settings.format;
  if (settings.format === "jpeg") {
    body.gpu = settings.gpu;
    if (settings.reencode) body.reencode = true;
    body.quality = settings.quality;
    body.subsampling = settings.subsampling;
  }
  body.long_edge = settings.size === "long_edge" ? settings.long_edge : 0;
  body.colorspace = settings.colorspace;
  body.sharpen = settings.sharpen;
  body.metadata = settings.metadata;
  body.on_conflict = settings.on_conflict;
  if (settings.naming && !isDefaultNaming(settings.naming)) {
    const n = normaliseNaming(settings.naming);
    body.naming = {
      template: n.template,
      custom_text: n.custom_text,
      seq_start: n.seq_start,
      seq_pad: n.seq_pad,
    };
  }
  return body;
}

// Which dialog field a rejected POST /api/export belongs to ("scope" is the photos line), or null
// for an error shown at the bottom of the dialog.
export function errorField(err) {
  const code = err?.code;
  const param = err?.data?.param;
  if (code === "fs_denied" || code === "fs_not_dir") return "dest";
  if (code === "bad_filter" || code === "asset_not_found") return "scope";
  if (code !== "bad_request" || !param) return null;
  if (param === "ids" || param === "filter") return "scope";
  if (["dest", "format", "quality", "subsampling", "long_edge", "colorspace", "sharpen", "metadata", "on_conflict", "naming", "custom_text", "seq_start", "seq_pad"].includes(param)) return param;
  return null;
}

export function errorText(err, dest = "") {
  switch (err?.code) {
    case "fs_denied": return `${dest || "The folder"} cannot be created or written (permission denied).`;
    case "fs_not_dir": return `${dest || "The path"} or one of its parents is a file, not a folder.`;
    case "asset_not_found": {
      const ids = err.data?.ids || [];
      return ids.length ? `${ids.length === 1 ? "A photo" : `${ids.length} photos`} no longer exist${ids.length === 1 ? "s" : ""} (id ${ids.slice(0, 5).join(", ")}${ids.length > 5 ? ", …" : ""}).` : err.message;
    }
    case "bad_filter": return `The filter was refused: ${err.message}`;
    case "network": return "The daemon does not answer.";
    default: return err?.message || String(err);
  }
}

// ---- jobs -----------------------------------------------------------------------------------------

const ACTIVE = new Set(["queued", "running"]);
export const isActive = (job) => !!job && ACTIVE.has(job.state);
const newest = (a, b) => String(b.created_at).localeCompare(String(a.created_at)) || String(b.id).localeCompare(String(a.id));

// Which job the dialog shows when it opens. mine: the remembered list (rememberJob); jobs: what
// the store and GET /api/jobs?kind=export know. A running or queued export is shown (this
// browser's first, else the newest); otherwise the result of this browser's latest export if it
// ended within `recentMs` and was not looked at; otherwise the form.
// Returns {mode: "progress"|"result"|"form", job, others: [active export jobs not shown]}.
export function pickAttach(mine, jobs, now = Date.now(), recentMs = 15 * 60 * 1000) {
  const list = (jobs || []).filter((j) => j?.kind === "export");
  const byId = new Map(list.map((j) => [j.id, j]));
  const own = (Array.isArray(mine) ? mine : []);
  const ownIds = new Set(own.map((e) => e.id));
  const active = list.filter(isActive).sort(newest);
  if (active.length) {
    const job = active.find((j) => ownIds.has(j.id)) || active[0];
    return {mode: "progress", job, others: active.filter((j) => j !== job)};
  }
  const last = own[0] && byId.get(own[0].id);
  if (last && !own[0].seen) {
    const t = Date.parse(last.finished_at || "");
    if (Number.isFinite(t) && now - t <= recentMs) return {mode: "result", job: last, others: []};
  }
  return {mode: "form", job: null, others: []};
}

// ---- progress and result --------------------------------------------------------------------------

export function progressText(job) {
  const p = job?.progress || {};
  const unit = !p.unit || p.unit === "assets" || p.unit === "files" ? "photos" : p.unit;
  const part = p.total ? `${p.done.toLocaleString("en-US")} / ${p.total.toLocaleString("en-US")} ${unit}` : job?.state === "queued" ? "Queued" : "Starting";
  return p.message ? `${part} · ${p.message}` : part;
}

export const REASON_TEXT = {
  unsupported_file: "cannot be developed (not a supported RAW file)",
  dest_exists: "a file with the same name exists (\"If the file exists\" is Skip)",
};
export const ERROR_TEXT = {
  not_implemented: "not available in this build of the core",
  root_offline: "its storage folder is offline",
  io_error: "read or write error",
  read_error: "read error",
  no_space: "no space left on the destination",
  decode_failed: "the core could not decode or render it",
  unavailable: "temporarily impossible (memory or cache full)",
  asset_not_found: "the photo no longer exists",
  bad_params: "its develop settings were refused",
  internal_error: "an unexpected failure (see the daemon log)",
  cancelled: "cancelled",
};

const plural = (n, one, many = `${one}s`) => `${Number(n).toLocaleString("en-US")} ${n === 1 ? one : many}`;

// Count only written files. A camera JPEG copy never exercised either renderer.
export function performanceLine(r) {
  if (!Number.isFinite(r?.elapsed_ms)) return "";
  const ms = r.elapsed_ms;
  const parts = [ms < 1000 ? `${ms} ms` : `${(ms / 1000).toFixed(2)} s`];
  const copied = r.copied || 0;
  const rendered = r.exported - copied;
  const gpu = r.gpu_accelerated || 0;
  if (gpu) parts.push(`${gpu} GPU-assisted`);
  if (rendered > gpu) parts.push(`${rendered - gpu} CPU-only`);
  if (copied) parts.push(`${copied} copied without rendering`);
  if (r.gpu_requested && rendered && !gpu) parts.push("GPU not used");
  return parts.join(" · ");
}

// A finished (or ended) export job → what the result view shows.
export function summarise(job) {
  const r = job?.result || null;
  const total = job?.progress?.total ?? null;
  const exported = r?.exported ?? 0;
  const groupBy = (items, key) => {
    const m = new Map();
    for (const it of items || []) {
      const k = it[key] || "unknown";
      if (!m.has(k)) m.set(k, []);
      m.get(k).push(it);
    }
    return [...m.entries()].map(([k, list]) => ({code: k, count: list.length, items: list}));
  };
  const skipped = groupBy(r?.skipped, "reason").map((g) => ({...g, text: REASON_TEXT[g.code] || g.code.replace(/_/g, " ")}));
  const failed = groupBy(r?.failed, "error").map((g) => ({...g, text: ERROR_TEXT[g.code] || g.code.replace(/_/g, " ")}));
  const skippedCount = r?.skipped?.length || 0;
  const failedCount = r?.failed?.length || 0;
  const of = total != null && total !== exported ? ` of ${total.toLocaleString("en-US")}` : "";
  let title;
  let tone;
  if (job?.state === "done") {
    title = total === 0 ? "Nothing to export: the filter selected no photos" : `Exported ${exported.toLocaleString("en-US")}${of} ${exported === 1 && !of ? "photo" : "photos"}`;
    tone = failedCount ? "error" : skippedCount ? "attention" : "good";
  } else if (job?.state === "cancelled") {
    title = `Cancelled: ${exported.toLocaleString("en-US")}${of} exported`;
    tone = "dim";
  } else if (job?.state === "failed") {
    title = `Export failed${job.error ? `: ${job.error.message}` : ""}`;
    tone = "error";
  } else {
    title = "Exporting";
    tone = "attention";
  }
  const parts = [plural(exported, "file") + " written"];
  if (skippedCount) parts.push(`${skippedCount.toLocaleString("en-US")} skipped`);
  if (failedCount) parts.push(`${failedCount.toLocaleString("en-US")} failed`);
  return {
    state: job?.state ?? null, title, tone, line: parts.join(", "), exported, total, dest: r?.dest ?? null,
    skipped, failed, skippedCount, failedCount, files: r?.files || [], filesTruncated: exported > (r?.files?.length || 0),
    partial: job?.state !== "done" && !!r, error: job?.error || null,
  };
}

// The short line of a job toast when an export ends.
export function toastLine(job) {
  const s = summarise(job);
  return `${s.line}${s.dest ? ` → ${s.dest}` : ""}`;
}
