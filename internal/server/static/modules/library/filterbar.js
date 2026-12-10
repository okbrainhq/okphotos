// modules/library/filterbar.js - the three-row filter bar of PLAN section 9:
//   Text       q (file name or folder path)
//   Attribute  stars with ≥ / = / ≤, flag, colour label, kind, edited, tier, pending
//   Metadata   date, camera, lens and ISO columns
// with the facet counts of GET /api/assets/facets beside every value (a facet ignores its own
// parameter, so each count says what that value would give with the other conditions as they
// are). The bar edits a filter object; the module owns the state and the URL.
import {el, setText} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {iconButton, setTip, button} from "../../lib/components.js";
import {count} from "../../lib/format.js";
import {FLAGS, LABELS, KINDS, TIERS, RATING_OPS, ratingCounts, dateTree, toggleValue, parseRange, rangeString} from "./model.js";

const OP_TEXT = {ge: "≥", eq: "=", le: "≤"};
const FLAG_TEXT = {pick: "Picked", none: "Unflagged", reject: "Rejected"};
const FLAG_ICON = {pick: "flag", none: "dot", reject: "reject"};
const KIND_TEXT = {raw: "RAW", jpeg: "JPEG", video: "Video", other: "Other"};
const TIER_TEXT = {working: "Working", picked: "Picked tier", inbox: "Inbox"};

