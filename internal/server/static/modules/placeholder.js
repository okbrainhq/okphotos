// modules/placeholder.js - the shared layout of the D1 placeholder views: a page head, an empty
// state naming the work package that builds the module, and live facts from the API that show
// the backend (daemon or mock) answers. D2–D5 replace the module files that use it.
import {el} from "../lib/dom.js";
import {icon} from "../lib/icons.js";
import {moduleById} from "./index.js";

export function placeholderPage(id, {lead = null, extra = []} = {}) {
  const meta = moduleById(id);
  const head = el("header.page-head",
    el("div", el("p.eyebrow", "Module"), el("h1", {tabindex: "-1"}, meta.title), el("p", meta.summary)),
    lead);
  const empty = el("div.card.empty",
    el("span.tile", icon(meta.glyph)),
    el("h2", `${meta.title} arrives with work package ${meta.owner}`),
    el("p", "This is the D1 placeholder. The shell, keyboard manager, dialogs, toasts and the API client are in place; the module plugs in as one file."));
  return el("div.page", head, empty, extra);
}

// A card whose body is filled by an async loader; API errors are shown in place (quietly: the
// placeholder must not toast when the daemon has not implemented the endpoint yet).
export function liveCard(title, loader, {description = null} = {}) {
  const body = el("div.inset", el("span.spinner"));
  const card = el("div.card", el("div.card-head", el("h2", title), description ? el("p", description) : null), body);
  card.reload = async () => {
    try {
      const node = await loader();
      body.replaceChildren(node);
    } catch (err) {
      if (err?.name === "AbortError") return;
      body.replaceChildren(el("p.muted", `${err?.code ? `${err.code}: ` : ""}${err?.message || err}`));
    }
  };
  card.reload();
  return card;
}

export function kv(pairs) {
  return el("dl.kv", pairs.filter(Boolean).map(([k, v]) => [el("dt", k), el("dd", v ?? "–")]));
}
