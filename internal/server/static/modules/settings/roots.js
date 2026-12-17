// modules/settings/roots.js - the three storage folders (API.md 8.1): the path of each role with
// its live state, a check of the typed path before saving (GET /api/fs/list: does it exist, is it
// a folder), the probe results (what was checked, what failed, the speeds), and Save
// (PUT /api/storage/roots). The first save creates the library.
//
// The probe writes files, so the contract runs it only on a configured root that is online
// (API.md 8.1, decision 24): PUT starts one for each root it adds or changes and the results show
// here as they arrive; "Probe" runs it again on demand. Errors land on the field of the role they
// name; a folder without a marker is written only after the owner confirms it is really mounted.
import {el, setText, render} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {button, badge, textInput} from "../../lib/components.js";
import {bytes, plural, stamp, ago} from "../../lib/format.js";
import * as M from "../storage/model.js";
import {followJob, jobPanel, confirmExplicit, errorText, notice, rootBadge, ROLE_TITLE, debounce} from "../storage/shared.js";
import {formField} from "../storage/form.js";
import {openFolderPicker} from "./picker.js";

const ROLE_HINT = {
  working: "Every photo is stored here first (the working tier).",
  picked: "Picked photos move here (the picked tier).",
  backup: "Catalog snapshots are written here.",
  previews: "Optional. Dedicated okdisk:// share (or local folder) for disposable derived previews. Not part of backups or tier moves; leave blank to disable.",
};
const REASON_TEXT = {
  not_absolute: "Use an absolute path or okdisk://host/Share.",
  not_found: "Folder not found or storage unavailable.",
  not_dir: "This is not a folder.",
  not_writable: "This folder is not writable.",
  overlap: "Storage folders must be different, and none may contain another.",
  inside_state: "A storage folder cannot be inside STATE or CACHE, or contain them.",
};