export function createFilterBar({onChange, onText, onToggleOff, onToggleLock, onClear, onSave}) {
  let filter = null;
  let facets = null;
  const btns = []; // persistent toggle buttons: {node, kind, value, countNode}

  // ---- head -----------------------------------------------------------------------------------
  const offBtn = button("Filters on", () => onToggleOff(), {cls: "small lib-fb-off", keys: null});
  setTip(offBtn, "Switch the filter on or off", "Mod+L");
  const lockBtn = iconButton("unlock", "Lock: keep this filter when the folder changes", () => onToggleLock(), {cls: "small lib-fb-lock", pressed: false});
  const clearBtn = button("Clear", () => onClear(), {cls: "small quiet"});
  const saveBtn = button("Save…", () => onSave(), {cls: "small quiet", glyph: "plus", title: "Save as a saved filter"});
  const head = el("div.lib-fb-head", el("span.eyebrow", "Filter"), offBtn, lockBtn, el("span.lib-fb-spacer"), saveBtn, clearBtn);

  // ---- text row -------------------------------------------------------------------------------
  const q = el("input.lib-fb-q", {type: "search", placeholder: "File name or folder path", "aria-label": "Text filter", spellcheck: "false", autocomplete: "off"});
  let qTimer = 0;
  q.addEventListener("input", () => { clearTimeout(qTimer); qTimer = setTimeout(() => onText(q.value), 160); });
  q.addEventListener("keydown", (e) => {
    if (e.key === "Enter") { clearTimeout(qTimer); onText(q.value); }
    if (e.key === "Escape") { e.preventDefault(); e.stopPropagation(); if (q.value) { q.value = ""; clearTimeout(qTimer); onText(""); } else q.blur(); }
  });
  const textRow = el("div.lib-fb-row", {dataset: {row: "text"}}, el("span.lib-fb-label", "Text"), icon("search"), q);

  // ---- attribute row --------------------------------------------------------------------------
  const toggle = (kind, value, content, tip) => {
    const c = el("span.lib-fb-count");
    const b = el("button.lib-fb-btn", {type: "button", "aria-pressed": "false", dataset: {kind, value: String(value)}}, content, c);
    if (tip) setTip(b, tip);
    btns.push({node: b, kind, value, countNode: c});
    return b;
  };
  const opSel = el("select.lib-fb-op", {"aria-label": "Star comparison"}, RATING_OPS.map((op) => el("option", {value: op}, OP_TEXT[op])));
  opSel.addEventListener("change", () => { if (filter.rating) onChange({rating: {op: opSel.value, n: filter.rating.n}}); else paint(); });
  const stars = el("div.lib-fb-group", {dataset: {group: "rating"}}, opSel,
    [0, 1, 2, 3, 4, 5].map((n) => toggle("rating", n, n === 0 ? el("span", "0") : el("span.lib-fb-stars", `${n}`, icon("star", {filled: true})), n === 0 ? "Unrated (0 stars)" : `${n} stars`)));
  const flags = el("div.lib-fb-group", {dataset: {group: "flag"}}, FLAGS.map((f) => toggle("flag", f, el("span", icon(FLAG_ICON[f], {filled: f === "pick"}), el("span.lib-fb-text", FLAG_TEXT[f])), FLAG_TEXT[f])));
  const labels = el("div.lib-fb-group", {dataset: {group: "label"}}, LABELS.map((l) => toggle("label", l, el("span.lib-swatch", {dataset: {label: l}}), l === "none" ? "No colour label" : `Label ${l}`)));
  const kinds = el("div.lib-fb-group", {dataset: {group: "kind"}}, KINDS.map((k) => toggle("kind", k, el("span", KIND_TEXT[k]))));
  const edited = el("div.lib-fb-group", {dataset: {group: "edited"}}, toggle("edited", "1", el("span", "Edited")), toggle("edited", "0", el("span", "Unedited")));
  const tiers = el("div.lib-fb-group", {dataset: {group: "tier"}}, TIERS.map((t) => toggle("tier", t, el("span", TIER_TEXT[t]), `Actual tier: ${t}`)));
  const pending = el("div.lib-fb-group", {dataset: {group: "pending"}}, toggle("pending", "1", el("span", "Pending"), "Has a planned or running storage operation"), toggle("pending", "0", el("span", "In sync")));
  const attrRow = el("div.lib-fb-row", {dataset: {row: "attribute"}}, el("span.lib-fb-label", "Attribute"),
    labeled("Stars", stars), labeled("Flag", flags), labeled("Label", labels), labeled("Kind", kinds), labeled("Edit", edited), labeled("Tier", tiers), labeled("Storage", pending));

  const attrNode = attrRow;
  attrNode.addEventListener("click", (e) => {
    const b = e.target.closest(".lib-fb-btn");
    if (!b) return;
    const {kind, value} = b.dataset;
    if (kind === "rating") {
      const n = Number(value);
      onChange({rating: filter.rating && filter.rating.n === n ? null : {op: opSel.value, n}});
    } else if (kind === "edited" || kind === "pending") {
      onChange({[kind]: filter[kind] === value ? null : value});
    } else {
      onChange({[kind]: toggleValue(filter[kind], value)});
    }
  });

  // ---- metadata row ---------------------------------------------------------------------------
  const col = (name, title) => {
    const list = el("div.lib-fb-list", {role: "listbox", "aria-label": title, "aria-multiselectable": name === "camera" || name === "lens" ? "true" : "false", dataset: {column: name}});
    const node = el("div.lib-fb-col", el("div.lib-fb-col-head", title), list);
    return {node, list};
  };
  const cDate = col("date", "Date");
  const cCam = col("camera", "Camera");
  const cLens = col("lens", "Lens");
  const cIso = col("iso", "ISO");
  const metaRow = el("div.lib-fb-row.lib-fb-meta", {dataset: {row: "metadata"}}, el("span.lib-fb-label", "Metadata"), cDate.node, cCam.node, cLens.node, cIso.node);
  const openYears = new Set();

  metaRow.addEventListener("click", (e) => {
    const it = e.target.closest(".lib-fb-item");
    if (!it || it.disabled) return;
    const column = it.closest("[data-column]").dataset.column;
    if (column === "date") {
      const {from, to, year} = it.dataset;
      if (year && e.target.closest(".lib-caret")) { if (openYears.has(year)) openYears.delete(year); else openYears.add(year); paintMeta(); return; }
      if (year) openYears.add(year);
      onChange(filter.from === from && filter.to === to ? {from: null, to: null} : {from, to});
    } else if (column === "camera" || column === "lens") {
      onChange({[column]: toggleValue(filter[column], it.dataset.value)});
    } else if (column === "iso") {
      const v = Number(it.dataset.value);
      const cur = parseRange(filter.iso);
      if (e.shiftKey && cur) onChange({iso: rangeString({lo: Math.min(cur.lo ?? v, v), hi: Math.max(cur.hi ?? v, v)})});
      else onChange({iso: cur && cur.lo === v && cur.hi === v ? null : String(v)});
    }
  });

  function item(content, n, pressed, data = {}) {
    return el("button.lib-fb-item", {type: "button", role: "option", "aria-selected": String(!!pressed), dataset: data, disabled: !n && !pressed}, el("span.lib-fb-name", content), el("span.lib-fb-count", count(n)));
  }

  function paintMeta() {
    if (!filter) return;
    const fc = facets?.facets || {};
    // Date: years, months of open years.
    const tree = dateTree(fc.date || []);
    const dateItems = [];
    for (const Y of tree.years.slice().reverse()) {
      const open = openYears.has(Y.year) || (filter.from && filter.from.startsWith(Y.year));
      const caret = el("span.lib-caret", open ? "▾" : "▸");
      dateItems.push(item([caret, el("span", Y.year)], Y.count, filter.from === Y.from && filter.to === Y.to, {year: Y.year, from: Y.from, to: Y.to}));
      if (open) for (const M of Y.months.slice().reverse()) dateItems.push(item(el("span.lib-fb-sub", monthName(M.month)), M.count, filter.from === M.from && filter.to === M.to, {from: M.from, to: M.to}));
    }
    if (filter.from || filter.to) {
      const known = tree.years.some((Y) => (Y.from === filter.from && Y.to === filter.to) || Y.months.some((M) => M.from === filter.from && M.to === filter.to));
      if (!known) dateItems.unshift(item(el("span", `${filter.from || "…"} – ${filter.to || "…"}`), facets?.matched ?? 0, true, {from: filter.from || "", to: filter.to || ""}));
    }
    if (tree.undated) dateItems.push(el("div.lib-fb-item.lib-fb-static", el("span.muted", "No capture time"), el("span.lib-fb-count", count(tree.undated))));
    cDate.list.replaceChildren(...dateItems);
    if (!dateItems.length) cDate.list.append(el("p.muted.lib-none", facets ? "No dates" : "…"));
    const strings = (c, name, values, unknown) => {
      const list = values || [];
      const seen = new Set(list.map((v) => v.value));
      const items = list.map((v) => item(el("span", v.value === "" ? unknown : v.value), v.count, filter[name].includes(v.value), {value: v.value}));
      for (const v of filter[name]) if (!seen.has(v)) items.unshift(item(el("span", v === "" ? unknown : v), 0, true, {value: v}));
      c.list.replaceChildren(...items);
      if (!items.length) c.list.append(el("p.muted.lib-none", facets ? "None" : "…"));
    };
    strings(cCam, "camera", fc.camera, "(no camera data)");
    strings(cLens, "lens", fc.lens, "(no lens data)");
    const iso = parseRange(filter.iso);
    const inIso = (v) => iso && (iso.lo == null || v >= iso.lo) && (iso.hi == null || v <= iso.hi);
    const isoItems = (fc.iso || []).filter((v) => v.value > 0).map((v) => item(el("span", String(v.value)), v.count, inIso(v.value), {value: String(v.value)}));
    if (iso && !(fc.iso || []).some((v) => v.value > 0 && inIso(v.value))) isoItems.unshift(item(el("span", filter.iso), 0, true, {value: String(iso.lo ?? iso.hi)}));
    cIso.list.replaceChildren(...isoItems);
    if (!isoItems.length) cIso.list.append(el("p.muted.lib-none", facets ? "None" : "…"));
  }

  const node = el("div.lib-filterbar", {role: "region", "aria-label": "Filter bar"}, head, textRow, attrRow, metaRow);

  function paint() {
    if (!filter) return;
    if (document.activeElement !== q && q.value !== filter.q) q.value = filter.q;
    opSel.value = filter.rating?.op || opSel.value || "ge";
    const fc = facets?.facets || {};
    const rc = ratingCounts(fc.rating, opSel.value);
    for (const b of btns) {
      let pressed = false;
      let n = null;
      if (b.kind === "rating") { pressed = filter.rating?.n === b.value; n = fc.rating ? rc[b.value] : null; }
      else if (b.kind === "edited" || b.kind === "pending") { pressed = filter[b.kind] === b.value; n = fc[b.kind]?.[b.value]; }
      else { pressed = filter[b.kind].includes(b.value); n = fc[b.kind]?.[b.value]; }
      b.node.setAttribute("aria-pressed", String(pressed));
      setText(b.countNode, n == null ? "" : count(n));
      b.node.classList.toggle("zero", n === 0 && !pressed);
    }
    paintMeta();
  }

  return {
    node,
    focusText() { q.focus(); q.select(); },
    get textInput() { return q; },
    set({filter: f, off, lock}) {
      filter = f;
      offBtn.querySelector("span").textContent = off ? "Filters off" : "Filters on";
      offBtn.setAttribute("aria-pressed", String(!off));
      lockBtn.setAttribute("aria-pressed", String(!!lock));
      lockBtn.replaceChildren(icon(lock ? "lock" : "unlock"));
      lockBtn.dataset.tip = lock ? "Locked: the filter stays when the folder changes" : "Unlocked: a new folder starts with no filter";
      node.classList.toggle("off", !!off);
      paint();
    },
    setFacets(fc) { facets = fc; paint(); },
  };
}

function labeled(title, group) {
  return el("div.lib-fb-field", el("span.lib-fb-title", title), group);
}

const MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
function monthName(ym) {
  const [y, m] = ym.split("-");
  return `${MONTHS[Number(m) - 1]} ${y}`;
}
