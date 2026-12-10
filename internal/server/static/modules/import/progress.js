// modules/import/progress.js - the import's live progress (job events, 2.3, and `import` events,
// API.md 2: files, bytes, rate, current file, stored count, back-pressure pause and its
// reason), the final result summary (the job result of POST /api/import or of add in place,
// API.md 7) and the damaged-file report dialog.
import {el, setText, render} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {progressBar, button} from "../../lib/components.js";
import {bytes, count, plural} from "../../lib/format.js";
import {resultSummary, damagedReport, eta} from "./model.js";

function stat(label) {
  const value = el("strong.imp-stat-value", "–");
  const node = el("div.imp-stat", el("span.imp-stat-label", label), value);
  node.set = (v) => setText(value, v);
  return node;
}

// The progress card of a running import or add-in-place job.
export function createProgress({onCancel, keys}) {
  const title = el("h2", "Importing");
  const stateBadge = el("span.badge.attention", "running");
  const bar = progressBar({label: "Import progress"});
  const files = stat("Files");
  const data = stat("Data");
  const rate = stat("Rate");
  const left = stat("Time left");
  const stored = stat("Stored on working root");
  const current = el("p.imp-current", el("span.muted", "Current file "), el("code", "–"));
  const pauseBox = el("div.imp-pause", {role: "status", hidden: true});
  const cancelBtn = button("Cancel import", () => onCancel?.(), {kind: "destructive", glyph: "stop", keys: keys.cancel});
  const node = el("section.imp-progress.card", {"aria-label": "Import progress"},
    el("div.card-head.split", el("div", title, el("p.imp-progress-sub", "")), stateBadge),
    el("div.inset", bar, el("div.imp-stats", files, data, rate, left, stored), current, pauseBox, el("div.actions", cancelBtn)));
  const sub = node.querySelector(".imp-progress-sub");

  return {
    node,
    // v: {title, subtitle, filesDone, filesTotal, bytesDone, bytesTotal, rate, stored, message,
    //     paused: null | {title, detail, facts}, cancelling, unit, inPlace}
    set(v) {
      setText(title, v.title);
      setText(sub, v.subtitle || "");
      const byBytes = v.bytesTotal > 0;
      bar.set({done: byBytes ? v.bytesDone : v.filesDone, total: byBytes ? v.bytesTotal : v.filesTotal, tone: v.paused ? "attention" : ""});
      files.set(v.filesTotal ? `${count(v.filesDone)} / ${count(v.filesTotal)}` : count(v.filesDone));
      data.set(v.bytesTotal ? `${bytes(v.bytesDone)} / ${bytes(v.bytesTotal)}` : "–");
      rate.set(v.rate ? `${bytes(Math.max(0, v.rate.bytesPerSec))}/s · ${v.rate.filesPerSec.toFixed(1)} files/s` : "–");
      left.set(v.paused ? "paused" : v.rate ? eta(v.rate.etaSec) : "–");
      stored.set(v.stored == null ? "–" : count(v.stored));
      stored.hidden = !!v.inPlace;
      data.hidden = !!v.inPlace;
      rate.hidden = !!v.inPlace;
      left.hidden = !!v.inPlace;
      setText(current.querySelector("code"), v.message || "–");
      stateBadge.className = `badge ${v.cancelling ? "error" : v.paused ? "attention" : "good"}`;
      setText(stateBadge, v.cancelling ? "cancelling" : v.paused ? "paused" : v.queued ? "queued" : "running");
      if (v.paused) {
        pauseBox.hidden = false;
        render(pauseBox, icon("pause"), el("div",
          el("strong", v.paused.title), el("p", v.paused.detail),
          v.paused.facts?.length ? el("p.muted", v.paused.facts.join(" · ")) : null));
      } else pauseBox.hidden = true;
      cancelBtn.disabled = !!v.cancelling;
      setText(cancelBtn.querySelector("span"), v.inPlace ? "Cancel add in place" : "Cancel import");
    },
    focusCancel() { cancelBtn.focus(); },
  };
}