export function createRootsForm(ctx, {roots, keys = {}, onConfigSaved = null}) {
  const rows = new Map(); // role -> {node, input, field, precheck, probe, probeBtn, panel}
  const status = el("span.st-form-status.muted");
  const messages = el("div.st-roots-messages");
  const saveOnlyBtn = button("Save storage folders only", () => save({configOnly: true}), {kind: "primary", glyph: "folder", cls: "st-save-roots-only"});
  const saveBtn = button("Save folders", () => save({configOnly: false}), {kind: "primary", glyph: "check", keys: keys.save || null, cls: "st-save-roots"});
  const probeAll = button("Probe all", () => probe(null), {glyph: "refresh", keys: keys.probe || null, cls: "st-probe-all"});
  const list = el("div.st-rootform");
  const node = el("div.card.st-roots-form",
    el("div.card-head", el("h2", "Storage folders"), el("p", "Working, Picked and Backup are required; Previews is an optional fourth folder for dedicated okdisk:// (or local) storage of disposable derived pictures, separate from backups and tier moves. Configured folders must be different, and none may contain another. Mix local folders with existing OKDisk shares, e.g. okdisk://nas:8773/Photos/picked (port optional). Use only on a trusted LAN: direct HTTP has no authentication or encryption.")),
    el("div.inset.st-form", messages, list, el("div.st-form-foot", saveOnlyBtn, saveBtn, probeAll, status)));
  const probeJobs = new Map(); // role -> job id
  let buildJobId = null;
  let buildStarting = false;

  const placeholderFor = (role) => (
    role === "working" ? "/path/to/photos"
      : role === "picked" ? "/path/to/photos-picked"
        : role === "backup" ? "/path/to/okphotos-backup"
          : "okdisk://nas:8773/Photos/previews (optional)"
  );

  for (const role of M.ROLES) {
    const optional = role === "previews";
    const input = textInput({placeholder: placeholderFor(role), label: `${ROLE_TITLE[role]} folder${optional ? " (optional)" : ""}`});
    input.dataset.role = role;
    const browseBtn = button("Browse…", async () => {
      const picked = await openFolderPicker(ctx, {
        title: `Choose ${ROLE_TITLE[role]} folder`,
        initialPath: input.value.trim(),
        note: "Pick a local folder. To use an OKDisk share, type okdisk://host/Share directly in the field.",
      });
      if (picked) {
        input.value = picked;
        input.dispatchEvent(new Event("input"));
        input.focus();
      }
    }, {kind: "small", glyph: "folder", cls: "st-browse-root"});
    browseBtn.dataset.role = role;
    const inputRow = el("div.st-rootrow-input", input, browseBtn);
    const precheck = el("span.st-precheck.muted");
    const field = formField(`${ROLE_TITLE[role]} folder${optional ? " (optional)" : ""}`, inputRow, {param: role, hint: ROLE_HINT[role]});
    field.insertBefore(precheck, field.querySelector(".st-field-error"));
    const probeBtn = button("Probe", () => probe(role), {kind: "small", glyph: "refresh", cls: "st-probe-btn"});
    probeBtn.dataset.role = role;
    const buildBtn = role === "previews"
      ? button("Build Missing Previews", () => buildPreviews(), {kind: "small", glyph: "image", cls: "st-build-previews-btn"})
      : null;
    if (buildBtn) buildBtn.hidden = true;
    const head = el("div.st-rootrow-head",
      el("strong", ROLE_TITLE[role]),
      optional ? badge("optional", "dim") : null,
      el("span.st-rootrow-badge"),
      el("span.st-rootrow-since.muted"),
      el("span.st-spacer"),
      buildBtn,
      probeBtn);
    const probeNode = el("div.st-probe");
    const panel = jobPanel({title: `Probe the ${role} folder`});
    panel.hidden = true;
    const buildPanel = role === "previews"
      ? jobPanel({title: "Build missing previews", onCancel: () => cancelBuildPreviews()})
      : null;
    if (buildPanel) buildPanel.hidden = true;
    const n = el("div.st-rootrow", {dataset: {role}}, head, field, el("p.st-probe-reason.attention", {hidden: true}), buildPanel, panel, probeNode);
    const check = debounce(ctx, () => precheckPath(role), 350);
    input.addEventListener("input", () => { field.setError(""); check(); paint(); });
    rows.set(role, {node: n, input, field, precheck, probeNode, probeBtn, buildBtn, buildPanel, panel, dirty: false});
    list.append(n);
  }

  // GET /api/fs/list?path=: the folder exists and is a directory. Writability, markers and
  // overlap with STATE are the server's checks on save.
  async function precheckPath(role) {
    const r = rows.get(role);
    const p = r.input.value.trim();
    const cur = roots.get(role)?.path;
    if (!p || p === cur) { setText(r.precheck, ""); r.precheck.className = "st-precheck muted"; return; }
    const bad = M.checkRootPath(p, {optional: role === "previews"});
    if (bad) { setText(r.precheck, bad); r.precheck.className = "st-precheck error"; return; }
    if (p.startsWith("okdisk://")) {
      setText(r.precheck, "OKPhotos will check this share on save.");
      r.precheck.className = "st-precheck muted";
      return;
    }
    try {
      const l = await ctx.api.get(`/api/fs/list${ctx.api.query({path: p})}`, {quiet: true, signal: ctx.signal});
      if (r.input.value.trim() !== p) return;
      // fs/list omits dot names (API.md 7), so the marker folder is not visible here; the server
      // checks it on save. `in_root` says when the path is, or is inside, a configured root.
      const inRoot = l.in_root;
      const where = !inRoot ? "" : inRoot.folder === "" ? ` It is the library's ${inRoot.role} folder now.` : ` It is inside the library's ${inRoot.role} folder (${inRoot.folder}).`;
      const nested = !!inRoot && !(inRoot.folder === "" && inRoot.role === role);
      setText(r.precheck, `Folder found${l.entries ? ` (${plural(l.entries.length, "entry", "entries")})` : ""}.${where} The server checks it is writable and its marker when you save.`);
      r.precheck.className = `st-precheck ${nested ? "attention" : "good"}`;
    } catch (err) {
      if (err?.name === "AbortError" || r.input.value.trim() !== p) return;
      const why = {fs_not_found: "Folder not found or storage unavailable.", fs_not_dir: "This is not a folder.", fs_denied: "This folder cannot be read."}[err.code];
      setText(r.precheck, why || (err.code === "not_implemented" ? "" : errorText(err)));
      r.precheck.className = `st-precheck ${why ? "error" : "muted"}`;
    }
  }

  function fill() {
    for (const [role, r] of rows) {
      const root = roots.get(role);
      if (!r.input.matches(":focus") && !r.dirty) r.input.value = root?.path || "";
    }
    paint();
  }

  function paint() {
    const st = roots.states();
    let changed = 0;
    for (const [role, r] of rows) {
      const root = roots.get(role) || {state: "unset"};
      r.dirty = r.input.value.trim() !== (root.path || "");
      if (r.dirty) changed++;
      r.node.dataset.state = root.state;
      render(r.node.querySelector(".st-rootrow-badge"), rootBadge(root.state, {title: root.error || null}));
      setText(r.node.querySelector(".st-rootrow-since"), root.since && root.state !== "unset" ? `${root.state} since ${ago(root.since)}${root.error ? ` · ${root.error}` : ""}` : "");
      const online = !!roots.libraryId && M.isOnline(st, role);
      const running = probeJobs.has(role);
      r.probeBtn.disabled = !online || running || r.dirty;
      if (r.buildBtn) {
        const configured = !!root.path;
        r.buildBtn.hidden = !configured;
        r.buildBtn.disabled = !configured || !online || buildStarting || !!buildJobId || r.dirty;
      }
      const reason = r.node.querySelector(".st-probe-reason");
      reason.hidden = online || root.state === "unset" || (!roots.libraryId && root.state === "online");
      reason.textContent = online ? "" : !roots.libraryId ? `Configured without an open catalog (${root.state}${root.error ? `: ${root.error}` : ""}). Restore a backup below or create a library before probing.` : `Probe is not possible: the ${role} folder is ${root.state}${root.error ? ` (${root.error})` : ""}. The probe writes files, so it runs only on an online folder with this library's marker.`;
      paintProbe(role, root.probe);
    }
    const hasLib = !!roots.libraryId;
    saveOnlyBtn.hidden = hasLib;
    saveOnlyBtn.disabled = hasLib;
    saveBtn.className = `button ${hasLib ? "primary" : ""} st-save-roots`.trim();
    saveBtn.disabled = !changed && hasLib;
    setText(saveBtn.querySelector("span"), hasLib ? "Save folders" : "Create the library");
    probeAll.disabled = !hasLib || !M.ROLES.some((r) => M.isOnline(st, r));
    node.dataset.library = hasLib ? "1" : "0";
  }

  function paintProbe(role, probe) {
    const r = rows.get(role);
    if (!probe) { render(r.probeNode, roots.get(role)?.state === "online" ? el("p.muted", "Not probed yet.") : null); r.node.dataset.probe = ""; return; }
    const s = M.probeSummary(probe);
    r.node.dataset.probe = s.ok ? "ok" : "failed";
    const steps = new Map(probe.steps.map((x) => [x.name, x]));
    render(r.probeNode,
      el("div.st-probe-head",
        badge(s.ok ? "probe passed" : "probe failed", s.ok ? "good" : "error"),
        el("span.muted", `${stamp(probe.at)} · ${probe.path}`),
        probe.write_mbps != null ? el("span", `write ${probe.write_mbps} MB/s · read ${probe.read_mbps} MB/s`) : null,
        probe.free_bytes_hint != null ? el("span.muted", `${bytes(probe.free_bytes_hint)} free (reported)`) : null),
      !s.ok ? el("p.error", `Failed: ${s.failed.map((x) => `${M.PROBE_STEPS[x.name]?.label || x.name}${x.error ? ` (${x.error})` : ""}`).join("; ")}. ${s.skipped.length ? `Not reached: ${s.skipped.map((n) => M.PROBE_STEPS[n].label.toLowerCase()).join(", ")}.` : ""} Write, read, rename and remove must work for OKPhotos to use this folder.`) : null,
      s.warnings.length ? el("p.attention", `Informational: ${s.warnings.map((x) => `${M.PROBE_STEPS[x.name]?.label.toLowerCase()} failed (${x.error || "error"})`).join("; ")}. Not required.`) : null,
      el("ol.st-probe-steps", M.PROBE_ORDER.map((name) => {
        const x = steps.get(name);
        const meta = M.PROBE_STEPS[name];
        const state = x ? String(!!x.ok) : "skipped";
        return el("li", {dataset: {step: name, ok: state, required: String(meta.required)}},
          icon(x ? (x.ok ? "check" : meta.required ? "x" : "warn") : "minus"),
          el("span", meta.label, meta.required ? "" : el("span.muted", " (informational)")),
          el("span.st-probe-ms", x ? `${x.ms} ms${x.bytes ? ` · ${bytes(x.bytes)}` : ""}` : "not run"),
          x?.error ? el("span.st-probe-err", x.error) : null);
      })));
  }

  async function probe(role) {
    const st = roots.states();
    const targets = role ? [role] : M.ROLES.filter((r) => M.isOnline(st, r));
    for (const r of targets) {
      if (!M.isOnline(st, r)) continue; // never sent for a root that is not online
      try {
        const res = await ctx.api.post("/api/storage/roots/probe", {role: r}, {expect: ["root_offline"]});
        watchProbe(r, res.job_id);
      } catch (err) {
        render(messages, notice("error", `Probe of the ${r} folder did not start: ${errorText(err)}`));
        roots.refresh();
      }
    }
  }

  function watchProbe(role, jobId) {
    const r = rows.get(role);
    probeJobs.set(role, jobId);
    r.panel.hidden = false;
    paint();
    followJob(ctx, jobId, (j) => {
      r.panel.update(j);
      if (!M.isTerminalJob(j)) return;
      probeJobs.delete(role);
      r.panel.hidden = true;
      if (j.state === "done" && j.result) {
        const root = roots.get(role);
        if (root) root.probe = j.result;
      } else if (j.state === "failed") {
        render(messages, notice("error", `Probe of the ${role} folder failed: ${j.error?.message || "error"} (${j.error?.error || "?"}).`));
      }
      paint();
    });
  }

  async function buildPreviews() {
    if (buildStarting || buildJobId) return;
    render(messages);
    buildStarting = true;
    paint();
    try {
      const res = await ctx.api.post("/api/storage/previews/build", {}, {expect: ["root_offline", "job_running", "no_library", "not_implemented"]});
      if (res?.job_id) watchBuildPreviews(res.job_id);
    } catch (err) {
      if (err?.code === "job_running" && err.data?.job_id) {
        watchBuildPreviews(err.data.job_id);
        render(messages, notice("", "A preview build job is already running."));
      } else {
        render(messages, notice("error", `Build Missing Previews did not start: ${errorText(err)}`));
        if (err?.code === "root_offline") roots.refresh();
      }
    } finally {
      buildStarting = false;
      paint();
    }
  }

  function watchBuildPreviews(jobId) {
    const r = rows.get("previews");
    if (!r?.buildPanel) return;
    buildJobId = jobId;
    r.buildPanel.hidden = false;
    r.buildPanel.update(ctx.store.get().jobs?.get?.(jobId) || {state: "queued", progress: {done: 0, total: 0}});
    paint();
    followJob(ctx, jobId, (j) => {
      r.buildPanel.update(j);
      if (!M.isTerminalJob(j)) return;
      buildJobId = null;
      if (j.state === "done") {
        render(messages, notice("good", "Build Missing Previews finished."));
      } else if (j.state === "cancelled") {
        render(messages, notice("attention", "Build Missing Previews cancelled."));
      } else if (j.state === "failed") {
        render(messages, notice("error", `Build Missing Previews failed: ${j.error?.message || "error"} (${j.error?.error || "?"}).`));
      }
      paint();
    });
  }

  async function cancelBuildPreviews() {
    if (!buildJobId) return;
    try {
      await ctx.api.cancelJob(buildJobId);
    } catch { /* ignore if already finished */ }
  }

  async function save({createMarkers = false, configOnly = false} = {}) {
    render(messages);
    for (const r of rows.values()) r.field.setError("");
    const body = {};
    let bad = false;
    for (const [role, r] of rows) {
      const p = r.input.value.trim();
      const optional = role === "previews";
      const e = M.checkRootPath(p, {optional});
      if (e) { r.field.setError(e); bad = true; }
      if (optional) {
        if (p) body[role] = p;
        else if (roots.get(role)?.path) body[role] = null;
      } else {
        body[role] = p;
      }
    }
    const ov = !bad && M.overlapProblem(body);
    if (ov) { rows.get(ov.role).field.setError(`${ov.text} ${REASON_TEXT.overlap}`); bad = true; }
    if (bad) { node.querySelector(".st-field.invalid input")?.focus(); return; }
    if (createMarkers) body.create_markers = true;
    if (configOnly) body.config_only = true;
    saveBtn.disabled = true;
    saveOnlyBtn.disabled = true;
    try {
      const r = await ctx.api.put("/api/storage/roots", body, {expect: ["root_invalid", "marker_missing", "root_foreign", "root_in_use", "library_exists", "bad_request"], rootsCap: true});
      for (const x of rows.values()) { x.dirty = false; setText(x.precheck, ""); }
      setText(status, `Saved ${new Date().toLocaleTimeString()}.`);
      status.dataset.saved = String(Date.now());
      await roots.refresh();
      fill();
      if (!r.library_id) {
        render(messages, notice("good", configOnly
          ? "Saved the storage folders without creating an empty catalog. Valid catalog backups on your Backup folder are listed below."
          : "Existing library markers were found on the library folders. Saved the storage folders without creating an empty catalog—select a backup below to restore."));
        onConfigSaved?.();
      } else {
        for (const pj of r.probe_jobs || []) watchProbe(pj.role, pj.job_id);
        if (r.probe_jobs?.length) render(messages, notice("", `Probing ${r.probe_jobs.map((p) => p.role).join(", ")}: the results appear below each folder.`));
      }
    } catch (err) {
      const roles = err.data?.roles || (err.data?.param && M.ROLES.includes(err.data.param) ? [err.data.param] : []);
      if (err.code === "marker_missing") {
        const ok = await confirmExplicit(ctx.ui, {
          title: "Write OKPhotos markers?",
          message: `${roles.map((x) => ROLE_TITLE[x]).join(", ")}: no OKPhotos marker in ${roles.length === 1 ? "this folder" : "these folders"}. An unmounted mount point looks exactly like an empty folder.`,
          body: el("div", el("ul", roles.map((x) => el("li", el("strong", `${ROLE_TITLE[x]}: `), el("code", body[x])))),
            el("p.muted", "Confirm only if each folder is the intended mounted drive or OKDisk share. OKPhotos then writes .okphotos/root.json into it.")),
          confirmLabel: "Confirm and write markers",
          destructive: false,
        });
        if (ok) {
          // Do not carry consent to fields edited while the request was in flight.
          const unchanged = [...rows].every(([role, row]) => row.input.value.trim() === (body[role] ?? ""));
          return save({createMarkers: unchanged, configOnly: false});
        }
        for (const x of roles) rows.get(x)?.field.setError("No marker: not saved. Check the storage location.");
      } else if (err.code === "root_invalid") {
        rows.get(err.data?.param)?.field.setError(`${REASON_TEXT[err.data?.reason] || err.message} (${err.data?.reason || err.code})`);
      } else if (err.code === "root_foreign") {
        const hint = !roots.libraryId && !configOnly ? " To recover from an existing backup without creating a new library, click Save storage folders only." : "";
        for (const x of roles) rows.get(x)?.field.setError(`This folder carries another library's or another role's marker. It is refused (root_foreign).${hint}`);
      } else if (err.code === "root_in_use") {
        for (const x of roles) rows.get(x)?.field.setError("Photos are stored on this tier: its path can only change to a folder with the matching marker (root_in_use).");
      } else if (err.data?.param && rows.has(err.data.param)) {
        rows.get(err.data.param).field.setError(errorText(err));
      } else {
        render(messages, notice("error", `Not saved: ${errorText(err)}`));
      }
      node.querySelector(".st-field.invalid input")?.focus();
    } finally {
      paint();
    }
  }

  roots.on(() => fill());
  return {node, fill, save: () => save({configOnly: false}), saveConfigOnly: () => save({configOnly: true}), probe: () => probe(null), buildPreviews};
}
