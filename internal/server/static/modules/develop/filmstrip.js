// modules/develop/filmstrip.js - the strip of photos under the canvas: the Library selection the
// route carries (ids=…), or the photos of the route's filter or folder (see develop.js). Click a
// photo to develop it; Left/Right step through them (registered by the module).
import {el, setText} from "../../lib/dom.js";
import {setTip, iconButton} from "../../lib/components.js";

export function buildFilmstrip({thumbURL, onSelect, onStep}) {
  const list = el("div.filmstrip-list", {role: "listbox", "aria-label": "Photos", tabindex: "-1"});
  const count = el("span.filmstrip-count.muted");
  const prev = iconButton("chevron-left", "Previous photo", () => onStep(-1), {keys: "←", cls: "small filmstrip-prev"});
  const next = iconButton("chevron", "Next photo", () => onStep(1), {keys: "→", cls: "small filmstrip-next"});
  const node = el("div.filmstrip", el("div.filmstrip-bar", prev, count, next), list);
  let items = [];
  let current = null;
  let offset = 0;  // index of items[0] in the whole list
  let total = 0;
  const cells = new Map();

  function paintCurrent() {
    for (const [id, c] of cells) {
      const on = id === current;
      c.setAttribute("aria-selected", String(on));
      if (on) c.scrollIntoView?.({block: "nearest", inline: "nearest"});
    }
    const i = items.findIndex((a) => a.id === current);
    setText(count, items.length ? `${i >= 0 ? (offset + i + 1).toLocaleString("en-US") : "–"} of ${Math.max(total, items.length).toLocaleString("en-US")}` : "");
    prev.disabled = i <= 0;
    next.disabled = i < 0 || i >= items.length - 1;
  }

  return {
    node,
    // arr: the summaries shown; window: {offset, total} when they are a slice of a longer list.
    set(arr, currentId, window = null) {
      items = arr || [];
      offset = window?.offset ?? 0;
      total = window?.total ?? items.length;
      current = currentId;
      cells.clear();
      node.hidden = items.length <= 1;
      const frag = document.createDocumentFragment();
      for (const a of items) {
        const img = el("img", {alt: "", loading: "lazy", decoding: "async", draggable: "false"});
        // No thumbnail (404 no_preview, 503 while the root is offline): the file's kind instead
        // of the browser's broken-image glyph.
        img.addEventListener("error", () => { img.hidden = true; cell.classList.add("noimg"); });
        img.addEventListener("load", () => { img.hidden = false; cell.classList.remove("noimg"); });
        const url = thumbURL(a);
        if (url) img.src = url;
        const cell = el("button.filmstrip-cell", {type: "button", role: "option", dataset: {id: String(a.id), kind: String(a.kind || "").toUpperCase()}, class: a.develop && !a.develop.ok ? "no-develop" : null}, img);
        setTip(cell, `${a.name}${a.develop && !a.develop.ok ? ` · cannot be developed (${a.develop.reason})` : ""}`);
        cell.addEventListener("click", () => onSelect(a.id));
        cells.set(a.id, cell);
        frag.append(cell);
      }
      list.replaceChildren(frag);
      paintCurrent();
    },
    setCurrent(id) { current = id; paintCurrent(); },
    // Replace one item (a new edit_rev gives a new thumbnail URL).
    update(asset) {
      const i = items.findIndex((a) => a.id === asset.id);
      if (i < 0) return;
      items[i] = {...items[i], ...asset};
      const img = cells.get(asset.id)?.querySelector("img");
      const url = thumbURL(items[i]);
      if (img && url && img.src !== url) img.src = url;
    },
    neighbour(step) {
      const i = items.findIndex((a) => a.id === current);
      if (i < 0) return null;
      return items[i + step] || null;
    },
    get items() { return items; },
    // True when the photo sits near an end of a window that has more photos beyond it.
    nearEdge(id) {
      const i = items.findIndex((a) => a.id === id);
      if (i < 0) return true;
      return (i < 20 && offset > 0) || (i >= items.length - 20 && offset + items.length < total);
    },
  };
}
