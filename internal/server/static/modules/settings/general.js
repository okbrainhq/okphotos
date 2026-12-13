// modules/settings/general.js - the settings object (API.md 10) without the backup part (that is
// in Backup): apply policy, auto_demote, verify, transfers and watchdog, deep verify, cache caps
// and the inbox high-water mark; plus where STATE and CACHE are. Save sends only what changed
// (PUT merges); a 400 lands on the field its dotted `param` names.
import {el, setText, render} from "../../lib/dom.js";
import {button, segmented, checkbox, select} from "../../lib/components.js";
import {bytes} from "../../lib/format.js";
import * as M from "../storage/model.js";
import {errorText, notice, getPatient, unavailableState} from "../storage/shared.js";
import {formField, numberInput, timeInput, showFieldError, clearFieldErrors} from "../storage/form.js";

const CAPS = [
  ["originals_cap_bytes", "Originals cache", "Fetched originals (Develop, export); 0 = on-demand only (removed after upload/use)", 0],
  ["previews_cap_bytes", "Previews cache", "Rendered 2048 px previews; 0 = on-demand only", 0],
  ["embedded_cap_bytes", "Embedded previews cache", "Camera previews; 0 = on-demand only", 0],
  ["proxies_cap_bytes", "Proxies cache", "Develop proxies; 0 = disabled", 0],
  ["inbox_min_free_bytes", "Inbox: keep free on the STATE disk", "Import pauses below this; at least 1 GiB (1.08 GB)", 1.08],
];

