// modules/storage/model.js - the pure parts of the Storage, Backup and Settings modules (WP-D5):
// plan groups and what Apply may take, which roots an action needs, op and snapshot tones,
// probe and verify summaries, the settings diff, and the paging window of the virtual lists.
// No DOM, no fetch: unit-tested under Node (tests/ui/storage.test.mjs).

export const SYNC_KINDS = ["promote", "demote", "move", "sidecar_put", "trash"];
export const REPAIR_KINDS = ["restore", "adopt", "forget", "remove_part", "release_duplicate"];
export const TIER_ROLES = ["working", "picked"];
export const REQUIRED_ROLES = ["working", "picked", "backup"];
export const OPTIONAL_ROLES = ["previews"];
export const ROLES = ["working", "picked", "backup", "previews"];

// Group kinds as people read them (API.md 8.2, 8.6; PLAN 6.6).
export const KIND_META = {
  promote: {label: "Promotions", one: "promotion", desc: "Copy to the picked root, verify, then release the working copy."},
  demote: {label: "Demotions", one: "demotion", desc: "Copy back to the working root, verify, then release the picked copy. Lowers the replica count, so it waits for your approval."},
  move: {label: "Moves", one: "move", desc: "Rename inside the same root: folder changes and photos restored from the trash."},
  sidecar_put: {label: "Sidecar writes", one: "sidecar write", desc: "Rewrite the .okp sidecar beside the photo with its marks and edits."},
  trash: {label: "Trash", one: "trash move", desc: "Move into .okphotos/trash/ inside the same root. Nothing is deleted."},
  store: {label: "Stores", one: "store", desc: "Copy an imported file from the inbox to the working root."},
  restore: {label: "Restore", one: "restore", desc: "Write an intact SSD copy to the tier again (the bad copy goes to the trash)."},
  adopt: {label: "Adopt", one: "adoption", desc: "Catalog a file found on a tier root, in place."},
  forget: {label: "Forget", one: "forget", desc: "Remove assets with no intact copy anywhere from the catalog. Held: needs your approval."},
  remove_part: {label: "Remove leftovers", one: "leftover removal", desc: "Remove .part- files no live operation owns."},
  release_duplicate: {label: "Release duplicates", one: "duplicate release", desc: "Verify the copy in the wanted tier and remove the other one."},
};
export const kindLabel = (k) => KIND_META[k]?.label || String(k || "").replace(/_/g, " ");

// The roots an operation kind needs to be online. For move, sidecar and trash that is the root
// the asset is on, which an item tells (src/dst); a group of those kinds may be split.
export function rootsForKind(kind) {
  if (kind === "promote" || kind === "demote") return ["working", "picked"];
  if (kind === "store") return ["working"];
  return null; // depends on the item
}
export function rootsForItem(item) {
  const fixed = rootsForKind(item?.kind);
  if (fixed) return fixed;
  const r = new Set();
  if (item?.src?.root) r.add(item.src.root);
  if (item?.dst?.root) r.add(item.dst.root);
  return [...r];
}

// roots: [{role, state}] → Map role → state.
export function rootStates(roots) {
  const m = new Map();
  for (const r of roots || []) m.set(r.role, r.state);
  return m;
}
export const isOnline = (states, role) => states.get(role) === "online";

// Why an action that needs `roles` cannot run now, or null. "picked root offline", …
export function rootsProblem(states, roles) {
  const bad = roles.filter((r) => !isOnline(states, r));
  if (!bad.length) return null;
  return bad.map((r) => `${r} root ${states.get(r) || "unknown"}`).join(", ");
}

