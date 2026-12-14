// modules/export/dialog.js - the Export dialog (WP-D6; docs/API.md 6.6). Opened from Library
// (the selection, or everything the current view shows, sent as `filter`) and from Develop (the
// open photo), with Mod+Shift+E or a toolbar button:
//
//   import("./export/dialog.js").then((x) => x.openExport(ctx, {from: "library", ids, filter, filterCount}));
//
// Three views in one dialog: the form (the fields of 6.6 and nothing more), the progress of a job
// (SSE `job` events through the shell's store, with a poll of GET /api/jobs/{id} when the stream
// is quiet; Cancel asks first), and the result (exported, skipped with reasons, failed with error
// and message, the destination with a copy button). Opening the dialog while an export runs
// shows that export again (after a reload too: the job ids this browser started are kept in
// localStorage); several exports may run at once (API.md 1.8), and the ones not shown are listed
// at the top. What the core can do comes from GET /api/status (core.caps): TIFF is offered only
// when the core reports its exporter. The pure logic is in model.js; the folder chooser in
// folder.js; styles in export.css.
import {el, render, setText, uid} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {progressBar, badge, button, checkbox} from "../../lib/components.js";
import * as M from "./model.js";
import * as N from "./naming.js";
import * as P from "./presets.js";
import {chooseFolder} from "./folder.js";

const CSS = "./static/modules/export/export.css";
const TERMINAL = new Set(["done", "failed", "cancelled"]);

let current = null;        // the open dialog's controller
let lastTarget = null;     // the photos of the last opening (for "New export" after a re-attach)
const toasted = new Set(); // job ids followed by a toast after the dialog closed

// ---- storage ----------------------------------------------------------------------------------------

function load(key, fallback) {
  try { return JSON.parse(localStorage.getItem(key) || "null") ?? fallback; } catch { return fallback; }
}
function save(key, value) {
  try { localStorage.setItem(key, JSON.stringify(value)); } catch { /* private mode: not remembered */ }
}
const loadMine = () => { const v = load(M.JOBS_KEY, []); return Array.isArray(v) ? v : []; };

// ---- entry point -------------------------------------------------------------------------------------

// target: {from: "library"|"develop", ids: [N…], filter: "query string"|null, filterCount: N|null,
// name: "file name" (Develop)}; or {attach: jobId} to show one job. Returns the controller.
export function openExport(ctx, target = {}) {
  if (current) { current.focus(); return current; }
  if (target.ids || target.filter != null) lastTarget = target;
  ctx.css(CSS);
  current = createDialog(ctx, target.attach ? lastTarget : target, target.attach || null);
  return current;
}

export const isOpen = () => !!current;

