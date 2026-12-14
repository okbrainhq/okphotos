// modules/export/presets.js - saved export presets API helpers, preset/settings conversion,
// Library right-click Export submenu builder, and direct preset export execution (without
// reopening the Export dialog). Pure conversion/validation helpers have no DOM dependencies
// and are unit-tested under Node.
import * as M from "./model.js";
import {DEFAULT_NAMING, normaliseNaming} from "./naming.js";
import {chooseFolder} from "./folder.js";

const CSS = "./static/modules/export/export.css";
const baseName = (p) => (p ? (p === "/" ? "/" : p.slice(p.lastIndexOf("/") + 1)) : "");

// ---- pure helpers ------------------------------------------------------------------------------

export function validatePresetName(raw) {
  const name = String(raw ?? "").trim();
  if (!name) return "Enter a preset name.";
  if ([...name].length > 100) return "Preset name is at most 100 characters.";
  if (/[\x00-\x1f\x7f]/.test(name)) return "Preset name must not contain control characters.";
  return null;
}

// Converts an API ExportPreset object into Export form settings (never carries photo IDs).
export function presetToFormSettings(preset) {
  const p = preset || {};
  const askDest = p.ask_dest === true;
  const longEdge = Number.isInteger(p.long_edge) && p.long_edge > 0 ? p.long_edge : 0;
  return {
    ...M.DEFAULTS,
    ask_dest: askDest,
    dest: askDest ? "" : (typeof p.dest === "string" ? p.dest : ""),
    format: p.format ?? M.DEFAULTS.format,
    gpu: typeof p.gpu === "boolean" ? p.gpu : M.DEFAULTS.gpu,
    reencode: typeof p.reencode === "boolean" ? p.reencode : M.DEFAULTS.reencode,
    quality: Number.isInteger(p.quality) ? p.quality : M.DEFAULTS.quality,
    subsampling: p.subsampling ?? M.DEFAULTS.subsampling,
    size: longEdge > 0 ? "long_edge" : "full",
    long_edge: longEdge > 0 ? longEdge : M.DEFAULTS.long_edge,
    colorspace: p.colorspace ?? M.DEFAULTS.colorspace,
    sharpen: p.sharpen ?? M.DEFAULTS.sharpen,
    metadata: p.metadata ?? M.DEFAULTS.metadata,
    on_conflict: p.on_conflict ?? M.DEFAULTS.on_conflict,
    naming: normaliseNaming(p.naming || DEFAULT_NAMING),
  };
}

// Builds the POST /api/export/presets body from the current form settings. Never persists
// photo IDs, filter scopes, or a destination path when ask_dest is enabled.
export function formSettingsToPresetPayload(name, settings, {id = null, home = null} = {}) {
  const askDest = settings.ask_dest === true;
  const dest = askDest ? "" : (M.tidyDest(settings.dest, home) || "");
  const naming = normaliseNaming(settings.naming || DEFAULT_NAMING);
  const body = {
    name: String(name ?? "").trim(),
    ask_dest: askDest,
    dest,
    format: settings.format,
    gpu: settings.gpu !== false,
    reencode: settings.reencode === true,
    quality: settings.quality,
    subsampling: settings.subsampling,
    long_edge: settings.size === "long_edge" ? settings.long_edge : 0,
    colorspace: settings.colorspace,
    sharpen: settings.sharpen,
    metadata: settings.metadata,
    on_conflict: settings.on_conflict,
    naming: {
      template: naming.template,
      custom_text: naming.custom_text,
      seq_start: naming.seq_start,
      seq_pad: naming.seq_pad,
    },
  };
  if (id != null) body.id = id;
  return body;
}

// Converts a saved preset + target photo ids + optional picked destination into a POST /api/export body.
// Returns null if a destination is missing (e.g. ask_dest without a chosen folder).
export function presetToExportRequest(preset, ids, {dest = null, home = null, gpuAvailable = null} = {}) {
  const settings = presetToFormSettings(preset);
  const effectiveDest = preset?.ask_dest ? dest : (dest ?? settings.dest);
  if (!effectiveDest) return null;
  const body = M.buildRequest({scope: "ids", ids}, settings, {home, dest: effectiveDest});
  if (gpuAvailable === false && body.format === "jpeg") body.gpu = false;
  return body;
}

// ---- API ---------------------------------------------------------------------------------------

export async function listExportPresets(api, opts = {}) {
  const r = await api.get("/api/export/presets", {quiet: true, ...opts});
  return Array.isArray(r?.presets) ? r.presets : [];
}