// A group whose every operation is blocked (its roots are not online) cannot be applied now:
// it is not offered (nothing is attempted on an offline root). A partly blocked group is offered;
// its blocked operations wait in `ops` and run when their root returns (API.md 8.3).
export function groupStatus(group, states) {
  const fixed = rootsForKind(group.kind);
  const problem = fixed ? rootsProblem(states, fixed) : null;
  // The live root states win over the plan's `blocked` count, which may predate a root event.
  const all = group.count > 0 && (group.blocked >= group.count || !!problem);
  return {
    empty: group.count === 0,
    held: !!group.held,
    fullyBlocked: !!all,
    partlyBlocked: !all && group.blocked > 0,
    reason: all ? (problem || "its root is not online") : group.blocked > 0 ? `${group.blocked} wait for a root that is not online` : null,
  };
}

// The groups the general Apply may take: not held, not empty, not fully blocked. Held groups
// (demote unless auto_demote, forget always) are never part of it: they have their own approval.
export function selectableKinds(plan, states) {
  return (plan?.groups || []).filter((g) => {
    const s = groupStatus(g, states);
    return !s.held && !s.empty && !s.fullyBlocked;
  }).map((g) => g.kind);
}

// The `kinds` of the general Apply request: the selection, in plan order, minus anything held or
// not selectable. Explicit (never the server default), so a held group can never slip in.
export function applyKinds(plan, selected, states) {
  const ok = new Set(selectableKinds(plan, states));
  return (plan?.groups || []).map((g) => g.kind).filter((k) => ok.has(k) && selected.has(k));
}

export function heldGroups(plan) {
  return (plan?.groups || []).filter((g) => g.held && g.count > 0);
}

export function totalsOf(plan, kinds) {
  let count = 0;
  let bytes = 0;
  for (const g of plan?.groups || []) if (kinds.includes(g.kind)) { count += g.count; bytes += g.bytes; }
  return {count, bytes};
}

// Op states (API.md 8.4) and their tones.
export const OP_STATES = ["queued", "running", "retrying", "blocked", "done", "failed", "skipped", "cancelled"];
export const LIVE_STATES = ["queued", "running", "retrying", "blocked"];
export function opTone(state) {
  return {done: "good", failed: "error", retrying: "attention", blocked: "attention", running: "info", queued: "", skipped: "dim", cancelled: "dim"}[state] ?? "";
}
export function jobTone(state) {
  return {done: "good", failed: "error", cancelled: "dim", running: "attention", queued: "attention"}[state] ?? "";
}
export const isTerminalJob = (j) => !!j && (j.state === "done" || j.state === "failed" || j.state === "cancelled");

// The result of an apply job (8.3) as display rows.
export function applyResultRows(result) {
  if (!result) return [];
  const rows = [
    {key: "done", label: "done", n: result.done, tone: "good"},
    {key: "failed", label: "failed", n: result.failed, tone: "error"},
    {key: "retrying", label: "retrying", n: result.retrying, tone: "attention"},
    {key: "blocked", label: "blocked", n: result.blocked, tone: "attention"},
    {key: "skipped", label: "skipped", n: result.skipped, tone: "dim"},
  ];
  return rows.filter((r) => r.n > 0 || r.key === "done");
}

// One line for a finished apply: done, failed with reason, retrying, blocked.
export function applyOutcome(job) {
  if (!job) return {tone: "", text: ""};
  const r = job.result;
  if (job.state === "failed") return {tone: "error", text: `Failed: ${job.error?.message || "unknown error"}${job.error?.error ? ` (${job.error.error})` : ""}`};
  if (job.state === "cancelled") return {tone: "attention", text: `Cancelled after ${r?.done ?? 0} of ${r?.ops ?? "?"} operations. Nothing was rolled back and nothing is lost.`};
  if (!r) return {tone: "", text: job.state};
  const parts = [`${r.done} of ${r.ops} done`];
  if (r.failed) parts.push(`${r.failed} failed`);
  if (r.retrying) parts.push(`${r.retrying} retrying`);
  if (r.blocked) parts.push(`${r.blocked} blocked`);
  if (r.skipped) parts.push(`${r.skipped} skipped`);
  const tone = r.failed ? "error" : r.retrying || r.blocked ? "attention" : "good";
  return {tone, text: parts.join(" · ")};
}

