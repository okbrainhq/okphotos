// modules/export/naming.js - Lightroom-like export filename templates (pure logic, no DOM;
// mirrors internal/develop/export_presets.go and is unit-tested under Node).
//
// Supported tokens:
//   {original}        original asset filename without extension
//   {custom}          user-supplied custom text
//   {date}            capture date YYYY-MM-DD (falls back to import date, else "undated")
//   {date:YYYYMMDD}   compact capture date YYYYMMDD
//   {seq}             zero-padded sequence number using seq_pad (1..6, default 3)
//   {seq:N}           zero-padded sequence number with explicit width N (1..6)

export const NAMING_LIMITS = Object.freeze({
  template: 200,
  custom_text: 100,
  seq_start: [1, 999999],
  seq_pad: [1, 6],
  filename_bytes: 255,
});

export const NAMING_TOKENS = Object.freeze([
  Object.freeze({token: "{original}", label: "Original name", hint: "Original filename without extension"}),
  Object.freeze({token: "{custom}", label: "Custom text", hint: "Custom text below"}),
  Object.freeze({token: "{date}", label: "Date", hint: "Capture date (YYYY-MM-DD)"}),
  Object.freeze({token: "{seq}", label: "Sequence", hint: "Padded sequence number"}),
]);

export const DEFAULT_NAMING = Object.freeze({
  template: "{original}",
  custom_text: "",
  seq_start: 1,
  seq_pad: 3,
});

const SAMPLE_ASSETS = [
  {name: "L1000001.DNG", captured_at: "2026-10-14T12:00:00"},
  {name: "L1000002.DNG", captured_at: "2026-10-14T12:01:00"},
];

const isInt = (v) => typeof v === "number" && Number.isInteger(v);
const inRange = (v, [lo, hi]) => isInt(v) && v >= lo && v <= hi;
const hasControl = (s) => /[\x00-\x1f\x7f]/.test(s);
const hasPathSep = (s) => /[/\\]/.test(s);
const utf8Bytes = (s) => new TextEncoder().encode(s).length;

export function normaliseNaming(raw) {
  const n = {...DEFAULT_NAMING};
  if (!raw || typeof raw !== "object") return n;
  if (typeof raw.template === "string" && raw.template !== "") n.template = raw.template;
  if (typeof raw.custom_text === "string") n.custom_text = raw.custom_text;
  if (inRange(raw.seq_start, NAMING_LIMITS.seq_start)) n.seq_start = raw.seq_start;
  if (inRange(raw.seq_pad, NAMING_LIMITS.seq_pad)) n.seq_pad = raw.seq_pad;
  return n;
}

// True when naming produces the exact existing default behavior (original stem + ext), so
// POST /api/export can omit `naming` to keep the legacy request shape untouched.
export function isDefaultNaming(raw) {
  if (!raw || typeof raw !== "object") return true;
  const t = typeof raw.template === "string" ? raw.template : "";
  return t === "" || t === "{original}";
}

export function parseTemplate(tmpl) {
  const s = String(tmpl ?? "");
  const parts = [];
  for (let i = 0; i < s.length;) {
    const open = s.indexOf("{", i);
    const close = s.indexOf("}", i);
    if (close >= 0 && (open < 0 || close < open)) return {parts: null, error: "Unexpected '}' in naming template."};
    if (open < 0) {
      parts.push({kind: "literal", text: s.slice(i)});
      break;
    }
    if (open > i) parts.push({kind: "literal", text: s.slice(i, open)});
    const end = s.indexOf("}", open + 1);
    if (end < 0) return {parts: null, error: "Unclosed '{' in naming template."};
    const tok = s.slice(open + 1, end);
    if (tok.includes("{")) return {parts: null, error: "Nested '{' in naming template."};
    if (tok === "original" || tok === "custom" || tok === "date") {
      parts.push({kind: tok});
    } else if (tok === "date:YYYYMMDD") {
      parts.push({kind: "date_compact"});
    } else if (tok === "seq") {
      parts.push({kind: "seq", pad: 0});
    } else if (tok.startsWith("seq:")) {
      const wStr = tok.slice(4);
      const w = /^\d+$/.test(wStr) ? Number(wStr) : NaN;
      if (!inRange(w, NAMING_LIMITS.seq_pad) || String(w) !== wStr) {
        return {parts: null, error: `Invalid sequence token {${tok}}: padding must be 1 to 6.`};
      }
      parts.push({kind: "seq", pad: w});
    } else {
      return {parts: null, error: `Unknown token {${tok}}. Use {original}, {custom}, {date}, or {seq}.`};
    }
    i = end + 1;
  }
  return {parts, error: null};
}

function dateParts(asset) {
  for (const raw of [asset?.captured_at, asset?.imported_at]) {
    if (typeof raw === "string" && /^\d{4}-\d{2}-\d{2}/.test(raw)) {
      const d = raw.slice(0, 10);
      return {dash: d, compact: d.replace(/-/g, "")};
    }
  }
  return {dash: "undated", compact: "undated"};
}

function originalStem(name) {
  const s = String(name || "L1000001.DNG");
  const dot = s.lastIndexOf(".");
  return dot > 0 ? s.slice(0, dot) : s;
}

