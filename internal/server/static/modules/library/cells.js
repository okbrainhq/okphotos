// modules/library/cells.js - the marks strip (clickable stars, colour label, flag) and the tier
// and sync badges, shared by grid cells, filmstrip cells, the loupe and the survey tiles. Built
// once per node and repainted in place: a repaint touches only what changed.
import {el} from "../../lib/dom.js";
import {icon} from "../../lib/icons.js";
import {tierBadge, syncBadge} from "./model.js";

// <span.lib-marks> with five stars (data-star=1..5), a label chip and a flag button. Clicks are
// handled by delegation in the owner (data-act="star"|"flag").
export function marksNode() {
  const stars = el("span.lib-stars");
  for (let n = 1; n <= 5; n++) stars.append(el("span.lib-star", {dataset: {act: "star", star: String(n)}}, icon("star", {filled: true})));
  const label = el("span.lib-label-chip");
  const flag = el("span.lib-flag", {dataset: {act: "flag"}}, icon("flag", {filled: true}), icon("reject"));
  const node = el("span.lib-marks", stars, label, flag);
  node._stars = [...stars.children];
  node._label = label;
  node._flag = flag;
  node._key = "";
  return node;
}

export function paintMarks(node, a) {
  const key = a ? `${a.rating}|${a.flag}|${a.label}` : "";
  if (node._key === key) return;
  node._key = key;
  const rating = a?.rating || 0;
  node._stars.forEach((s, i) => s.classList.toggle("on", i < rating));
  node.dataset.rating = String(rating);
  node.dataset.flag = a?.flag || "none";
  node._label.dataset.label = a?.label || "none";
  node._flag.dataset.tip = a?.flag === "pick" ? "Picked (P) · click to unpick" : a?.flag === "reject" ? "Rejected (X) · click to clear" : "Not flagged · click to pick";
}

export function badgesNode() {
  const vc = el("span.lib-vc-badge", {hidden: true}, "VC");
  const tier = el("span.lib-tier");
  const sync = el("span.lib-sync");
  const edited = el("span.lib-edited", {dataset: {tip: "Edited in Develop"}}, icon("develop"));
  const node = el("span.lib-badges", vc, sync, edited, tier);
  node._vc = vc;
  node._tier = tier;
  node._sync = sync;
  node._edited = edited;
  node._key = "";
  return node;
}

export function paintBadges(node, a) {
  const p = a?.pending;
  const key = a ? `${a.tier}|${p ? `${p.kind}:${p.state}` : ""}|${a.edited}|${a.damaged}|${a.copy_of || ""}|${a.copy_name || ""}` : "";
  if (node._key === key) return;
  node._key = key;
  if (!a) {
    node._vc.hidden = true;
    node._tier.textContent = "";
    node._tier.dataset.state = "";
    node._sync.hidden = true;
    node._edited.hidden = true;
    return;
  }
  const isVC = !!a.copy_of;
  node._vc.hidden = !isVC;
  if (isVC) node._vc.dataset.tip = `Virtual copy (${a.copy_name || "Copy"}) · shares underlying original file`;
  const t = tierBadge(a);
  node._tier.textContent = t.text;
  node._tier.dataset.state = t.state;
  node._tier.dataset.tone = t.tone;
  node._tier.dataset.tip = a.damaged ? `${t.tip} · damaged file (stays in the working tier)` : t.tip;
  const s = syncBadge(a);
  node._sync.hidden = !s;
  if (s) {
    node._sync.textContent = s.text;
    node._sync.dataset.tone = s.tone;
    node._sync.dataset.tip = s.tip;
  }
  node._edited.hidden = !a.edited;
}

// The rating a click on star n gives: clicking the current rating clears the stars.
export const starClick = (a, n) => (a && a.rating === n ? 0 : n);
// The flag a click on the flag gives: pick ↔ none, reject → none.
export const flagClick = (a) => (a?.flag === "none" ? "pick" : "none");