// Batch phases (the `batch` event): copy, then release, then done.
export const PHASES = ["copy", "release", "done"];
export function phaseIndex(phase) { return Math.max(0, PHASES.indexOf(phase)); }

// Probe (API.md 8.1).
export const PROBE_STEPS = {
  mkdir: {label: "Create a folder", required: true},
  put_small: {label: "Write a small file", required: true},
  put_large: {label: "Write a 64 MB file", required: true},
  fetch_small: {label: "Read the small file back, compare hashes", required: true},
  fetch_large: {label: "Read the 64 MB file back, compare hashes", required: true},
  mtime: {label: "Set and read the modification time", required: false},
  rename: {label: "Rename", required: true},
  remove: {label: "Remove", required: true},
  free_space: {label: "Read free space", required: false},
};
export const PROBE_ORDER = Object.keys(PROBE_STEPS);
// → {ok, failed: [step], warnings: [step], skipped: [name]} where skipped are the required steps
// the probe did not reach (omitted after a failed required step).
export function probeSummary(probe) {
  if (!probe) return null;
  const steps = probe.steps || [];
  const seen = new Set(steps.map((s) => s.name));
  const failed = steps.filter((s) => !s.ok && (PROBE_STEPS[s.name]?.required ?? true));
  const warnings = steps.filter((s) => !s.ok && PROBE_STEPS[s.name] && !PROBE_STEPS[s.name].required);
  const skipped = PROBE_ORDER.filter((n) => !seen.has(n));
  return {ok: !!probe.ok, failed, warnings, skipped};
}

// Verify findings (API.md 8.6).
export const FINDINGS = {
  missing: {label: "Missing", desc: "in the catalog, not on the root", repair: "restore or forget"},
  unknown: {label: "Unknown files", desc: "on a tier root, not in the catalog", repair: "adopt"},
  size_mismatch: {label: "Size mismatch", desc: "the stored size differs", repair: "restore or forget"},
  hash_mismatch: {label: "Hash mismatch", desc: "the bytes changed (deep verify)", repair: "restore or forget"},
  leftover_part: {label: "Leftover .part- files", desc: "from an interrupted write", repair: "remove"},
  both_tiers: {label: "In both tiers", desc: "a copy on each tier root", repair: "release the duplicate"},
  sidecar_stale: {label: "Stale sidecars", desc: "older than the catalog", repair: "a sidecar write in the normal plan"},
};
export function findingRows(findings) {
  return Object.keys(FINDINGS).map((k) => ({key: k, ...FINDINGS[k], n: findings?.[k] ?? 0}));
}
export const findingsTotal = (findings) => Object.values(findings || {}).reduce((s, n) => s + (Number(n) || 0), 0);

// Snapshots (API.md 9).
export function snapshotTone(state) {
  return {ok: "good", local: "attention", missing: "error", unverified: "info"}[state] ?? "";
}
export const SNAPSHOT_STATE_TEXT = {
  ok: "on the backup root, verified when written",
  local: "staged under STATE by a running backup, not yet verified on the backup root",
  missing: "recorded in the catalog, not found on the root",
  unverified: "found on the root without a catalog record; restore checks it",
};

// Settings (API.md 10): the smallest patch that turns `before` into `after` (objects merge on
// the server, other values replace).
export function settingsPatch(before, after) {
  const out = {};
  for (const [k, v] of Object.entries(after || {})) {
    const b = before?.[k];
    if (v && typeof v === "object" && !Array.isArray(v) && b && typeof b === "object" && !Array.isArray(b)) {
      const sub = settingsPatch(b, v);
      if (Object.keys(sub).length) out[k] = sub;
    } else if (JSON.stringify(v) !== JSON.stringify(b)) {
      out[k] = v;
    }
  }
  return out;
}
export function getPath(obj, dotted) {
  return String(dotted).split(".").reduce((o, k) => (o == null ? undefined : o[k]), obj);
}
export function setPath(obj, dotted, value) {
  const keys = String(dotted).split(".");
  let o = obj;
  for (const k of keys.slice(0, -1)) {
    if (!o[k] || typeof o[k] !== "object") o[k] = {};
    o = o[k];
  }
  o[keys.at(-1)] = value;
  return obj;
}
export const clone = (x) => JSON.parse(JSON.stringify(x ?? null));