export async function saveExportPreset(api, payload, opts = {}) {
  const r = await api.post("/api/export/presets", payload, {quiet: true, ...opts});
  return r.preset;
}

export async function deleteExportPreset(api, id, opts = {}) {
  return api.del(`/api/export/presets/${encodeURIComponent(id)}`, {quiet: true, ...opts});
}

// ---- direct preset export (Library right-click > Export > preset) ------------------------------

function rememberExportJob(entry) {
  try {
    const raw = JSON.parse(localStorage.getItem(M.JOBS_KEY) || "null");
    const list = Array.isArray(raw) ? raw : [];
    localStorage.setItem(M.JOBS_KEY, JSON.stringify(M.rememberJob(list, entry)));
  } catch { /* private mode */ }
}

// Runs a saved export preset directly for `ids` without reopening the Export dialog.
// When preset.ask_dest is true (or no destination is set), opens the folder picker with no cached
// starting folder; cancelling performs no writes and creates no jobs.
export async function runExportPreset(ctx, preset, {ids = []} = {}) {
  const uniqueIds = [...new Set((ids || []).filter((n) => Number.isInteger(n) && n > 0))];
  if (!uniqueIds.length) {
    ctx.ui.toast({kind: "info", id: "exp-none", title: "No photo selected", timeout: 1800});
    return {started: false, cancelled: false};
  }
  ctx.css(CSS);
  let status = ctx.store.get().status;
  if (!status) status = await ctx.api.get("/api/status", {quiet: true}).catch(() => null);
  const caps = M.capabilities(status);
  if (!M.formatAvailable(caps, preset.format)) {
    ctx.ui.toast({kind: "error", title: `Cannot export with “${preset.name}”`, message: "This preset's format is not available in this build of the core."});
    return {started: false, cancelled: false};
  }

  let dest = preset.ask_dest ? null : (preset.dest || null);
  if (preset.ask_dest || !dest) {
    dest = await chooseFolder(ctx, {start: null, status, title: `Export “${preset.name}” — Choose folder`});
    if (!dest) return {started: false, cancelled: true};
  } else {
    const problem = M.destProblem(dest, status);
    if (problem) {
      ctx.ui.toast({kind: "error", title: `Cannot export with “${preset.name}”`, message: `${problem} Update the preset's destination folder.`});
      return {started: false, cancelled: false};
    }
  }

  const body = presetToExportRequest(preset, uniqueIds, {dest});
  if (!body || !body.dest) return {started: false, cancelled: true};

  let res;
  try {
    res = await ctx.api.post("/api/export", body, {quiet: true});
  } catch (err) {
    ctx.ui.toast({kind: "error", title: `Export “${preset.name}” failed`, message: M.errorText(err, body.dest)});
    return {started: false, cancelled: false, error: err};
  }

  // Record the job for Activity / toast Details without caching destination into export settings.
  rememberExportJob({id: res.job_id, dest: body.dest, format: body.format, count: body.ids.length, at: new Date().toISOString()});
  const toast = ctx.ui.job(res.job_id, {
    title: `Export (${preset.name}) to ${baseName(body.dest)}`,
    success: (job) => M.toastLine(job),
    onDone: (job) => {
      toast.update({
        actions: [{
          label: "Details",
          run: () => import("./dialog.js").then((x) => x.openExport(ctx, {attach: job.id})),
        }],
      });
    },
  });
  return {started: true, cancelled: false, jobId: res.job_id, dest: body.dest};
}

// Builds the "Export" submenu entry for photo right-click context menus.
export function exportMenuItem(ctx, {ids = [], openDialog = null, beforeRun = null} = {}) {
  return {
    label: "Export",
    glyph: "upload",
    dataset: {menuAction: "export"},
    submenu: async () => {
      let presets = [];
      try {
        presets = await listExportPresets(ctx.api, {quiet: true});
      } catch {
        presets = [];
      }
      const items = [
        {label: "Export…", glyph: "upload", keys: "Mod+Shift+E", dataset: {exportAction: "dialog"}, run: () => openDialog?.()},
        "-",
      ];
      if (!presets.length) {
        items.push({label: "No saved presets", disabled: true});
      } else {
        for (const p of presets) {
          items.push({
            label: p.name,
            glyph: p.ask_dest ? "folder" : "upload",
            keys: p.ask_dest ? "Ask…" : null,
            dataset: {exportPreset: String(p.id), exportPresetName: p.name},
            run: async () => {
              await beforeRun?.();
              return runExportPreset(ctx, p, {ids});
            },
          });
        }
      }
      return items;
    },
  };
}