function usesOnlyCustom(parts) {
  let hasCustom = false;
  for (const p of parts) {
    if (p.kind === "custom") { hasCustom = true; continue; }
    if (p.kind === "literal" && !p.text.trim()) continue;
    return false;
  }
  return hasCustom;
}

export function renderFilename(naming, asset, seq, ext = ".jpg") {
  const tmpl = String(naming?.template ?? "") || "{original}";
  const parsed = parseTemplate(tmpl);
  if (parsed.error) return {name: null, error: parsed.error};
  const custom = String(naming?.custom_text ?? "");
  const padDefault = inRange(naming?.seq_pad, NAMING_LIMITS.seq_pad) ? naming.seq_pad : DEFAULT_NAMING.seq_pad;
  const orig = originalStem(asset?.name);
  const {dash, compact} = dateParts(asset);
  let out = "";
  for (const p of parsed.parts) {
    if (p.kind === "literal") out += p.text;
    else if (p.kind === "original") out += orig;
    else if (p.kind === "custom") out += custom;
    else if (p.kind === "date") out += dash;
    else if (p.kind === "date_compact") out += compact;
    else if (p.kind === "seq") out += String(seq).padStart(p.pad || padDefault, "0");
  }
  const stem = out.trim();
  if (!stem) return {name: null, error: "Naming template produces an empty filename."};
  if (stem === "." || stem === ".." || stem.startsWith(".")) {
    return {name: null, error: "Filename must not be '.', '..' or start with '.'."};
  }
  if (hasPathSep(stem)) return {name: null, error: "Filename must not contain path separators (/ or \\)."};
  if (hasControl(stem)) return {name: null, error: "Filename must not contain control characters."};
  const name = stem + ext;
  if (utf8Bytes(name) > NAMING_LIMITS.filename_bytes) {
    return {name: null, error: `Filename exceeds ${NAMING_LIMITS.filename_bytes} bytes.`};
  }
  return {name, error: null};
}

export function validateNaming(raw, {ext = ".jpg"} = {}) {
  const errors = {};
  const tmpl = typeof raw?.template === "string" ? (raw.template === "" ? "{original}" : raw.template) : "{original}";
  const custom = typeof raw?.custom_text === "string" ? raw.custom_text : "";
  const seqStart = raw?.seq_start ?? DEFAULT_NAMING.seq_start;
  const seqPad = raw?.seq_pad ?? DEFAULT_NAMING.seq_pad;

  if ([...tmpl].length > NAMING_LIMITS.template) errors.naming = `Template is at most ${NAMING_LIMITS.template} characters.`;
  else if (hasControl(tmpl)) errors.naming = "Template must not contain control characters.";
  else if (hasPathSep(tmpl)) errors.naming = "Template must not contain path separators (/ or \\).";

  if ([...custom].length > NAMING_LIMITS.custom_text) errors.custom_text = `Custom text is at most ${NAMING_LIMITS.custom_text} characters.`;
  else if (hasControl(custom)) errors.custom_text = "Custom text must not contain control characters.";
  else if (hasPathSep(custom)) errors.custom_text = "Custom text must not contain path separators (/ or \\).";

  if (!inRange(seqStart, NAMING_LIMITS.seq_start)) errors.seq_start = "Start number is a whole number from 1 to 999,999.";
  if (!inRange(seqPad, NAMING_LIMITS.seq_pad)) errors.seq_pad = "Digits must be from 1 to 6.";

  if (!errors.naming) {
    const parsed = parseTemplate(tmpl);
    if (parsed.error) {
      errors.naming = parsed.error;
    } else if (!errors.custom_text && !errors.seq_start && !errors.seq_pad) {
      const rendered = renderFilename({template: tmpl, custom_text: custom, seq_start: seqStart, seq_pad: seqPad}, SAMPLE_ASSETS[0], seqStart, ext);
      if (rendered.error) {
        if (!custom.trim() && usesOnlyCustom(parsed.parts)) errors.custom_text = "Enter custom text for this template.";
        else errors.naming = rendered.error;
      }
    }
  }
  return errors;
}

export function previewFilenames(naming, samples = null, ext = ".jpg") {
  const list = Array.isArray(samples) && samples.length ? samples.slice(0, 2) : SAMPLE_ASSETS;
  const errs = validateNaming(naming, {ext});
  const firstErr = errs.naming || errs.custom_text || errs.seq_start || errs.seq_pad || null;
  if (firstErr) return {names: [], error: firstErr};
  const start = inRange(naming?.seq_start, NAMING_LIMITS.seq_start) ? naming.seq_start : DEFAULT_NAMING.seq_start;
  const names = [];
  for (let i = 0; i < list.length; i++) {
    const r = renderFilename(naming, list[i], start + i, ext);
    if (r.error) return {names: [], error: r.error};
    names.push(r.name);
  }
  return {names, error: null};
}

export function insertToken(template, token, selStart = null, selEnd = null) {
  const s = String(template ?? "");
  if (typeof selStart === "number" && typeof selEnd === "number" && selStart >= 0 && selEnd >= selStart && selEnd <= s.length) {
    const before = s.slice(0, selStart);
    const after = s.slice(selEnd);
    const value = before + token + after;
    const caret = before.length + token.length;
    return {value, caret};
  }
  const sep = s && !/[-_ .]$/.test(s) ? "_" : "";
  const value = s + sep + token;
  return {value, caret: value.length};
}
