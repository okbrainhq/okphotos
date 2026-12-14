// modules/backup/restore.js - restore the catalog from a backup (API.md 9; PLAN 6.9):
//
//   1 Source    the backup root path (the configured one, or any path on a new install)
//   2 Snapshot  what that root holds (GET /api/backup/snapshots?root=), or "newest valid"
//   3 Review    what will be replaced: the current library against the snapshot
//   4 Restore   typed confirmation (destructive), then the job; while the daemon swaps the
//               catalog, requests answer 503 unavailable and the event stream may drop: the flow
//               polls the job (GET /api/jobs/{id} needs no catalog) and rides through
//   5 Result    the restored library and the "reconcile needed" notice (the quick verify the
//               restore started, or how to run it when a tier root is offline)
import {el, render} from "../../lib/dom.js";
import {button, badge, textInput} from "../../lib/components.js";
import {count, plural, stamp, ago} from "../../lib/format.js";
import * as M from "../storage/model.js";
import {followJob, jobPanel, confirmExplicit, errorText, notice, getPatient, linkButton} from "../storage/shared.js";
import {formField, clearFieldErrors} from "../storage/form.js";

const STEPS = ["Source", "Snapshot", "Review", "Restore", "Result"];
const NEWEST = "__newest__";

export function createRestore(ctx, {roots, keys = {}}) {
  let step = 0;
  let status = null;
  let listing = null;
  let choice = NEWEST;
  let job = null;
  const stepsNode = el("ol.st-steps", STEPS.map((s, i) => el("li", {dataset: {step: String(i)}}, `${i + 1} · ${s}`)));
  const body = el("div.st-restore-body");
  const pathIn = textInput({placeholder: "/path/to/backup or okdisk://nas/Backup", label: "Backup root path"});
  pathIn.classList.add("st-restore-path");
  const fPath = formField("Backup root", pathIn, {param: "root", hint: "The folder that holds catalog/ and the backup marker."});
  const listBtn = button("List snapshots", () => list(), {kind: "primary", glyph: "search", cls: "st-restore-list"});
  const pathReason = el("p.attention.st-restore-reason", {hidden: true});
  const panel = jobPanel({title: "Restore catalog"});
  const node = el("div.card.st-restore-card", el("div.card-head", el("h2", "Restore from a backup"),
    el("p", "Replace the catalog with a snapshot from a backup root. Root paths and settings come back from the snapshot; thumbnails and previews regenerate.")),
  el("div.inset.st-restore", stepsNode, body));
  pathIn.addEventListener("input", () => { fPath.setError(""); paintSourceReason(); });
  pathIn.addEventListener("keydown", (e) => { if (e.key === "Enter") { e.preventDefault(); list(); } });

  const hasLibrary = () => !!status?.library;
  const configured = () => roots.get("backup");

  function paintSteps() {
    [...stepsNode.children].forEach((li, i) => { li.classList.toggle("current", i === step); li.classList.toggle("passed", i < step); });
    node.dataset.step = STEPS[step].toLowerCase();
  }

  function go(n) {
    step = n;
    paintSteps();
    [source, pick, review, progress, result][n]();
  }

  // 1 · Source
  function source() {
    const conf = configured();
    if (!pathIn.value) pathIn.value = conf?.path || "";
    render(body, 
      hasLibrary() ? el("p.muted", "The configured backup root is filled in. Any backup root of this library can be used.")
        : el("p.muted", "No library yet: give the backup root of the library to restore. Its snapshots are listed as unverified; restore checks the one you choose."),
      fPath, pathReason, el("div.actions", listBtn));
    paintSourceReason();
  }

  // The configured backup root, when it is not online, is never read (no request is sent).
  function paintSourceReason() {
    const conf = configured();
    const p = pathIn.value.trim();
    const offline = hasLibrary() && conf?.path && p === conf.path && conf.state !== "online";
    pathReason.hidden = !offline;
    pathReason.textContent = offline ? `The backup root ${conf.path} is ${conf.state}: it cannot be read now. Bring it online, or give another path.` : "";
    listBtn.disabled = !!offline || !p;
  }

  async function list() {
    clearFieldErrors(node);
    const p = pathIn.value.trim();
    const bad = M.checkRootPath(p);
    if (bad) return fPath.setError(bad);
    paintSourceReason();
    if (listBtn.disabled) return;
    listBtn.disabled = true;
    try {
      listing = await ctx.api.get(`/api/backup/snapshots${ctx.api.query({root: p})}`, {quiet: true, signal: ctx.signal});
      choice = NEWEST;
      go(1);
    } catch (err) {
      if (err?.name === "AbortError") return;
      const why = {
        fs_not_found: "This path does not exist.",
        marker_missing: "No OKPhotos marker here: this is not a backup root (or the drive is not mounted).",
        root_foreign: "This folder is not a backup root of this library.",
        root_offline: "The configured backup root is offline.",
      }[err.code];
      fPath.setError(why ? `${why} (${err.code})` : errorText(err));
    } finally {
      paintSourceReason();
    }
  }

  // 2 · Snapshot
  function pick() {
    const snaps = listing.snapshots;
    const rows = [
      radioRow(NEWEST, el("span", el("strong", "Newest valid snapshot"), el("span.muted", " · the daemon takes the newest whose gzip stream and integrity check pass")), "", "", ""),
      ...snaps.map((s) => radioRow(s.name, el("span", s.name, s.latest ? el("span.muted", " · latest") : null), stamp(s.at), s.assets == null ? "unknown" : `${count(s.assets)} photos`, badge(s.state, M.snapshotTone(s.state), {title: M.SNAPSHOT_STATE_TEXT[s.state]}), s.state === "missing")),
    ];
    const next = button("Review", () => go(2), {kind: "primary", cls: "st-restore-next"});
    render(body, 
      el("p.muted", `${plural(snaps.length, "snapshot")} on ${listing.root}${listing.library_id ? ` · library ${listing.library_id}` : ""}.`),
      el("div.st-pick-snap", {role: "radiogroup", "aria-label": "Snapshot to restore"}, rows),
      el("div.actions", button("Back", () => go(0), {kind: "quiet"}), next));
    body.querySelector(`input[value="${CSS.escape(choice)}"]`)?.focus();
  }
  function radioRow(value, label, at, assets, state, disabled = false) {
    const r = el("input", {type: "radio", name: "st-snap", value, disabled});
    r.checked = choice === value;
    r.addEventListener("change", () => { if (r.checked) choice = value; });
    return el("label", {dataset: {name: value}, class: disabled ? "muted" : null}, r, label, el("span.muted", at), el("span.muted", assets), el("span", state));
  }

  // 3 · Review: what will be replaced.
  function review() {
    const lib = status?.library;
    const snap = choice === NEWEST ? null : listing.snapshots.find((s) => s.name === choice);
    const confirmBtn = button(lib ? "Replace the catalog…" : "Restore…", () => confirmAndRun(), {kind: "destructive", glyph: "backup", keys: keys.restore || null, cls: "st-restore-go"});
    render(body, 
      el("div.st-compare",
        el("div", {class: lib ? "replaced" : null, dataset: {side: "current"}},
          el("strong", lib ? "Replaced: the current catalog" : "Current: no library"),
          lib ? el("dl.kv", el("dt", "Library"), el("dd", lib.library_id), el("dt", "Photos"), el("dd", `${count(lib.assets)} (${count(lib.picked)} on the picked root, ${count(lib.trashed)} in the trash)`),
            el("dt", "Last backup"), el("dd", lib.last_backup_at ? `${stamp(lib.last_backup_at)} (${ago(lib.last_backup_at)})` : "never"),
            el("dt", "Pending"), el("dd", `${plural(lib.pending_ops, "storage operation")}`))
            : el("p.muted", "Nothing is replaced: this install has no catalog yet.")),
        el("div", {dataset: {side: "snapshot"}},
          el("strong", "Restored: the snapshot"),
          el("dl.kv",
            el("dt", "Snapshot"), el("dd", snap ? snap.name : "the newest valid one"),
            el("dt", "Taken"), el("dd", snap ? `${stamp(snap.at)} (${ago(snap.at)})` : "–"),
            el("dt", "Photos"), el("dd", snap?.assets == null ? "unknown until checked" : count(snap.assets)),
            el("dt", "Library"), el("dd", listing.library_id || "–"),
            el("dt", "State"), el("dd", snap ? badge(snap.state, M.snapshotTone(snap.state)) : "checked by the daemon")))),
      lib ? notice("attention", el("strong", "Everything since this snapshot is lost from the catalog: "),
        "marks, edits, imports and storage changes made after it. The current catalog file is kept beside the new one (okphotos.db.replaced-<time>), and the root paths and settings are taken from the snapshot.") : null,
      notice("", "After the restore the catalog may not match the roots: a quick verify starts to reconcile them (when both tier roots are online)."),
      el("div.actions", button("Back", () => go(1), {kind: "quiet"}), confirmBtn));
    body.querySelector(".st-restore-go")?.focus();
  }

  async function confirmAndRun() {
    const lib = status?.library;
    const snapName = choice === NEWEST ? null : choice;
    const ok = await confirmExplicit(ctx.ui, {
      title: lib ? "Replace the catalog?" : "Restore this catalog?",
      message: lib
        ? `The catalog of ${count(lib.assets)} photos is replaced by ${snapName || "the newest valid snapshot"}. Changes made after that snapshot are lost from the catalog.`
        : `The catalog is restored from ${snapName || "the newest valid snapshot"} on ${listing.root}.`,
      confirmLabel: lib ? "Replace the catalog" : "Restore",
      typed: lib ? "REPLACE" : null,
    });
    if (!ok) return;
    try {
      const r = await ctx.api.post("/api/backup/restore", {root: listing.root, snapshot: snapName, replace: !!lib},
        {expect: ["library_exists", "snapshot_not_found", "snapshot_invalid", "job_running", "root_offline", "marker_missing", "root_foreign", "fs_not_found"]});
      job = {id: r.job_id, state: "queued", progress: {done: 0, total: 0}};
      go(3);
    } catch (err) {
      body.prepend(notice("error", `Restore did not start: ${errorText(err)}`));
    }
  }

  // 4 · Restore: progress, riding through the 503 window.
  function progress() {
    const note = el("p.muted.st-restore-note", "Fetching and verifying the snapshot. While the daemon swaps the catalog, other requests answer 503 for a moment; this page waits and reconnects.");
    render(body, panel, note);
    panel.update(job);
    followJob(ctx, job.id, async (j) => {
      job = j;
      panel.update(j);
      if (!M.isTerminalJob(j)) return;
      if (j.state === "done") ctx.history?.clear("restore");
      // Wait until the catalog answers again, then show the result.
      try { status = await getPatient(ctx, "/api/status"); } catch { /* shown below */ }
      try { await getPatient(ctx, "/api/storage/roots", {patience: 30000}); } catch { /* ignore */ }
      await roots.refresh();
      go(4);
    }, {pollMs: 400});
  }

  // 5 · Result and the reconcile notice.
  function result() {
    const j = job;
    if (j.state !== "done") {
      render(body, notice("error", el("strong", "Restore failed: "), j.error ? `${j.error.message} (${j.error.error})` : j.state,
        ". The catalog was not replaced."), el("div.actions", button("Start again", () => go(0))));
      node.dataset.outcome = j.error?.error || j.state;
      return;
    }
    const r = j.result;
    node.dataset.outcome = "done";
    render(body, 
      notice("good", el("strong", "Catalog restored: "), `${r.snapshot?.name || "snapshot"} · ${count(r.assets)} photos · library ${r.library_id}.`),
      el("div.st-reconcile", {dataset: {verify: r.verify_job_id || ""}}, r.verify_job_id
        ? notice("attention", el("strong", "Reconcile needed. "), "The restored catalog may not match the roots (photos imported, moved or trashed after the snapshot). A quick verify started (", el("code", r.verify_job_id), "): review its findings and the repair plan in Storage → Verify.")
        : notice("attention", el("strong", "Reconcile needed. "), "A tier root is not online, so no verify started. When both tier roots are online, run Verify from Storage to reconcile the catalog with the roots."),
        el("div.actions", linkButton("Open Verify", "#storage/verify", {glyph: "shield"}))),
      el("div.actions", linkButton("Go to Library", "#library", {glyph: "library"}), button("Restore another", () => { listing = null; go(0); }, {kind: "quiet"})));
  }

  async function load() {
    try { status = await getPatient(ctx, "/api/status"); } catch { status = null; }
    if (job && !M.isTerminalJob(job)) go(3);
    else go(0);
  }

  return {node, load, get step() { return STEPS[step]; }};
}
