// modules/settings/recovery.js - in-Settings catalog backup listing and safe confirmed restore.
// Lists valid catalog backups on the configured Backup folder newest first (GET
// /api/backup/snapshots?validate=1), pre-selecting the latest valid backup, flagging any invalid
// files safely outside the selectable list, and restoring with explicit confirmation while
// preserving configured storage folders, settings, and rollback copies.
import {el, render} from "../../lib/dom.js";
import {button, badge} from "../../lib/components.js";
import {bytes, count, plural, stamp, ago} from "../../lib/format.js";
import * as M from "../storage/model.js";
import {followJob, jobPanel, confirmExplicit, errorText, notice, getPatient, linkButton} from "../storage/shared.js";

export function createRecoveryCard(ctx, {roots, onRestored = null} = {}) {
  let listing = null;
  let selected = null;
  let loading = false;
  let lastBackupPath = null;
  let activeJob = null;
  let lastError = null;
  let outcome = null;

  const refreshBtn = button("Check backups", () => load(true), {kind: "small", glyph: "refresh", cls: "st-recovery-refresh"});
  const restoreBtn = button("Restore selected backup…", () => confirmAndRestore(), {kind: "primary", glyph: "backup", cls: "st-recovery-restore", disabled: true});
  const panel = jobPanel({title: "Restore catalog backup"});
  panel.hidden = true;
  const content = el("div.st-recovery-content");
  const node = el("div.card.st-settings-recovery",
    el("div.card-head.split",
      el("div",
        el("h2", "Catalog backups"),
        el("p", "Valid catalog backups on your configured Backup folder, newest first. Restoring keeps your configured storage folders and settings.")),
      el("div.actions", refreshBtn)),
    el("div.inset.st-recovery", content, panel));

  function backupRoot() { return roots.get("backup"); }

  function validSnapshots() {
    if (!listing?.snapshots) return [];
    return listing.snapshots.filter((s) => s.valid === true || (s.valid === undefined && s.state !== "missing"));
  }

  function invalidSnapshots() {
    if (!listing?.snapshots) return [];
    return listing.snapshots.filter((s) => s.valid === false || (s.valid === undefined && s.state === "missing"));
  }

  function paint() {
    const b = backupRoot();
    const busy = loading || (activeJob && !M.isTerminalJob(activeJob));
    refreshBtn.disabled = !b?.path || busy;
    node.dataset.backupPath = b?.path || "";

    if (!b?.path) {
      node.dataset.state = "unset";
      restoreBtn.disabled = true;
      render(content,
        notice("", "Save your Working, Picked, and Backup folders above to inspect and restore valid catalog backups here."));
      return;
    }

    if (loading && !listing) {
      node.dataset.state = "loading";
      restoreBtn.disabled = true;
      render(content, el("p.muted", `Checking valid catalog backups in ${b.path}…`));
      return;
    }

    const parts = [];
    if (outcome) {
      parts.push(outcome);
    }

    if (lastError) {
      node.dataset.state = "error";
      restoreBtn.disabled = true;
      const why = {
        fs_not_found: "Backup folder does not exist or is not mounted.",
        marker_missing: "No OKPhotos backup marker found in this folder yet.",
        root_foreign: "This folder is not a valid Backup root for this library.",
        root_offline: "The Backup folder is offline or unreadable right now.",
      }[lastError.code];
      parts.push(notice("error", el("strong", "Could not list backups: "), why ? `${why} (${lastError.code})` : errorText(lastError)));
      render(content, ...parts);
      return;
    }

    const valid = validSnapshots();
    const invalid = invalidSnapshots();
    if (!valid.length) {
      node.dataset.state = "empty";
      restoreBtn.disabled = true;
      parts.push(notice("attention", el("strong", "No valid catalog backups found "),
        `in ${listing?.root || b.path}. `,
        roots.libraryId ? "Run a backup from Backup once you have photos." : "You can check another folder in Backup → Restore, or create a new library above."));
    } else {
      node.dataset.state = "ready";
      if (!selected || !valid.some((s) => s.name === selected)) {
        selected = (valid.find((s) => s.latest) || valid[0]).name;
      }
      const rows = valid.map((s) => {
        const radio = el("input", {type: "radio", name: "st-settings-snap", value: s.name});
        radio.checked = selected === s.name;
        radio.disabled = busy;
        radio.addEventListener("change", () => {
          if (radio.checked) {
            selected = s.name;
            paintRestoreAction();
          }
        });
        const isLatest = !!s.latest;
        return el("label.st-recovery-row", {dataset: {name: s.name, latest: isLatest ? "1" : "0"}},
          radio,
          el("span.st-recovery-name",
            el("strong", s.name),
            isLatest ? badge("latest", "good") : null),
          el("span.muted", {title: stamp(s.at)}, `${stamp(s.at)} (${ago(s.at)})`),
          el("span.muted", s.assets == null ? "unknown photos" : `${count(s.assets)} photos · ${bytes(s.size)}`),
          el("span", badge("valid", "good")));
      });
      parts.push(
        el("p.muted.st-recovery-meta",
          `${plural(valid.length, "valid backup")} on ${listing.root}${listing.library_id ? ` · library ${listing.library_id}` : ""}`),
        el("div.st-pick-snap.st-recovery-list", {role: "radiogroup", "aria-label": "Valid catalog backups"}, rows),
        notice("",
          el("strong", "Safe restore: "),
          "Restoring installs the selected catalog and keeps your current storage folders and settings. ",
          roots.libraryId ? "Your current catalog is preserved beside it as okphotos.db.replaced-<time> for rollback. " : "",
          "No photos or folders are deleted or moved."),
        el("div.st-form-foot", restoreBtn));
      paintRestoreAction();
    }

    if (invalid.length) {
      parts.push(notice("attention",
        el("strong", `${plural(invalid.length, "invalid backup file")} skipped: `),
        el("ul.st-recovery-invalid", invalid.map((s) => el("li", el("code", s.name), ` — ${s.error || s.state}`)))));
    }

    render(content, ...parts);
  }

  function paintRestoreAction() {
    const busy = loading || (activeJob && !M.isTerminalJob(activeJob));
    const snap = validSnapshots().find((s) => s.name === selected);
    restoreBtn.disabled = busy || !snap;
    const label = roots.libraryId ? "Replace catalog from selected backup…" : "Restore selected backup…";
    const span = restoreBtn.querySelector("span");
    if (span) span.textContent = label;
    restoreBtn.dataset.selected = snap?.name || "";
  }

  async function load(force = false) {
    const b = backupRoot();
    if (!b?.path) {
      listing = null;
      lastError = null;
      lastBackupPath = null;
      selected = null;
      paint();
      return;
    }
    if (!force && lastBackupPath === b.path && (listing || lastError)) {
      paint();
      return;
    }
    if (loading) return;
    loading = true;
    lastBackupPath = b.path;
    lastError = null;
    paint();
    try {
      listing = await ctx.api.get(`/api/backup/snapshots${ctx.api.query({root: b.path, validate: 1})}`, {quiet: true, signal: ctx.signal});
      const valid = validSnapshots();
      selected = valid.length ? (valid.find((s) => s.latest) || valid[0]).name : null;
    } catch (err) {
      if (err?.name === "AbortError") return;
      listing = null;
      selected = null;
      lastError = err;
    } finally {
      loading = false;
      paint();
    }
  }

  async function confirmAndRestore() {
    const snap = validSnapshots().find((s) => s.name === selected);
    if (!snap || !listing) return;
    const replacing = !!roots.libraryId;
    const ok = await confirmExplicit(ctx.ui, {
      title: replacing ? "Replace catalog from backup?" : "Restore catalog from backup?",
      message: replacing
        ? `Replace the current catalog with ${snap.name}? Your current catalog will be kept beside it (okphotos.db.replaced-<time>) and your configured storage folders and settings will be preserved.`
        : `Restore the catalog from ${snap.name}? Your configured Working, Picked, Backup folders and settings will be kept.`,
      body: el("dl.kv",
        el("dt", "Snapshot"), el("dd", el("code", snap.name), snap.latest ? " (latest valid)" : ""),
        el("dt", "Taken"), el("dd", `${stamp(snap.at)} (${ago(snap.at)})`),
        el("dt", "Photos"), el("dd", snap.assets == null ? "unknown" : count(snap.assets)),
        el("dt", "Library"), el("dd", listing.library_id || "–"),
        el("dt", "Backup folder"), el("dd", listing.root)),
      confirmLabel: replacing ? "Replace catalog" : "Restore catalog",
      typed: replacing ? "REPLACE" : null,
      destructive: replacing,
    });
    if (!ok) return;

    outcome = null;
    try {
      const r = await ctx.api.post("/api/backup/restore", {
        root: listing.root,
        snapshot: snap.name,
        replace: replacing,
        keep_settings: true,
      }, {expect: ["library_exists", "snapshot_not_found", "snapshot_invalid", "job_running", "root_offline", "marker_missing", "root_foreign", "fs_not_found"]});
      activeJob = {id: r.job_id, state: "queued", progress: {done: 0, total: 0}};
      panel.hidden = false;
      panel.update(activeJob);
      paint();
      followJob(ctx, r.job_id, async (j) => {
        activeJob = j;
        panel.update(j);
        if (!M.isTerminalJob(j)) return;
        if (j.state === "done") ctx.history?.clear("restore");
        try { await getPatient(ctx, "/api/status", {patience: 30000}); } catch { /* ignore */ }
        try { await getPatient(ctx, "/api/storage/roots", {patience: 30000}); } catch { /* ignore */ }
        await roots.refresh();
        if (j.state === "done" && j.result) {
          const res = j.result;
          node.dataset.outcome = "done";
          outcome = el("div.st-recovery-outcome",
            notice("good",
              el("strong", "Catalog restored: "),
              `${res.snapshot?.name || snap.name} · ${count(res.assets)} photos · library ${res.library_id}. Your storage folders and settings were kept. `,
              linkButton("Open Library", "#library", {glyph: "library", kind: "small"})),
            res.verify_job_id
              ? notice("attention", el("strong", "Reconcile running: "),
                "A quick verify started (", el("code", res.verify_job_id), ") to check the restored catalog against your drives. ",
                linkButton("Open Verify", "#storage/verify", {glyph: "shield", kind: "small"}))
              : notice("attention", el("strong", "Verify when ready: "),
                "Run Verify in Storage once both Working and Picked folders are online to reconcile any changes since the backup. ",
                linkButton("Open Verify", "#storage/verify", {glyph: "shield", kind: "small"})));
          if (onRestored) await onRestored(res);
          await load(true);
        } else {
          node.dataset.outcome = j.error?.error || j.state;
          outcome = notice("error",
            el("strong", "Restore failed: "),
            j.error ? `${j.error.message} (${j.error.error})` : j.state,
            ". Nothing was replaced; your previous catalog and settings are untouched.");
          paint();
        }
      }, {pollMs: 400});
    } catch (err) {
      outcome = notice("error", `Restore did not start: ${errorText(err)}`);
      paint();
    }
  }

  roots.on(() => {
    const p = backupRoot()?.path || null;
    if (p !== lastBackupPath) {
      load(false);
    } else {
      paint();
    }
  });

  return {node, load, get listing() { return listing; }, get selected() { return selected; }};
}