// The result of a finished, cancelled or failed import. job: the final job (2.3); context:
// {dest, source, inPlace}. Actions: onShow (Library), onNew, onReport.
export function resultView(job, {dest, source, inPlace = false, onShow, onNew, onReport, onRescan, keys}) {
  const r = job.result;
  const s = inPlace ? null : resultSummary(r);
  const state = job.state;
  const tone = state === "done" ? (s?.failed ? "attention" : "good") : state === "cancelled" ? "attention" : "error";
  const what = inPlace ? "Add in place" : "Import";
  const heading = state === "done" ? `${what} finished` : state === "cancelled" ? `${what} cancelled` : `${what} failed`;
  const lines = [];
  if (job.error) {
    lines.push(el("p.imp-result-error.error", job.error.error === "interrupted"
      ? "The daemon stopped while the import ran. It resumes the import by itself as a new job when it starts again; this page follows it."
      : `${job.error.message} (${job.error.error})`));
  }
  if (state === "cancelled" && !inPlace) lines.push(el("p.muted", "Files already copied were finished and are in the library; files not copied yet were left out. Nothing on the source changed."));
  const metric = (label, v, cls = "") => el("div.imp-metric", {class: cls || null}, el("strong", count(v)), el("span", label));
  let metrics;
  if (inPlace) {
    metrics = el("div.imp-metrics",
      metric("added", r?.added ?? 0, "good"),
      metric("already catalogued", r?.known ?? 0),
      metric("damaged", r?.damaged?.length ?? 0, r?.damaged?.length ? "error" : ""),
      metric("failed", r?.failed?.length ?? 0, r?.failed?.length ? "error" : ""));
  } else if (s) {
    metrics = el("div.imp-metrics",
      metric("imported", s.imported, "good"),
      metric("duplicates skipped", s.duplicates),
      metric("left out by you", s.excluded),
      metric("renamed (name taken)", s.collisions, s.collisions ? "attention" : ""),
      metric(`damaged (${s.truncated} imported, ${s.empty} empty)`, s.damaged, s.damaged ? "error" : ""),
      metric("failed", s.failed, s.failed ? "error" : ""));
  }
  const details = [];
  const failed = r?.failed || [];
  if (failed.length) {
    details.push(el("details.disclosure.imp-detail", {open: true}, el("summary", `${plural(failed.length, "file")} failed`),
      el("ul.imp-list", failed.slice(0, 200).map((f) => el("li", el("code", f.rel), ` ${f.message} (${f.error})`)),
        failed.length > 200 ? el("li.muted", `… and ${count(failed.length - 200)} more`) : null)));
  }
  const coll = r?.collisions || [];
  if (coll.length) {
    details.push(el("details.disclosure.imp-detail", el("summary", `${plural(coll.length, "file")} renamed because the name was taken`),
      el("ul.imp-list", coll.slice(0, 200).map((c) => el("li", el("code", c.rel), " → ", el("code", c.dest_name))),
        coll.length > 200 ? el("li.muted", `… and ${count(coll.length - 200)} more`) : null)));
  }
  const damaged = r?.damaged || [];
  const actions = el("div.actions");
  const showable = state !== "failed" || (r && ((r.imported ?? r.added ?? 0) > 0));
  if (onShow && showable) actions.append(button("Show in Library", onShow, {kind: "primary", glyph: "library", keys: keys.show, cls: "imp-show"}));
  if (damaged.length) actions.append(button(`Damaged-file report (${count(damaged.length)})`, () => onReport?.(damaged), {glyph: "warn", keys: keys.report}));
  if (onRescan && state !== "done") actions.append(button("Scan again", onRescan, {glyph: "refresh", title: "A new scan of the same source finds what is already imported as duplicates"}));
  actions.append(button("New import", onNew, {glyph: "plus", keys: keys.reset}));
  const where = inPlace ? `Library folder ${dest || "(whole root)"}` : `${source || "?"} → ${dest ? `library folder ${dest}` : "top level of the library"}`;
  return el("section.imp-result.card", {dataset: {state, tone}, "aria-label": heading},
    el("div.card-head.split", el("div", el("h2", heading), el("p", where)), el("span", {class: `badge ${tone}`}, state)),
    el("div.inset", lines, metrics, details, actions));
}

// The damaged-file report: a dialog with the list and a Copy button. entries: scan items or
// a result's damaged list.
export function openDamagedReport(ui, entries, {source = null} = {}) {
  const text = damagedReport(entries, {source});
  const rows = entries.filter((e) => e.damaged);
  const area = el("textarea.imp-report-text", {readonly: true, rows: String(Math.min(14, rows.length + 2)), spellcheck: "false", "aria-label": "Damaged files, one per line"});
  area.value = text;
  const status = el("p.muted.imp-report-status", {role: "status"}, "");
  const table = el("div.imp-report-scroll", el("table.table.dense.imp-report-table",
    el("thead", el("tr", el("th", "File"), el("th", "Problem"), el("th", "What happens"))),
    el("tbody", rows.slice(0, 500).map((e) => el("tr",
      el("td", el("code", e.rel)),
      el("td", e.damaged === "empty" ? "empty (0 bytes)" : e.damaged),
      el("td", e.damaged === "empty" ? "reported, not imported" : e.asset_id != null ? `imported as asset ${e.asset_id}, flagged, never promoted` : "imported, flagged, never promoted"))))));
  const body = el("div.imp-report", el("p", "Damaged files: an empty file is reported and skipped; a truncated file is imported, flagged as damaged and stays in the working tier."), table, area, status);
  return ui.dialog({
    title: `${plural(rows.length, "damaged file")}`, body, size: "lg", cls: "imp-report-dialog", initialFocus: area,
    actions: [
      {label: "Copy list", glyph: "copy", closes: false, run: async () => {
        area.focus();
        area.select();
        try { await navigator.clipboard.writeText(text); status.textContent = "Copied to the clipboard."; } catch {
          status.textContent = document.execCommand?.("copy") ? "Copied to the clipboard." : "Selected: press Ctrl+C to copy.";
        }
      }},
      {label: "Close", value: null, kind: "primary"},
    ],
  });
}