export function createGeneralForm(ctx, {keys = {}} = {}) {
  let saved = null; // the settings object as last read or saved
  const policy = segmented([{value: "manual", label: "Manual"}, {value: "scheduled", label: "Scheduled"}, {value: "idle", label: "When idle"}], {label: "Apply policy", onChange: () => paintPolicy()});
  const applyAt = timeInput({label: "Daily apply time"});
  const idle = numberInput({min: 1, max: 1440, label: "Idle minutes"});
  const autoDemote = checkbox("Let scheduled and idle applies include demotions (auto_demote)");
  const verify = select([{value: "hash", label: "hash: fetch and compare SHA-256 (default)"}, {value: "size", label: "size: compare sizes only (weak)"}], {label: "Verification of stored copies"});
  const transfers = numberInput({min: 1, max: 8, label: "Transfers per root"});
  const watchdog = numberInput({min: 5, max: 600, label: "Watchdog seconds"});
  const deepMode = segmented([{value: "off", label: "Off"}, {value: "nightly", label: "Nightly slice"}], {label: "Deep verify schedule", onChange: () => paintPolicy()});
  const deepAt = timeInput({label: "Deep verify time"});
  const deepSlice = numberInput({min: 5, max: 600, label: "Deep verify slice minutes"});
  const caps = new Map(CAPS.map(([k, label, _hint, min]) => [k, numberInput({min, step: "any", label: `${label} in GB`})]));

  const f = {
    policy: formField("Apply policy", policy, {param: "apply.policy", hint: "Manual: review and click Apply. Copies of new imports always start at once."}),
    at: formField("Apply at (local)", applyAt, {param: "apply.at", hint: "Local time of this machine"}),
    idle: formField("After idle (minutes)", idle, {param: "apply.idle_minutes", hint: "1 to 1440 minutes without input"}),
    autoDemote: formField("Demotions", autoDemote, {param: "auto_demote", hint: "Off: demotions always wait for your approval in Storage."}),
    verify: formField("Verify stored copies by", verify, {param: "verify"}),
    transfers: formField("Transfers per root", transfers, {param: "transfers_per_root", hint: "1 to 8"}),
    watchdog: formField("Watchdog (seconds)", watchdog, {param: "watchdog_seconds", hint: "5 to 600: a call without progress this long marks the root stalled"}),
    deepMode: formField("Deep verify", deepMode, {param: "deep_verify.mode", hint: "Nightly re-hashes a slice of the originals and resumes the next night."}),
    deepAt: formField("Deep verify at (local)", deepAt, {param: "deep_verify.at"}),
    deepSlice: formField("Slice (minutes)", deepSlice, {param: "deep_verify.slice_minutes", hint: "5 to 600"}),
  };
  const capFields = new Map(CAPS.map(([k, label, hint]) => [k, formField(`${label} (GB)`, caps.get(k), {param: `cache.${k}`, hint})]));
  const weakNote = el("p.attention.st-weak", {hidden: true}, "size only compares sizes: a copy with the right size and wrong bytes passes. Choose it only if hashing through the mount is too slow.");
  verify.addEventListener("change", () => { weakNote.hidden = verify.value !== "size"; });
  const status = el("span.st-form-status.muted");
  const saveBtn = button("Save settings", () => save(), {kind: "primary", glyph: "check", keys: keys.save || null, cls: "st-save-settings"});
  const resetBtn = button("Revert", () => fill(), {kind: "quiet"});
  const locations = el("div.st-locations");
  const body = el("div.st-form",
    el("fieldset.st-fieldset", el("legend", "Apply"), el("div.st-form-grid", f.policy, f.at, f.idle, f.autoDemote)),
    el("fieldset.st-fieldset", el("legend", "Transfers and verification"), el("div.st-form-grid", f.verify, f.transfers, f.watchdog), weakNote),
    el("fieldset.st-fieldset", el("legend", "Deep verify"), el("div.st-form-grid", f.deepMode, f.deepAt, f.deepSlice)),
    el("fieldset.st-fieldset", el("legend", "SSD cache"), el("div.st-form-grid", [...capFields.values()])),
    el("p.muted", "Backup schedule and retention are set in ", el("a", {href: "#backup"}, "Backup"), "."),
    el("div.st-form-foot", saveBtn, resetBtn, status));
  const node = el("div.st-general",
    el("div.card.st-settings-form", el("div.card-head", el("h2", "Storage behaviour"), el("p", "How and when the plan is applied, how copies are verified, and the cache sizes.")), el("div.inset", body)),
    el("div.card", el("div.card-head", el("h2", "Local folders"), el("p", "STATE holds the catalog and the inbox; CACHE holds thumbnails, previews and fetched originals. Both must be on a local disk; they are set when the daemon starts (--state, --cache).")), el("div.inset", locations)));

  function paintPolicy() {
    f.at.hidden = policy.value !== "scheduled";
    f.idle.hidden = policy.value !== "idle";
    f.deepAt.hidden = f.deepSlice.hidden = deepMode.value !== "nightly";
  }

  function fill() {
    if (!saved) return;
    clearFieldErrors(body);
    policy.set(saved.apply.policy);
    applyAt.value = saved.apply.at;
    idle.value = saved.apply.idle_minutes;
    autoDemote.input.checked = !!saved.auto_demote;
    verify.value = saved.verify;
    weakNote.hidden = saved.verify !== "size";
    transfers.value = saved.transfers_per_root;
    watchdog.value = saved.watchdog_seconds;
    deepMode.set(saved.deep_verify.mode);
    deepAt.value = saved.deep_verify.at;
    deepSlice.value = saved.deep_verify.slice_minutes;
    for (const [k, input] of caps) input.value = M.bytesToGb(saved.cache[k]);
    paintPolicy();
    setText(status, "");
  }

  // The form as a settings object (only the keys this form owns), with client-side checks.
  function read() {
    const errors = [];
    const num = (input, field, lo, hi) => {
      const v = Number(input.value);
      const e = input.value.trim() === "" ? "Required." : M.checkInt(v, lo, hi);
      if (e) errors.push([field, e]);
      return v;
    };
    const time = (input, field) => { const e = M.checkHHMM(input.value); if (e) errors.push([field, e]); return input.value; };
    const out = {
      apply: {policy: policy.value, at: policy.value === "scheduled" ? time(applyAt, f.at) : saved.apply.at, idle_minutes: policy.value === "idle" ? num(idle, f.idle, 1, 1440) : saved.apply.idle_minutes},
      auto_demote: autoDemote.input.checked,
      verify: verify.value,
      transfers_per_root: num(transfers, f.transfers, 1, 8),
      watchdog_seconds: num(watchdog, f.watchdog, 5, 600),
      deep_verify: {mode: deepMode.value, at: deepMode.value === "nightly" ? time(deepAt, f.deepAt) : saved.deep_verify.at, slice_minutes: deepMode.value === "nightly" ? num(deepSlice, f.deepSlice, 5, 600) : saved.deep_verify.slice_minutes},
      cache: {},
    };
    for (const [k, input] of caps) {
      const b = M.gbToBytes(input.value);
      if (b === null) errors.push([capFields.get(k), "A size in GB."]);
      out.cache[k] = b ?? saved.cache[k];
    }
    return {value: out, errors};
  }

  async function save() {
    if (!saved) return;
    clearFieldErrors(body);
    const {value, errors} = read();
    if (errors.length) {
      for (const [field, e] of errors) field.setError(e);
      errors[0][0].querySelector("input, select, button")?.focus();
      return;
    }
    const patch = M.settingsPatch(saved, value);
    if (!Object.keys(patch).length) { setText(status, "Nothing changed."); return; }
    saveBtn.disabled = true;
    try {
      saved = await ctx.api.put("/api/settings", patch, {expect: ["bad_request"]});
      fill();
      setText(status, `Saved ${new Date().toLocaleTimeString()}: ${Object.keys(patch).join(", ")}.`);
      status.dataset.saved = String(Date.now());
    } catch (err) {
      if (!showFieldError(body, err)) setText(status, `Not saved: ${errorText(err)}`);
      status.dataset.error = err?.data?.param || err?.code || "error";
    } finally {
      saveBtn.disabled = false;
    }
  }

  async function paintLocations() {
    try {
      const [st, cache] = await Promise.all([getPatient(ctx, "/api/status"), getPatient(ctx, "/api/storage/cache").catch(() => null)]);
      const disk = (name, path, d) => el("div.st-disk", el("strong", name), el("span", path), d ? el("span.muted", `${bytes(d.free_bytes)} free of ${bytes(d.total_bytes)}`) : null);
      render(locations, el("div.st-disks", disk("STATE", st.state_dir, cache?.disks?.state), disk("CACHE", st.cache_dir, cache?.disks?.cache)));
    } catch (err) {
      if (err?.name !== "AbortError") render(locations, notice("error", errorText(err)));
    }
  }

  async function load() {
    try {
      saved = await getPatient(ctx, "/api/settings");
      fill();
    } catch (err) {
      if (err?.name === "AbortError") return;
      render(node.firstChild.querySelector(".inset"), unavailableState(err, {what: "Settings", retry: () => load()}));
    }
    paintLocations();
  }

  ctx.events.on("settings", async () => {
    // Another tab (or a restore) changed the settings: take them unless this form has edits.
    try {
      const next = await getPatient(ctx, "/api/settings");
      const dirty = saved && Object.keys(M.settingsPatch(saved, read().value)).length > 0;
      saved = next;
      if (!dirty) fill();
    } catch { /* keep */ }
  });

  return {node, load, save, get saved() { return saved; }};
}