// Cache caps are edited in GB (decimal, like the sizes shown everywhere) and sent as bytes.
export const GB = 1e9;
export const GIB = 1073741824;
export function gbToBytes(text) {
  const s = String(text ?? "").trim();
  if (!s) return null;
  const v = Number(s);
  if (!Number.isFinite(v) || v < 0) return null;
  return Math.round(v * GB);
}
export const bytesToGb = (n) => (n == null ? "" : String(Math.round((n / GB) * 100) / 100));

// Client-side checks of a settings field before saving; the server's 400 (with `param`) is the
// authority. Returns an error text or null.
export function checkHHMM(v) { return /^([01]\d|2[0-3]):[0-5]\d$/.test(String(v)) ? null : "Use HH:MM, 24-hour."; }
export function checkInt(v, lo, hi) {
  return Number.isInteger(v) && v >= lo && v <= hi ? null : `A whole number from ${lo} to ${hi}.`;
}

// Root paths (API.md 8.1): the rules the client can check before the server does.
// Validate the raw segments before any URL parser can collapse dot paths.
function diskKey(s) {
  const match = /^okdisk:\/\/(\[[a-f\d:.]+\]|[a-z\d.-]+)(?::(\d+))?\/(.+)$/i.exec(s);
  if (!match || /[?#]|%2f/i.test(s)) return null;
  const port = Number(match[2] || 8773);
  if (port < 1 || port > 65535) return null;
  const host = match[1].toLowerCase();
  if (!host.startsWith("[") && host.split(".").some((part) => !part || part.length > 63 || /^-|-$/.test(part))) return null;
  try {
    if (host.startsWith("[")) new URL(`http://${host}`); // validate IPv6, no network access
    const path = decodeURIComponent(match[3]);
    if (/[\\\x00-\x1f\x7f-\x9f]/.test(path) || path.split("/").some((part) => !part || part === "." || part === "..")) return null;
    return `okdisk://${host}:${port}/${path}`;
  } catch { return null; }
}
export function checkRootPath(p, {optional = false} = {}) {
  const s = String(p || "").trim();
  if (!s) return optional ? null : "A path is required.";
  if (s.startsWith("okdisk://")) return diskKey(s) ? null : "Use okdisk://host:8773/Share or a clean subfolder (no trailing slash).";
  if (!s.startsWith("/")) return "Use an absolute path or okdisk://host/Share.";
  if (s.length > 1 && s.endsWith("/")) return "Remove the trailing slash.";
  if (/\/\/|\/\.\.?(\/|$)/.test(s)) return "Use a clean path (no //, . or ..).";
  return null;
}
export function overlapProblem(paths) {
  paths = Object.fromEntries(Object.entries(paths).map(([role, path]) => [role, diskKey(path) || path]));
  const inside = (a, b) => a === b || a.startsWith(`${b}/`);
  const roles = Object.keys(paths);
  for (const a of roles) for (const b of roles) {
    if (a !== b && paths[a] && paths[b] && inside(paths[a], paths[b])) return {role: a, other: b, text: paths[a] === paths[b] ? `Same folder as ${b}.` : `Inside the ${b} folder.`};
  }
  return null;
}

// Virtual lists: which rows to show and which pages to load.
// → {first, last} indexes of the rows to render (inclusive), clamped to [0, total-1].
export function visibleRange(scrollTop, viewport, rowHeight, total, overscan = 6) {
  if (total <= 0) return {first: 0, last: -1};
  const first = Math.max(0, Math.floor(scrollTop / rowHeight) - overscan);
  const last = Math.min(total - 1, Math.ceil((scrollTop + viewport) / rowHeight) + overscan);
  return {first, last: Math.max(first - 1, last)};
}
