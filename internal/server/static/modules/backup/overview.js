// modules/backup/overview.js - catalog backups (API.md 9, 10): state and the backup root, "Back up
// now" with progress (disabled with the reason when the backup root is not online, and the
// `root_offline` failure shown plainly when a backup could not run), the schedule and retention
// (PUT /api/settings, errors on the field), and the snapshots: the catalog's record, or what the
// backup root itself holds.
import {el, setText, render} from "../../lib/dom.js";
import {button, badge, segmented, checkbox} from "../../lib/components.js";
import {bytes, count, plural, stamp, ago} from "../../lib/format.js";
import * as M from "../storage/model.js";
import {followJob, jobPanel, errorText, notice, rootBadge, getPatient, unavailableState} from "../storage/shared.js";
import {formField, numberInput, timeInput, showFieldError, clearFieldErrors} from "../storage/form.js";

const kept = {jobId: null};

export function createOverview(ctx, {roots, keys = {}}) {
  let body = null; // GET /api/backup
  let settings = null;
  let job = null;
  let listing = null; // GET /api/backup/snapshots result, or null for the catalog list
  const stateNode = el("div.st-backup-state");
  const runBtn = button("Back up now", () => run(), {kind: "primary", glyph: "backup", keys: keys.run || null, cls: "st-backup-run"});
  const runReason = el("p.st-run-reason.attention", {hidden: true});
  const panel = jobPanel({title: "Back up catalog"});
  panel.hidden = true;
  const runResult = el("div.st-run-result");

  // schedule
  const mode = segmented([{value: "daily", label: "Daily"}, {value: "interval", label: "Interval"}, {value: "off", label: "Off"}], {label: "Backup schedule", onChange: () => paintSchedule()});
  const at = timeInput({label: "Daily backup time"});
  const interval = numberInput({min: 15, max: 10080, label: "Interval in minutes"});
  const afterApply = checkbox("Also back up after each applied batch");
  const fMode = formField("Schedule", mode, {param: "backup.schedule.mode"});
  const fAt = formField("Time (local)", at, {param: "backup.schedule.at", hint: "Local time of this machine"});
  const fInterval = formField("Every (minutes)", interval, {param: "backup.schedule.interval_minutes", hint: "15 to 10080"});
  const fAfter = formField("After apply", afterApply, {param: "backup.schedule.after_apply"});
  const scheduleStatus = el("span.st-form-status.muted");
  const saveSchedule = button("Save schedule", () => save("schedule"), {kind: "primary", keys: keys.save || null, cls: "st-save-schedule"});
  const scheduleForm = el("div.st-form", el("div.st-form-grid", fMode, fAt, fInterval, fAfter), el("div.st-form-foot", saveSchedule, scheduleStatus));

  // retention
  const daily = numberInput({min: 1, max: 365, label: "Daily snapshots kept"});
  const weekly = numberInput({min: 0, max: 520, label: "Weekly snapshots kept"});
  const monthly = numberInput({min: 0, max: 1200, label: "Monthly snapshots kept"});
  const retentionStatus = el("span.st-form-status.muted");
  const saveRetention = button("Save retention", () => save("retention"), {cls: "st-save-retention"});
  const retentionForm = el("div.st-form",
    el("div.st-form-grid", formField("Daily", daily, {param: "backup.retention.daily", hint: "newest of each day, 1 to 365"}),
      formField("Weekly", weekly, {param: "backup.retention.weekly", hint: "newest of each ISO week, 0 to 520"}),
      formField("Monthly", monthly, {param: "backup.retention.monthly", hint: "newest of each month, 0 to 1200"})),
    el("div.st-form-foot", saveRetention, retentionStatus));

  // snapshots
  const snapHead = el("div.card-head.split");
  const snapBody = el("div.st-snap-body");
  const listBtn = button("Check the backup folder", () => listRoot(), {kind: "small", glyph: "search", keys: keys.list || null, cls: "st-list-root"});
  const catalogBtn = button("Show the catalog's record", () => { listing = null; paintSnapshots(); }, {kind: "small quiet"});

  const node = el("div.st-backup",
    el("div.card", el("div.card-head.split", el("div", el("h2", "Catalog backup"), el("p", "A consistent snapshot of the catalog, gzipped, hashed and written to the backup root; the manifest is written last.")), el("div.actions", runBtn)),
      el("div.inset", stateNode, runReason, panel, runResult)),
    el("div.card", el("div.card-head", el("h2", "Schedule"), el("p", "When backups run by themselves. \"Back up now\" works at any time.")), el("div.inset", scheduleForm)),
    el("div.card", el("div.card-head", el("h2", "Retention"), el("p", "Older snapshots are removed after each backup. The one latest.json names is always kept.")), el("div.inset", retentionForm)),
    el("div.card.st-snapshots", snapHead, snapBody));

  function paintState() {
    if (!body) return;
    const root = roots.get("backup") || body.root;
    const online = root?.state === "online";
    const running = body.state === "running" || (job && !M.isTerminalJob(job));
    node.dataset.state = body.state;
    render(stateNode, 
      el("dl.kv",
        el("dt", "State"), el("dd", badge(body.state, body.state === "failed" ? "error" : body.state === "running" ? "attention" : "good")),
        el("dt", "Backup root"), el("dd", el("span", `${root?.path || "not set"} `), rootBadge(root?.state || "unset")),
        el("dt", "Last snapshot"), el("dd", body.last ? `${body.last.name} · ${bytes(body.last.size)} · ${stamp(body.last.at)} (${ago(body.last.at)})` : "none yet"),
        el("dt", "Last attempt"), el("dd", body.last_attempt_at ? `${stamp(body.last_attempt_at)} (${ago(body.last_attempt_at)})` : "–"),
        el("dt", "Next"), el("dd", body.next_at ? stamp(body.next_at) : body.schedule?.mode === "off" ? "not scheduled (schedule is off)" : "–")),
      body.state === "failed" && body.error ? failureNotice(body.error, root) : null);
    runBtn.disabled = !online || running;
    runReason.hidden = online;
    runReason.textContent = online ? "" : `Back up now is not possible: the backup root is ${root?.state || "not set"}${root?.error ? ` (${root.error})` : ""}. Nothing is taken or staged while it is not online.`;
    listBtn.disabled = !online;
    listBtn.title = online ? "" : "The backup root is not online.";
  }

  function failureNotice(error, root) {
    if (error.error === "root_offline") {
      return el("div.st-backup-failure", {dataset: {code: "root_offline"}}, notice("error", el("strong", "The last backup failed: the backup root is offline. "),
        `Nothing was taken or staged${root?.path ? ` (${root.path})` : ""}. It is retried when the root is back and at the next trigger, with a fresh snapshot.`));
    }
    return el("div.st-backup-failure", {dataset: {code: error.error}}, notice("error", el("strong", "The last backup failed: "), `${error.message} (${error.error}).`));
  }

  function paintSchedule() {
    const m = mode.value;
    fAt.hidden = m !== "daily";
    fInterval.hidden = m !== "interval";
    fAfter.hidden = false;
  }

  function fillForms() {
    const s = settings?.backup || {schedule: body?.schedule, retention: body?.retention};
    if (!s?.schedule) return;
    mode.set(s.schedule.mode);
    at.value = s.schedule.at || "03:00";
    interval.value = s.schedule.interval_minutes ?? "";
    afterApply.input.checked = !!s.schedule.after_apply;
    daily.value = s.retention.daily;
    weekly.value = s.retention.weekly;
    monthly.value = s.retention.monthly;
    paintSchedule();
  }

  function paintSnapshots() {
    const fromRoot = !!listing;
    const snaps = fromRoot ? listing.snapshots : body?.snapshots || [];
    render(snapHead, 
      el("div", el("h2", fromRoot ? "Snapshots on the backup root" : "Snapshots"),
        el("p", fromRoot ? `Read from ${listing.root} (its latest.json and listing). Library ${listing.library_id || "unknown"}.` : "The catalog's record of its backups, newest first. It does not touch the backup root.")),
      el("div.actions", fromRoot ? catalogBtn : listBtn));
    snapBody.dataset.source = fromRoot ? "root" : "catalog";
    if (!snaps.length) { render(snapBody, el("div.inset.muted", "No snapshots.")); return; }
    render(snapBody, el("table.table.dense",
      el("thead", el("tr", el("th", "Snapshot"), el("th.date-col", "Taken"), el("th.size-col", "Size"), el("th.size-col", "Photos"), el("th.size-col", "Schema"), el("th.state-col", "State"))),
      el("tbody", snaps.map((s) => el("tr", {class: s.latest ? "latest" : null, dataset: {name: s.name, state: s.state, latest: s.latest ? "1" : ""}},
        el("td.name", s.name, s.latest ? el("span.muted", " · latest") : null),
        el("td.date-col", stamp(s.at)),
        el("td.size-col", bytes(s.size)),
        el("td.size-col", s.assets == null ? "–" : count(s.assets)),
        el("td.size-col", s.schema == null ? "–" : String(s.schema)),
        el("td.state-col", badge(s.state, M.snapshotTone(s.state), {title: M.SNAPSHOT_STATE_TEXT[s.state] || s.state})))))));
  }

  async function load() {
    try {
      [body, settings] = await Promise.all([getPatient(ctx, "/api/backup"), getPatient(ctx, "/api/settings").catch(() => null)]);
    } catch (err) {
      if (err?.name === "AbortError") return false;
      render(node, unavailableState(err, {what: "Backups", retry: () => location.reload()}));
      node.dataset.unavailable = err?.code || "error";
      return false;
    }
    paintState();
    fillForms();
    paintSnapshots();
    if (kept.jobId) watch(kept.jobId);
    return true;
  }

  async function run() {
    const root = roots.get("backup");
    if (root?.state !== "online") { paintState(); return; } // never sent for an offline root
    runResult.replaceChildren();
    try {
      const r = await ctx.api.post("/api/backup/run", {}, {expect: ["job_running", "root_offline"]});
      watch(r.job_id);
    } catch (err) {
      if (err?.code === "job_running") watch(err.data?.job_id);
      else render(runResult, notice("error", `Back up now failed: ${errorText(err)}`));
    }
  }

  function watch(jobId) {
    if (!jobId) return;
    kept.jobId = jobId;
    panel.hidden = false;
    followJob(ctx, jobId, (j) => {
      job = j;
      panel.update(j);
      paintState();
      if (!M.isTerminalJob(j)) return;
      if (j.state === "done" && j.result) {
        render(runResult, notice("good", el("strong", "Backup written: "), `${j.result.snapshot.name} · ${bytes(j.result.snapshot.size)} · verified on the backup root.`,
          j.result.pruned?.length ? el("span.muted", ` Retention removed ${plural(j.result.pruned.length, "older snapshot")}: ${j.result.pruned.join(", ")}.`) : null));
      } else if (j.state === "failed") {
        render(runResult, failureNotice(j.error || {error: "error", message: "failed"}, roots.get("backup")));
      } else {
        render(runResult, notice("attention", "The backup was cancelled."));
      }
      runResult.dataset.outcome = j.state === "done" ? "done" : j.error?.error || j.state;
      refreshSoon();
    });
  }

  async function listRoot() {
    if (roots.get("backup")?.state !== "online") { paintState(); return; }
    try {
      listing = await ctx.api.get("/api/backup/snapshots", {quiet: true, signal: ctx.signal});
      paintSnapshots();
    } catch (err) {
      render(snapBody, el("div.inset", notice("error", `The backup root could not be read: ${errorText(err)}`)));
    }
  }

  async function save(which) {
    const form = which === "schedule" ? scheduleForm : retentionForm;
    const status = which === "schedule" ? scheduleStatus : retentionStatus;
    clearFieldErrors(form);
    let patch;
    if (which === "schedule") {
      const m = mode.value;
      const minutes = interval.value.trim() === "" ? null : Number(interval.value);
      if (m === "daily") { const e = M.checkHHMM(at.value); if (e) return fAt.setError(e); }
      if (m === "interval") { const e = minutes === null ? "Required with the interval schedule." : M.checkInt(minutes, 15, 10080); if (e) return fInterval.setError(e); }
      patch = {backup: {schedule: {mode: m, at: at.value || "03:00", interval_minutes: m === "interval" ? minutes : (settings?.backup?.schedule?.interval_minutes ?? null), after_apply: afterApply.input.checked}}};
    } else {
      patch = {backup: {retention: {daily: Number(daily.value), weekly: Number(weekly.value), monthly: Number(monthly.value)}}};
    }
    try {
      settings = await ctx.api.put("/api/settings", patch, {expect: ["bad_request"]});
      setText(status, `Saved ${new Date().toLocaleTimeString()}.`);
      status.dataset.saved = String(Date.now());
      refreshSoon();
    } catch (err) {
      if (!showFieldError(form, err)) setText(status, errorText(err));
    }
  }

  let t = 0;
  function refreshSoon() { clearTimeout(t); t = setTimeout(async () => { try { body = await getPatient(ctx, "/api/backup"); paintState(); if (!listing) paintSnapshots(); } catch { /* next event */ } }, 250); }
  ctx.onCleanup(() => clearTimeout(t));

  ctx.events.on("backup", (ev) => {
    if (!body) return;
    Object.assign(body, {state: ev.state, last: ev.last, next_at: ev.next_at, error: ev.error});
    paintState();
    refreshSoon();
  });
  ctx.events.on("settings", async () => { try { settings = await getPatient(ctx, "/api/settings"); fillForms(); } catch { /* keep */ } });
  ctx.events.on("reconnect", () => refreshSoon());
  ctx.events.on("job", ({job}) => { if ((job.kind === "restore" || job.kind === "backup") && M.isTerminalJob(job)) refreshSoon(); });
  roots.on(() => paintState());

  return {node, load, run, listRoot, save: () => save("schedule"), get body() { return body; }};
}