function createDialog(ctx, target, attachId) {
  const api = ctx.api;
  const store = ctx.store;
  let status = store.get().status;
  let caps = M.capabilities(status);
  let settings = M.normaliseSettings(load(M.SETTINGS_KEY, null));
  let presets = [];
  let activePresetId = null;
  let sampleAssets = null;
  let gpuAvailable = false;
  let home = null;
  let phase = "loading";
  let shownId = null;   // the job shown in the progress or result view
  let follow = null;    // {stop()} of the shown job
  let closed = false;
  const names = new Map(); // asset id -> name, for the result lists

  // ---- skeleton -----------------------------------------------------------------------------------
  const strip = el("div.exp-strip", {hidden: true, role: "group", "aria-label": "Exports running"});
  const view = el("div.exp-view");
  const root = el("div.exp", strip, view);
  const footer = el("div.dialog-footer.exp-footer");
  const d = ctx.ui.dialog({
    title: "Export", body: root, actions: [], size: "md", cls: "exp-dialog",
    keys: [
      {keys: "Mod+Enter", label: "Export, or close when an export is shown", run: () => { primary?.(); }},
      {keys: "Mod+O", label: "Choose the export folder", run: () => { if (phase === "form") browse(); }},
    ],
  });
  d.node.append(footer);
  d.node.dataset.phase = phase;
  const titleNode = d.body.querySelector("h2");
  let primary = null;
  d.result.then(() => onClosed());

  function setTitle(t) { setText(titleNode, t); }
  function setPhase(p) {
    phase = p;
    d.node.dataset.phase = p;
    d.setError("");
  }
  function setFooter(buttons, primaryRun) {
    render(footer, buttons);
    primary = primaryRun;
  }

  // ---- data ---------------------------------------------------------------------------------------
  async function start() {
    render(view, el("p.muted.exp-loading", el("span.spinner"), " Loading…"));
    setFooter([button("Close", () => d.close(), {kind: "primary"})], () => d.close());
    const [st, list, gpu, presetList] = await Promise.all([
      api.get("/api/status", {quiet: true}).catch(() => null),
      api.get("/api/jobs?kind=export&limit=20", {quiet: true}).then((r) => r.jobs).catch(() => []),
      api.get("/api/export/gpu", {quiet: true}).catch(() => null),
      P.listExportPresets(api, {quiet: true}).catch(() => []),
    ]);
    if (closed) return;
    gpuAvailable = gpu?.available === true;
    presets = presetList;
    if (st) status = st;
    caps = M.capabilities(status);
    const live = [...(store.get().jobs?.values?.() || [])];
    const byId = new Map(list.map((j) => [j.id, j]));
    for (const j of live) byId.set(j.id, j);
    const jobs = [...byId.values()];
    if (attachId) {
      let job = byId.get(attachId);
      if (!job) job = await api.get(`/api/jobs/${encodeURIComponent(attachId)}`, {quiet: true}).then((r) => r.job).catch(() => null);
      if (closed) return;
      if (job) return showJob(job);
    }
    const pick = M.pickAttach(loadMine(), jobs);
    if (pick.mode !== "form") return showJob(pick.job);
    showForm();
  }

  // ---- running exports strip ------------------------------------------------------------------------
  function activeExports() {
    return [...(store.get().jobs?.values?.() || [])].filter((j) => j.kind === "export" && M.isActive(j))
      .sort((a, b) => String(b.created_at).localeCompare(String(a.created_at)));
  }
  // Newest first: an id that appears twice (a daemon with fresh STATE reuses ids) is the newer entry.
  const mineById = () => { const m = new Map(); for (const e of loadMine()) if (!m.has(e.id)) m.set(e.id, e); return m; };
  function paintStrip() {
    const others = activeExports().filter((j) => j.id !== shownId || phase === "form");
    strip.hidden = !others.length;
    strip.dataset.count = String(others.length);
    if (!others.length) { render(strip); return; }
    const mine = mineById();
    render(strip, el("span.exp-strip-label", icon("activity"), others.length === 1 ? "An export is running" : `${others.length} exports are running`),
      others.map((j) => button(`${mine.get(j.id)?.dest ? baseName(mine.get(j.id).dest) : j.id} · ${M.progressText(j).split(" · ")[0]}`, () => showJob(j), {kind: "small quiet", cls: "exp-strip-job", title: `Show export ${j.id}`})));
  }
  // Exports not shown that end while the dialog is open get a toast with a way back to them.
  const ended = new Set();
  const offStore = store.select((s) => s.jobs, (jobs) => {
    paintStrip();
    for (const j of jobs?.values?.() || []) {
      if (j.kind !== "export" || !TERMINAL.has(j.state) || ended.has(j.id)) continue;
      ended.add(j.id);
      if (j.id === shownId || !mineById().has(j.id)) continue;
      ctx.ui.toast({kind: j.state === "done" ? "success" : j.state === "failed" ? "error" : "warn", title: `Export ${j.state === "done" ? "finished" : j.state}`, message: M.toastLine(j),
        actions: [{label: "Details", run: () => (current ? current.show(j.id) : openExport(ctx, {attach: j.id}))}]});
    }
  });
  for (const j of store.get().jobs?.values?.() || []) if (TERMINAL.has(j.state)) ended.add(j.id);

  // ---- form ------------------------------------------------------------------------------------------
  const fields = {};
  function fieldRow(key, label, control, {hint = null, cls = "", input = null} = {}) {
    const err = el("p.exp-field-error.error", {role: "alert", id: uid("exp-err"), hidden: true});
    const target_ = input || (/^(INPUT|SELECT|TEXTAREA)$/.test(control.tagName) ? control : null);
    if (target_ && !target_.id) target_.id = uid("exp-f");
    const node = el("div.exp-field", {class: cls || null, dataset: {field: key}},
      target_ ? el("label.field-label", {for: target_.id}, label) : el("span.field-label", label),
      control, hint ? el("small.field-hint", hint) : null, err);
    fields[key] = {node, err, control: target_ || control};
    return node;
  }
  function setFieldError(key, text) {
    const f = fields[key];
    if (!f) return false;
    f.err.textContent = text || "";
    f.err.hidden = !text;
    f.node.classList.toggle("invalid", !!text);
    const target_ = /^(INPUT|SELECT|TEXTAREA)$/.test(f.control.tagName) ? f.control : f.control.querySelector("input, select, button");
    if (target_) {
      if (text) { target_.setAttribute("aria-invalid", "true"); target_.setAttribute("aria-describedby", f.err.id); }
      else { target_.removeAttribute("aria-invalid"); target_.removeAttribute("aria-describedby"); }
    }
    return true;
  }
  const clearErrors = () => { for (const k of Object.keys(fields)) setFieldError(k, ""); d.setError(""); };
  const selectOf = (options, value, {label, disabled = () => false, suffix = () => ""} = {}) => {
    const s = el("select", {"aria-label": label || null});
    for (const o of options) s.append(el("option", {value: o.value, disabled: disabled(o.value)}, o.label + suffix(o.value)));
    s.value = value;
    return s;
  };

  let scopeValue = null;
  let form = null;
  function showForm() {
    stopFollow();
    shownId = null;
    setPhase("form");
    for (const k of Object.keys(fields)) delete fields[k];
    settings = M.fitSettings(settings, caps);
    const t = target || {};
    const ids = t.ids || [];
    const hasFilter = t.from === "library" && (t.filter != null || Array.isArray(t.viewIds));
    scopeValue = ids.length ? "ids" : hasFilter ? "filter" : "ids";

    // photos
    let scopeControl;
    if (t.from === "library") {
      const radio = (value, text, disabled) => {
        const input = el("input", {type: "radio", name: "exp-scope", value, disabled});
        input.checked = scopeValue === value;
        input.addEventListener("change", () => { if (input.checked) { scopeValue = value; paintTitle(); setFieldError("scope", ""); } });
        return el("label.check.exp-radio", {class: disabled ? "disabled" : null}, input, el("span", text));
      };
      scopeControl = el("div.exp-scope", {role: "radiogroup", "aria-label": "Photos to export"},
        radio("ids", ids.length ? `The ${ids.length === 1 ? "selected photo" : `${ids.length.toLocaleString("en-US")} selected photos`}` : "Selected photos (nothing is selected)", !ids.length),
        hasFilter ? radio("filter", `Everything the current view shows: ${t.filterCount == null ? "all its" : t.filterCount.toLocaleString("en-US")} ${t.filterCount === 1 ? "photo" : "photos"}`, false) : null);
    } else {
      scopeControl = el("p.exp-scope-one", ids.length > 1
        ? `The ${ids.length.toLocaleString("en-US")} selected photos`
        : ids.length ? (t.name ? `This photo: ${t.name}` : `Photo ${ids[0]}`) : "No photo is open.");
    }

    // destination
    const askDest = checkbox("Ask for destination folder every time", {checked: settings.ask_dest === true});
    askDest.classList.add("exp-ask-dest");
    const destInput = el("input.exp-dest", {type: "text", spellcheck: "false", autocomplete: "off", placeholder: "/home/me/Pictures/export"});
    destInput.value = settings.ask_dest ? "" : settings.dest;
    const browseBtn = button("Choose…", () => browse(), {kind: "small", glyph: "folder", keys: "Mod+O", title: "Choose the folder"});
    const destRow = el("div.exp-dest-row", destInput, browseBtn);
    const destWrap = el("div.exp-dest-wrap", destRow, askDest);
    destInput.addEventListener("input", () => setFieldError("dest", ""));
    destInput.addEventListener("keydown", (e) => { if (e.key === "Enter" && !e.isComposing) { e.preventDefault(); submit(); } });

    // presets
    const presetSel = el("select.exp-preset-select", {"aria-label": "Export preset"});
    const savePresetBtn = button("Save new…", () => savePresetAs(), {kind: "small", cls: "exp-preset-save", title: "Save current export options as a named preset"});
    const updatePresetBtn = button("Update", () => updateSelectedPreset(), {kind: "small", cls: "exp-preset-update", title: "Update the selected preset with current options"});
    const deletePresetBtn = button("Remove", () => removeSelectedPreset(), {kind: "small destructive", cls: "exp-preset-delete", title: "Remove the selected preset"});
    const presetRow = el("div.exp-preset-row", presetSel, savePresetBtn, updatePresetBtn, deletePresetBtn);

    // naming (Lightroom-like tokens + live preview)
    const namingInit = N.normaliseNaming(settings.naming);
    const tmplInput = el("input.exp-naming-template", {type: "text", spellcheck: "false", autocomplete: "off", placeholder: "{original}"});
    tmplInput.value = namingInit.template;
    const tokenBar = el("div.exp-tokens", {role: "group", "aria-label": "Insert naming tokens"},
      N.NAMING_TOKENS.map((tk) => button(`+ ${tk.label}`, () => {
        const res = N.insertToken(tmplInput.value, tk.token, tmplInput.selectionStart, tmplInput.selectionEnd);
        tmplInput.value = res.value;
        tmplInput.focus();
        try { tmplInput.setSelectionRange(res.caret, res.caret); } catch { /* ignore */ }
        setFieldError("naming", "");
        paintNamingPreview();
      }, {kind: "small quiet", cls: "exp-token-btn", title: `${tk.hint} (${tk.token})`})));
    const customInput = el("input.exp-naming-custom", {type: "text", spellcheck: "false", autocomplete: "off", placeholder: "e.g. Kyoto"});
    customInput.value = namingInit.custom_text;
    const seqStartInput = el("input.exp-naming-seq-start", {type: "number", min: "1", max: "999999", step: "1", inputmode: "numeric"});
    seqStartInput.value = String(namingInit.seq_start);
    const seqPadSel = selectOf([1, 2, 3, 4, 5, 6].map((d) => ({value: String(d), label: `${d} (${"1".padStart(d, "0")})`})), String(namingInit.seq_pad), {label: "Sequence digits"});
    seqPadSel.classList.add("exp-naming-seq-pad");
    const namingPreview = el("div.exp-naming-preview", {"aria-live": "polite"});
    const namingControls = el("div.exp-naming-stack",
      tmplInput,
      tokenBar,
      el("div.exp-naming-grid",
        fieldRow("custom_text", "Custom text", customInput),
        fieldRow("seq_start", "Start #", seqStartInput),
        fieldRow("seq_pad", "Digits", seqPadSel)),
      namingPreview);

    // format and JPEG options
    const unavailable = (v) => !M.formatAvailable(caps, v);
    const formatSel = selectOf(M.FORMATS, settings.format, {disabled: unavailable, suffix: (v) => (unavailable(v) ? " (not available yet)" : "")});
    const quality = el("input.exp-quality", {type: "number", min: "1", max: "100", step: "1", inputmode: "numeric"});
    quality.value = String(settings.quality);
    const qualityRange = el("input.exp-quality-range", {type: "range", min: "1", max: "100", step: "1", "aria-label": "JPEG quality slider", tabindex: "-1"});
    qualityRange.value = String(settings.quality);
    quality.addEventListener("input", () => { setFieldError("quality", ""); const n = M.parseIntField(quality.value); if (n >= 1 && n <= 100) qualityRange.value = String(n); });
    qualityRange.addEventListener("input", () => { quality.value = qualityRange.value; setFieldError("quality", ""); });
    const subSel = selectOf(M.SUBSAMPLING, settings.subsampling);
    const jpegBox = el("div.exp-grid.exp-jpeg",
      fieldRow("quality", "JPEG quality", quality, {hint: "1 to 100"}),
      el("div.exp-quality-slider", qualityRange),
      fieldRow("subsampling", "Chroma subsampling", subSel));

    // size
    const sizeSel = selectOf(M.SIZES, settings.size);
    const longEdge = el("input.exp-long-edge", {type: "number", min: "16", max: "65535", step: "1", inputmode: "numeric"});
    longEdge.value = String(settings.long_edge);
    longEdge.addEventListener("input", () => setFieldError("long_edge", ""));

    const csSel = selectOf(M.COLORSPACES, settings.colorspace);
    const sharpenSel = selectOf(M.SHARPEN, settings.sharpen);
    const metaSel = selectOf(M.METADATA, settings.metadata);
    const conflictSel = selectOf(M.CONFLICTS, settings.on_conflict);
    const fallbackHint = caps.exporter ? null : "Not applied by this build of the core.";

    const note = caps.note ? el("div.notice.exp-caps", {dataset: {exporter: String(caps.exporter)}}, icon("info"), el("span", caps.note)) : null;
    const gpu = checkbox("Use GPU acceleration", {checked: gpuAvailable && settings.gpu});
    gpu.input.disabled = !gpuAvailable;
    const gpuHint = el("small.muted", {id: uid("gpu-hint")}, gpuAvailable
      ? "Accelerates supported lens corrections. Uncheck for CPU only."
      : "GPU acceleration is unavailable. Exports will use the CPU.");
    gpu.input.setAttribute("aria-describedby", gpuHint.id);
    const gpuRow = el("div.exp-gpu", gpu, gpuHint);
    const keepCamera = checkbox("Copy unedited Leica Q2 JPEGs without recompressing", {checked: !settings.reencode});
    const cameraRow = el("div.exp-camera", keepCamera,
      el("small.muted", "When no crop or rotation is needed, keep the camera JPEG as stored, including its own metadata. Quality and subsampling apply only to rendered photos."));
    form = {
      presetSel, updatePresetBtn, deletePresetBtn,
      askDest, browseBtn, gpu, keepCamera, destInput, formatSel, quality, qualityRange, subSel, sizeSel, longEdge, csSel, sharpenSel, metaSel, conflictSel, jpegBox,
      tmplInput, customInput, seqStartInput, seqPadSel, namingPreview,
    };

    const paintDestMode = () => {
      const ask = askDest.input.checked;
      destInput.disabled = ask;
      browseBtn.disabled = ask;
      if (ask) {
        destInput.value = "";
        destInput.placeholder = "Will ask for an external folder every time you export";
        setFieldError("dest", "");
      } else {
        destInput.placeholder = "/home/me/Pictures/export";
      }
    };
    const paintNamingPreview = () => {
      const ext = formatSel.value === "jpeg" ? ".jpg" : ".tif";
      const curNaming = readNaming();
      const samples = sampleAssets || (t.name ? [{name: t.name, captured_at: ""}] : null);
      const pv = N.previewFilenames(curNaming, samples, ext);
      if (pv.error) {
        namingPreview.classList.add("invalid");
        render(namingPreview, el("span.error", pv.error));
      } else {
        namingPreview.classList.remove("invalid");
        render(namingPreview, el("span.muted", "Preview: "), el("code.exp-preview-names", pv.names.join(", ")));
      }
    };
    const paintPresets = () => {
      presetSel.replaceChildren(el("option", {value: ""}, "— Saved presets —"));
      for (const p of presets) {
        presetSel.append(el("option", {value: String(p.id)}, p.ask_dest ? `${p.name} (ask folder)` : p.name));
      }
      if (activePresetId != null && !presets.some((p) => p.id === activePresetId)) activePresetId = null;
      presetSel.value = activePresetId != null ? String(activePresetId) : "";
      updatePresetBtn.disabled = activePresetId == null;
      deletePresetBtn.disabled = activePresetId == null;
    };
    const applyPresetToForm = (p) => {
      const s = M.fitSettings(P.presetToFormSettings(p), caps);
      askDest.input.checked = s.ask_dest === true;
      destInput.value = s.ask_dest ? "" : s.dest;
      formatSel.value = s.format;
      quality.value = String(s.quality);
      qualityRange.value = String(s.quality);
      subSel.value = s.subsampling;
      gpu.input.checked = gpuAvailable && s.gpu;
      keepCamera.input.checked = !s.reencode;
      sizeSel.value = s.size;
      longEdge.value = String(s.long_edge);
      csSel.value = s.colorspace;
      sharpenSel.value = s.sharpen;
      metaSel.value = s.metadata;
      conflictSel.value = s.on_conflict;
      const nm = N.normaliseNaming(s.naming);
      tmplInput.value = nm.template;
      customInput.value = nm.custom_text;
      seqStartInput.value = String(nm.seq_start);
      seqPadSel.value = String(nm.seq_pad);
      clearErrors();
      paintDestMode();
      paintDeps();
      paintNamingPreview();
    };
    form.paintPresets = paintPresets;
    form.paintNamingPreview = paintNamingPreview;
    form.applyPresetToForm = applyPresetToForm;

    presetSel.addEventListener("change", () => {
      const id = presetSel.value ? Number(presetSel.value) : null;
      activePresetId = id;
      updatePresetBtn.disabled = id == null;
      deletePresetBtn.disabled = id == null;
      if (id != null) {
        const p = presets.find((x) => x.id === id);
        if (p) applyPresetToForm(p);
      }
    });
    askDest.input.addEventListener("change", paintDestMode);
    tmplInput.addEventListener("input", () => { setFieldError("naming", ""); setFieldError("custom_text", ""); paintNamingPreview(); });
    customInput.addEventListener("input", () => { setFieldError("custom_text", ""); setFieldError("naming", ""); paintNamingPreview(); });
    seqStartInput.addEventListener("input", () => { setFieldError("seq_start", ""); paintNamingPreview(); });
    seqPadSel.addEventListener("change", () => { setFieldError("seq_pad", ""); paintNamingPreview(); });

    const paintDeps = () => {
      const jpeg = formatSel.value === "jpeg";
      jpegBox.hidden = !jpeg;
      gpuRow.hidden = !jpeg;
      cameraRow.hidden = !jpeg || sizeSel.value !== "full" || metaSel.value !== "all" || sharpenSel.value === "print";
      longEdge.disabled = sizeSel.value !== "long_edge";
      fields.long_edge.node.classList.toggle("disabled", longEdge.disabled);
      if (longEdge.disabled) setFieldError("long_edge", "");
    };
    metaSel.addEventListener("change", paintDeps);
    sharpenSel.addEventListener("change", paintDeps);
    formatSel.addEventListener("change", () => { setFieldError("format", ""); paintDeps(); paintNamingPreview(); });
    sizeSel.addEventListener("change", () => { paintDeps(); if (!longEdge.disabled) longEdge.focus(); });

    render(view, el("div.exp-form",
      fieldRow("preset", "Preset", presetRow, {input: presetSel}),
      fieldRow("scope", "Photos", scopeControl),
      fieldRow("dest", "Export to folder", destWrap, {input: destInput, hint: "Created if it does not exist. Not inside a storage folder, STATE or the cache."}),
      note,
      fieldRow("naming", "File naming", namingControls, {input: tmplInput}),
      el("div.exp-grid",
        fieldRow("format", "Format", formatSel),
        fieldRow("colorspace", "Colour space", csSel)),
      jpegBox, gpuRow, cameraRow,
      el("div.exp-grid",
        fieldRow("size", "Size", sizeSel),
        fieldRow("long_edge", "Long edge (px)", longEdge, {hint: "16 to 65535; never enlarges"})),
      el("div.exp-grid",
        fieldRow("sharpen", "Output sharpening", sharpenSel, {hint: fallbackHint}),
        fieldRow("metadata", "Metadata (EXIF)", metaSel, {hint: fallbackHint})),
      fieldRow("on_conflict", "If the file exists", conflictSel)));
    paintPresets();
    paintDestMode();
    paintDeps();
    paintNamingPreview();
    paintTitle();
    paintStrip();
    setFooter([
      button("Cancel", () => d.close()),
      button("Export", () => submit(), {kind: "primary", glyph: "upload", keys: "Mod+Enter", cls: "exp-go"}),
    ], () => submit());
    if (!askDest.input.checked) {
      destInput.focus();
      destInput.select();
    } else {
      presetSel.focus();
    }
    loadPreviewSamples(ids);
  }

  async function loadPreviewSamples(ids) {
    const want = (ids || []).slice(0, 2);
    if (!want.length || sampleAssets) return;
    try {
      const r = await api.post("/api/assets/batch", {ids: want}, {quiet: true});
      if (closed || phase !== "form") return;
      if (Array.isArray(r?.items) && r.items.length) {
        sampleAssets = r.items.map((a) => ({name: a.name, captured_at: a.captured_at || "", imported_at: a.imported_at || ""}));
        form?.paintNamingPreview?.();
      }
    } catch { /* sample fallback stays */ }
  }

  function readNaming() {
    return {
      template: form.tmplInput.value,
      custom_text: form.customInput.value,
      seq_start: M.parseIntField(form.seqStartInput.value),
      seq_pad: M.parseIntField(form.seqPadSel.value),
    };
  }

  function paintTitle() {
    const t = target || {};
    const n = scopeValue === "filter" ? t.filterCount : t.ids?.length;
    setTitle(n == null ? "Export photos" : `Export ${n.toLocaleString("en-US")} ${n === 1 ? "photo" : "photos"}`);
  }

  function readForm() {
    const askDest = form.askDest.input.checked;
    const naming = readNaming();
    return {
      ask_dest: askDest,
      gpu: gpuAvailable ? form.gpu.input.checked : settings.gpu, reencode: !form.keepCamera.input.checked,
      dest: askDest ? "" : form.destInput.value.trim(), format: form.formatSel.value, quality: M.parseIntField(form.quality.value),
      subsampling: form.subSel.value, size: form.sizeSel.value, long_edge: M.parseIntField(form.longEdge.value),
      colorspace: form.csSel.value, sharpen: form.sharpenSel.value, metadata: form.metaSel.value, on_conflict: form.conflictSel.value,
      naming,
    };
  }

  async function validateFormForPreset(s) {
    if (!s.ask_dest && s.dest.startsWith("~") && home == null) {
      home = await api.get("/api/fs/list", {quiet: true}).then((r) => r.path).catch(() => null);
    }
    const errors = M.validate(s, {caps, status, home, target: null, requireDest: !s.ask_dest});
    const keys = Object.keys(errors);
    if (keys.length) {
      for (const k of keys) setFieldError(k, errors[k]);
      const first = ["dest", "naming", "custom_text", "seq_start", "seq_pad", "format", "quality", "long_edge"].find((k) => errors[k]);
      (fields[first]?.control?.querySelector?.("input:not([disabled])") || fields[first]?.control)?.focus?.();
      return false;
    }
    return true;
  }

  async function refreshPresets(selectId = activePresetId) {
    presets = await P.listExportPresets(api, {quiet: true}).catch(() => presets);
    if (closed || phase !== "form") return;
    activePresetId = selectId;
    form?.paintPresets?.();
  }

  async function savePresetAs() {
    if (phase !== "form") return;
    clearErrors();
    const s = readForm();
    if (!(await validateFormForPreset(s))) return;
    let saved = null;
    const name = await ctx.ui.prompt({
      title: "Save export preset",
      label: "Preset name",
      message: s.ask_dest
        ? "Saves export options and naming. Will ask for an external folder every time."
        : "Saves export options, naming and destination folder (photos are not saved).",
      confirmLabel: "Save preset",
      validate: (v) => P.validatePresetName(v),
      submit: async (v) => {
        const payload = P.formSettingsToPresetPayload(v, s, {home});
        saved = await P.saveExportPreset(api, payload);
      },
    });
    if (name == null || closed) return;
    await refreshPresets(saved?.id ?? activePresetId);
    ctx.ui.toast({kind: "success", id: "exp-preset", title: `Saved export preset “${saved?.name || name.trim()}”`, timeout: 2200});
  }

  async function updateSelectedPreset() {
    if (phase !== "form" || activePresetId == null) return;
    const cur = presets.find((p) => p.id === activePresetId);
    if (!cur) return;
    clearErrors();
    const s = readForm();
    if (!(await validateFormForPreset(s))) return;
    try {
      const payload = P.formSettingsToPresetPayload(cur.name, s, {id: cur.id, home});
      const updated = await P.saveExportPreset(api, payload);
      if (closed) return;
      await refreshPresets(updated.id);
      ctx.ui.toast({kind: "success", id: "exp-preset", title: `Updated export preset “${updated.name}”`, timeout: 2200});
    } catch (err) {
      if (closed) return;
      const field = M.errorField(err);
      const text = M.errorText(err, s.dest);
      if (!(field && setFieldError(field, text))) d.setError(text);
    }
  }

  async function removeSelectedPreset() {
    if (phase !== "form" || activePresetId == null) return;
    const cur = presets.find((p) => p.id === activePresetId);
    if (!cur) return;
    const ok = await ctx.ui.confirm({
      title: "Remove export preset?",
      message: `“${cur.name}” will be removed. Exported files and photos are not affected.`,
      confirmLabel: "Remove",
      destructive: true,
    });
    if (!ok || closed) return;
    try {
      await P.deleteExportPreset(api, cur.id);
      if (closed) return;
      await refreshPresets(null);
      ctx.ui.toast({kind: "info", id: "exp-preset", title: `Removed export preset “${cur.name}”`, timeout: 2200});
    } catch (err) {
      if (!closed) d.setError(M.errorText(err));
    }
  }

  function currentTarget() {
    const t = target || {};
    if (scopeValue === "filter") {
      if (Array.isArray(t.viewIds)) return {scope: "ids", ids: t.viewIds};
      return {scope: "filter", filter: t.filter, count: t.filterCount};
    }
    return {scope: "ids", ids: t.ids || []};
  }

  async function browse() {
    if (phase !== "form" || form?.askDest?.input?.checked) return;
    const typed = M.tidyDest(form.destInput.value, home);
    const path = await chooseFolder(ctx, {start: typed, status});
    if (closed || phase !== "form") return;
    if (path) { form.destInput.value = path; setFieldError("dest", ""); }
    form.destInput.focus();
  }

  let submitting = false;
  async function submit() {
    if (phase !== "form" || submitting) return;
    clearErrors();
    const s = readForm();
    if (!s.ask_dest && s.dest.startsWith("~") && home == null) {
      home = await api.get("/api/fs/list", {quiet: true}).then((r) => r.path).catch(() => null);
    }
    const tgt = currentTarget();
    const errors = M.validate(s, {caps, status, home, target: tgt, requireDest: !s.ask_dest});
    const keys = Object.keys(errors);
    if (keys.length) {
      for (const k of keys) setFieldError(k, errors[k]);
      const first = ["scope", "dest", "naming", "custom_text", "seq_start", "seq_pad", "format", "quality", "long_edge"].find((k) => errors[k]);
      (fields[first]?.control?.querySelector?.("input:not([disabled])") || fields[first]?.control)?.focus?.();
      return;
    }
    let chosenDest = null;
    if (s.ask_dest) {
      // Never cache or pre-fill a previous destination when ask_dest is enabled.
      chosenDest = await chooseFolder(ctx, {start: null, status, title: "Choose the export folder"});
      if (!chosenDest || closed || phase !== "form") return;
    }
    const body = M.buildRequest(tgt, s, {home, dest: chosenDest});
    if (!gpuAvailable && body.format === "jpeg") body.gpu = false;
    submitting = true;
    d.setBusy(true);
    for (const b of footer.querySelectorAll("button")) b.disabled = true;
    try {
      const r = await api.post("/api/export", body, {quiet: true});
      const remembered = s.ask_dest ? {...s, dest: ""} : {...s, dest: body.dest};
      if (N.isDefaultNaming(remembered.naming)) delete remembered.naming;
      if (!remembered.ask_dest) delete remembered.ask_dest;
      settings = M.normaliseSettings(remembered);
      save(M.SETTINGS_KEY, remembered);
      save(M.JOBS_KEY, M.rememberJob(loadMine(), {id: r.job_id, dest: body.dest, format: body.format, count: tgt.scope === "filter" ? tgt.count ?? null : body.ids.length, at: new Date().toISOString()}));
      if (closed) return;
      const known = store.get().jobs?.get?.(r.job_id);
      showJob(known || {id: r.job_id, kind: "export", state: "queued", progress: {done: 0, total: 0, unit: "assets", message: ""}, created_at: new Date().toISOString(), finished_at: null, error: null, result: null});
    } catch (err) {
      if (closed) return;
      const field = M.errorField(err);
      const text = M.errorText(err, body.dest);
      if (!(field && setFieldError(field, text))) d.setError(text);
      const f = fields[field];
      (f?.control?.querySelector?.("input:not([disabled])") || f?.control)?.focus?.();
    } finally {
      submitting = false;
      if (!closed) {
        d.setBusy(false);
        for (const b of footer.querySelectorAll("button")) b.disabled = false;
      }
    }
  }

  // ---- following a job -----------------------------------------------------------------------------
  function stopFollow() { follow?.stop(); follow = null; }
  function followJob(id, onUpdate) {
    let last = null;
    let lastAt = Date.now();
    let timer = 0;
    let stopped = false;
    const take = (job) => {
      if (!job || stopped) return;
      lastAt = Date.now();
      if (last && last.state === job.state && JSON.stringify(last.progress) === JSON.stringify(job.progress) && JSON.stringify(last.result) === JSON.stringify(job.result)) return;
      last = job;
      onUpdate(job);
      if (TERMINAL.has(job.state)) stop();
    };
    const off = store.select((s) => s.jobs?.get?.(id), take);
    const poll = async () => {
      if (stopped) return;
      if (Date.now() - lastAt >= 1500) {
        try { take((await api.get(`/api/jobs/${encodeURIComponent(id)}`, {quiet: true})).job); } catch { /* keep trying */ }
      }
      if (!stopped) timer = setTimeout(poll, 1500);
    };
    function stop() { if (stopped) return; stopped = true; clearTimeout(timer); off(); }
    timer = setTimeout(poll, 1500);
    take(store.get().jobs?.get?.(id));
    return {stop};
  }

  function showJob(job) {
    stopFollow();
    shownId = job.id;
    if (TERMINAL.has(job.state)) { showResult(job); return; }
    showProgress(job);
    follow = followJob(job.id, (j) => { if (shownId !== j.id) return; if (TERMINAL.has(j.state)) showResult(j); else paintProgress(j); });
  }

  // ---- progress -------------------------------------------------------------------------------------
  let prog = null;
  function showProgress(job) {
    setPhase("progress");
    const mine = mineById().get(job.id);
    const bar = progressBar({label: "Export progress"});
    const text = el("p.exp-progress-text", {"aria-live": "polite"});
    const state = badge(job.state, "attention");
    const head = mine
      ? el("p.exp-progress-head", `${mine.count != null ? `${mine.count.toLocaleString("en-US")} ${mine.count === 1 ? "photo" : "photos"}` : "Photos"} as ${formatName(mine.format)} to `, el("code.exp-path", mine.dest))
      : el("p.exp-progress-head", "An export started elsewhere (another tab or client). The destination shows when it ends.");
    const cancelBtn = button("Cancel export…", () => askCancel(job.id), {kind: "small destructive", glyph: "stop", cls: "exp-cancel"});
    prog = {bar, text, state, cancelBtn, id: job.id};
    render(view, el("div.exp-progress", {dataset: {job: job.id}}, el("div.exp-progress-top", state, el("span.muted.exp-jobid", job.id), el("span.exp-spacer"), cancelBtn), head, bar, text));
    setTitle("Exporting");
    setFooter([
      button("New export…", () => showForm(), {cls: "exp-new", disabled: !target}),
      button("Close", () => d.close(), {kind: "primary", keys: "Mod+Enter", title: "Close; the export goes on"}),
    ], () => d.close());
    paintProgress(job);
    paintStrip();
  }
  function paintProgress(job) {
    if (!prog || prog.id !== job.id) return;
    prog.bar.set({done: job.progress?.done, total: job.progress?.total});
    setText(prog.text, M.progressText(job));
    prog.state.textContent = prog.cancelling ? "cancelling" : job.state;
    view.firstElementChild.dataset.state = job.state;
    view.firstElementChild.dataset.done = String(job.progress?.done ?? 0);
  }
  async function askCancel(id) {
    const mine = mineById().get(id);
    const ok = await ctx.ui.confirm({
      title: "Cancel the export?",
      message: `Files already written stay${mine?.dest ? ` in ${mine.dest}` : ""}; the photos not exported yet are left out.`,
      confirmLabel: "Cancel export", cancelLabel: "Keep exporting", destructive: true,
    });
    if (!ok || closed) return;
    try {
      await api.cancelJob(id);
      if (prog?.id === id) { prog.cancelling = true; prog.cancelBtn.disabled = true; prog.state.textContent = "cancelling"; }
    } catch (err) {
      if (err?.code !== "job_finished") d.setError(M.errorText(err));
    }
  }

  // ---- result ------------------------------------------------------------------------------------------
  function showResult(job) {
    stopFollow();
    prog = null;
    shownId = job.id;
    setPhase("result");
    save(M.JOBS_KEY, M.markSeen(loadMine(), job.id));
    const s = M.summarise(job);
    const mine = mineById().get(job.id);
    const dest = s.dest || mine?.dest || null;
    setTitle(job.state === "done" ? "Export finished" : job.state === "cancelled" ? "Export cancelled" : "Export failed");
    const copyBtn = dest ? button("Copy", () => copyPath(dest, copyBtn), {kind: "small", glyph: "copy", cls: "exp-copy", title: "Copy the folder path"}) : null;
    const counts = el("ul.exp-counts",
      el("li", {dataset: {kind: "exported"}}, el("strong", s.exported.toLocaleString("en-US")), " exported"),
      el("li", {dataset: {kind: "skipped"}}, el("strong", s.skippedCount.toLocaleString("en-US")), " skipped"),
      el("li", {dataset: {kind: "failed"}}, el("strong", s.failedCount.toLocaleString("en-US")), " failed"),
      s.total != null ? el("li.muted", `of ${s.total.toLocaleString("en-US")}`) : null);
    const groups = [
      ...s.skipped.map((g) => issueGroup("skipped", g, (it) => null)),
      ...s.failed.map((g) => issueGroup("failed", g, (it) => it.message)),
    ];
    const files = s.files.length ? el("details.exp-files", el("summary", `Files written (${s.exported.toLocaleString("en-US")})`),
      el("ul.exp-filelist", s.files.map((f) => el("li", f))),
      s.filesTruncated ? el("p.muted", `The first ${s.files.length.toLocaleString("en-US")} names are listed.`) : null) : null;
    render(view, el("div.exp-result", {dataset: {job: job.id, state: job.state, exported: String(s.exported), skipped: String(s.skippedCount), failed: String(s.failedCount)}},
      el("div.exp-result-head", badge(job.state, s.tone), el("strong.exp-result-title", s.title)),
      s.error ? el("p.notice.error.exp-job-error", `${s.error.message} (${s.error.error})`) : null,
      s.partial && job.state !== "done" ? el("p.muted", "The files written before the export ended stay in the folder.") : null,
      dest ? el("div.exp-dest-out", el("span.field-label", "Folder"), el("code.exp-path", {tabindex: "0"}, dest), copyBtn) : null,
      counts, job.result?.elapsed_ms != null ? el("div.exp-performance", M.performanceLine(job.result)) : null,
      groups, files));
    loadNames([...(job.result?.skipped || []), ...(job.result?.failed || [])].map((x) => x.id));
    setFooter([
      button("Activity log", () => { d.close(); ctx.navigate("#settings/activity"); }, {kind: "quiet", glyph: "activity"}),
      button("New export…", () => showForm(), {cls: "exp-new", disabled: !target}),
      button("Close", () => d.close(), {kind: "primary", keys: "Mod+Enter"}),
    ], () => d.close());
    footer.querySelector("button.primary")?.focus();
    paintStrip();
  }

  function issueGroup(kind, g, detail) {
    const list = el("ul.exp-issue-items");
    const items = g.items.slice(0, 200);
    for (const it of items) {
      const nameNode = el("span.exp-issue-name", {dataset: {id: String(it.id)}}, names.get(it.id) || `Photo ${it.id}`);
      const msg = detail(it);
      list.append(el("li", nameNode, msg ? el("span.muted", ` · ${msg}`) : null));
    }
    if (g.items.length > items.length) list.append(el("li.muted", `… and ${(g.items.length - items.length).toLocaleString("en-US")} more`));
    return el("details.exp-issue", {class: kind, dataset: {kind, code: g.code}, open: g.items.length <= 5},
      el("summary", el("strong", `${g.count.toLocaleString("en-US")} ${kind}`), ` · ${g.text} `, el("code", g.code)), list);
  }

  async function loadNames(ids) {
    const want = [...new Set(ids)].filter((id) => !names.has(id)).slice(0, 1000);
    if (!want.length) return;
    try {
      const r = await api.post("/api/assets/batch", {ids: want}, {quiet: true});
      for (const a of r.items || []) names.set(a.id, a.name);
    } catch { return; }
    if (closed) return;
    for (const n of view.querySelectorAll(".exp-issue-name")) {
      const name = names.get(Number(n.dataset.id));
      if (name) n.textContent = name;
    }
  }

  async function copyPath(text, btn) {
    let ok = false;
    try { await navigator.clipboard.writeText(text); ok = true; } catch { /* no permission: select it instead */ }
    if (closed) return;
    const code = view.querySelector(".exp-dest-out .exp-path");
    if (!ok && code) {
      const range = document.createRange();
      range.selectNodeContents(code);
      const sel = getSelection();
      sel.removeAllRanges();
      sel.addRange(range);
      code.focus();
    }
    btn.dataset.copied = ok ? "1" : "0";
    btn.querySelector("span").textContent = ok ? "Copied" : "Selected: press Ctrl+C";
    setTimeout(() => { if (btn.isConnected) btn.querySelector("span").textContent = "Copy"; }, 2000);
  }

  // ---- closing ---------------------------------------------------------------------------------------
  function onClosed() {
    closed = true;
    stopFollow();
    offStore();
    current = null;
    // Exports of this browser that still run are followed by a toast, with a way back here.
    const mine = mineById();
    for (const j of activeExports()) {
      if (!mine.has(j.id) || toasted.has(j.id)) continue;
      toasted.add(j.id);
      const t = ctx.ui.job(j.id, {
        title: `Export to ${baseName(mine.get(j.id).dest)}`, success: (job) => M.toastLine(job),
        onDone: (job) => {
          toasted.delete(j.id);
          t.update({actions: [{label: "Details", run: () => openExport(ctx, {attach: job.id})}]});
        },
      });
    }
  }

  start().catch((err) => { console.error("export dialog failed", err); d.setError(M.errorText(err)); });

  return {
    node: d.node,
    focus() { (d.node.querySelector("[autofocus]") || footer.querySelector("button.primary") || d.node).focus?.(); },
    show(id) {
      const j = store.get().jobs?.get?.(id);
      if (j) showJob(j); else api.get(`/api/jobs/${encodeURIComponent(id)}`, {quiet: true}).then((r) => showJob(r.job)).catch(() => {});
    },
    close: () => d.close(),
    get phase() { return phase; },
    get shown() { return shownId; },
  };
}

const formatName = (f) => (f === "jpeg" ? "JPEG" : f === "tiff8" ? "8-bit TIFF" : f === "tiff16" ? "16-bit TIFF" : String(f || "files"));
const baseName = (p) => (p ? (p === "/" ? "/" : p.slice(p.lastIndexOf("/") + 1)) : "");
