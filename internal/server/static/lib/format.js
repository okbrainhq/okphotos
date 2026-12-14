// lib/format.js - number, size and time formatting. Pure functions (unit-tested under Node).

const nf = new Intl.NumberFormat("en-US");

export const count = (n) => (n == null ? "–" : nf.format(n));

export function plural(n, one, many = `${one}s`) {
  return `${count(n)} ${n === 1 ? one : many}`;
}

// Decimal units, as disks and file managers report them.
export function bytes(n) {
  if (n == null) return "–";
  if (n < 1000) return `${n} B`;
  const units = ["kB", "MB", "GB", "TB", "PB"];
  let v = n;
  let i = -1;
  do { v /= 1000; i++; } while (v >= 1000 && i < units.length - 1);
  return `${v >= 100 ? v.toFixed(0) : v >= 10 ? v.toFixed(1) : v.toFixed(2)} ${units[i]}`;
}

export function percent(done, total) {
  if (!total) return null;
  return Math.max(0, Math.min(100, (done / total) * 100));
}

// "2026-12-10T07:40:07Z" → "2026-12-10 07:40" in local time.
export function stamp(ts) {
  if (!ts) return "–";
  const d = new Date(ts);
  if (Number.isNaN(d.getTime())) return String(ts);
  const p = (x) => String(x).padStart(2, "0");
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`;
}

// Relative time for recent events: "just now", "4 min ago", "3 h ago", else the stamp.
export function ago(ts, now = Date.now()) {
  if (!ts) return "–";
  const t = new Date(ts).getTime();
  if (Number.isNaN(t)) return String(ts);
  const s = Math.round((now - t) / 1000);
  if (s < 0) return stamp(ts);
  if (s < 45) return "just now";
  if (s < 3600) return `${Math.round(s / 60)} min ago`;
  if (s < 86400) return `${Math.round(s / 3600)} h ago`;
  return stamp(ts);
}

export function duration(ms) {
  if (ms == null) return "–";
  const s = Math.round(ms / 1000);
  if (s < 60) return `${s} s`;
  if (s < 3600) return `${Math.floor(s / 60)} min ${s % 60} s`;
  return `${Math.floor(s / 3600)} h ${Math.floor((s % 3600) / 60)} min`;
}

export const titleCase = (s) => String(s || "").replace(/_/g, " ").replace(/^\w/, (c) => c.toUpperCase());

// Job kinds (API.md 2.3) as people read them.
export const JOB_TITLES = {
  import_scan: "Import scan",
  import: "Import",
  import_in_place: "Add in place",
  storage_apply: "Apply storage plan",
  storage_verify: "Verify storage",
  storage_probe: "Probe storage folder",
  previews_build: "Build missing previews",
  trash_empty: "Empty trash",
  backup: "Back up catalog",
  restore: "Restore catalog",
  catalog_rebuild: "Rebuild catalog",
  export: "Export",
};
export const jobTitle = (job) => JOB_TITLES[job?.kind] || titleCase(job?.kind || "job");

export function jobProgressText(job) {
  const p = job?.progress;
  if (!p) return "";
  const unit = p.unit === "bytes" ? null : p.unit;
  const part = p.total ? (unit ? `${count(p.done)} / ${count(p.total)} ${unit}` : `${bytes(p.done)} / ${bytes(p.total)}`)
    : (p.done ? (unit ? `${count(p.done)} ${unit}` : bytes(p.done)) : "");
  return [part, p.message].filter(Boolean).join(" · ");
}
