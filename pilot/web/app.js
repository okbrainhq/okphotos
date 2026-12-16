// OKPhotos grid (OkCore pilot): a read-only thumbnail grid over GET /api/status, GET /api/assets
// and GET /img/thumb/{sha}/{rev}. No external assets; the OkCore UI kit comes from ./ok/ok.js.
import { createClient, createThemeController, safeErrorMessage, setText } from "./ok/ok.js";

const PAGE = 200;
const SIZES = ["s", "m", "l"];
const LABELS = new Set(["red", "yellow", "green", "blue", "purple"]);

function storage() {
  try {
    return globalThis.localStorage ?? null;
  } catch {
    return null;
  }
}

function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

export function thumbUrl(asset) {
  return `./img/thumb/${asset.sha}/${asset.edit_rev}`;
}

export function kindLabel(asset) {
  if (asset.kind === "other" && asset.develop?.reason === "tiff") return "TIFF";
  return asset.kind.toUpperCase();
}

export function formatShutter(s) {
  if (!s) return "";
  if (s >= 1) return `${Number(s.toFixed(1))} s`;
  return `1/${Math.round(1 / s)} s`;
}

export function exposureLine(a) {
  return [
    formatShutter(a.shutter),
    a.aperture ? `f/${a.aperture}` : "",
    a.iso ? `ISO ${a.iso}` : "",
    a.focal ? `${a.focal} mm` : "",
  ].filter(Boolean).join(" · ");
}

function formatBytes(n) {
  if (n >= 1e6) return `${(n / 1e6).toFixed(1)} MB`;
  if (n >= 1e3) return `${Math.round(n / 1e3)} kB`;
  return `${n} B`;
}

function accessibleName(a) {
  const parts = [a.name, kindLabel(a)];
  if (a.rating) parts.push(`${a.rating} star${a.rating === 1 ? "" : "s"}`);
  if (a.flag !== "none") parts.push(a.flag === "pick" ? "picked" : "rejected");
  if (LABELS.has(a.label)) parts.push(`${a.label} label`);
  if (a.edited) parts.push(`edited, revision ${a.edit_rev}`);
  return parts.join(", ");
}

// The JSON error of a failed thumbnail (the <img> only knows that it failed).
async function thumbError(url) {
  try {
    const res = await fetch(url, { headers: { Accept: "application/json" } });
    const body = await res.json();
    return { status: res.status, code: body.error, message: body.message };
  } catch {
    return { status: 0, code: "network", message: "The thumbnail could not be loaded." };
  }
}

function mount(root) {
  const client = createClient({ timeoutMs: 15000 });
  const $ = (sel) => root.querySelector(sel);
  const grid = $("[data-okg-grid]");
  const statusEl = $("[data-okg-status]");
  const statusText = $("[data-okg-status-text]");
  const countEl = $("[data-okg-count]");
  const message = $("[data-okg-message]");
  const retry = $("[data-okg-retry]");
  const sentinel = $("[data-okg-sentinel]");
  const more = $("[data-okg-more]");
  const loadMore = $("[data-okg-load-more]");
  const dialog = $("[data-okg-dialog]");
  const store = storage();

  // failed: the last page failed; automatic loads wait for Retry. abort: the running page's
  // AbortController (start() cancels it, so a stale page never lands in a new list).
  const state = { items: [], next: null, total: null, loading: false, failed: false, abort: null, focus: 0, open: -1 };

  createThemeController({ root, storage: store, storageKey: "okphotos.grid.theme" })
    .bindButtons(root.querySelectorAll("[data-ok-theme-choice]"));

  // Thumbnail size, persisted.
  const sizeButtons = [...root.querySelectorAll("[data-okg-size]")];
  function applySize(size) {
    const next = SIZES.includes(size) ? size : "m";
    root.setAttribute("data-okg-size", next);
    for (const b of sizeButtons) b.setAttribute("aria-pressed", String(b.dataset.okgSize === next));
    try { store?.setItem("okphotos.grid.size", next); } catch { /* private mode */ }
  }
  for (const b of sizeButtons) b.addEventListener("click", () => { applySize(b.dataset.okgSize); recheck(); });
  let savedSize = null;
  try { savedSize = store?.getItem("okphotos.grid.size"); } catch { /* private mode */ }
  applySize(savedSize);

  function showMessage(title, text, { canRetry = false } = {}) {
    message.hidden = false;
    setText($("[data-okg-message-title]"), title);
    setText($("[data-okg-message-text]"), text);
    retry.hidden = !canRetry;
  }

  // ---- status ----
  function setTone(tone, text, title = "") {
    statusEl.setAttribute("data-ok-tone", tone);
    if (tone === "busy") statusEl.setAttribute("aria-busy", "true");
    else statusEl.removeAttribute("aria-busy");
    statusEl.title = title;
    setText(statusText, text);
  }

  async function loadStatus() {
    setTone("busy", "connecting…");
    try {
      const st = await client.get("/api/status");
      const lib = st.library;
      setTone("ok", lib ? `${lib.assets} photos · ${lib.inbox.count} in inbox` : "no library",
        `OKPhotos ${st.version} · OkCore ${st.okcore} · pid ${st.pid} · since ${st.started_at}`);
    } catch (err) {
      setTone("error", "offline", safeErrorMessage(err));
    }
  }

  // ---- tiles ----
  function tile(asset, index) {
    const li = el("li", "okg-cell");
    const btn = el("button", "okg-tile");
    btn.type = "button";
    btn.tabIndex = index === state.focus ? 0 : -1;
    btn.dataset.index = String(index);
    btn.setAttribute("aria-label", accessibleName(asset));
    if (asset.flag === "reject") btn.classList.add("okg-rejected");

    const frame = el("span", "okg-frame");
    const img = el("img", "okg-img");
    img.alt = "";
    img.loading = "lazy";
    img.decoding = "async";
    img.src = thumbUrl(asset);
    img.addEventListener("load", () => frame.classList.add("okg-loaded"), { once: true });
    img.addEventListener("error", async () => {
      frame.classList.add("okg-failed");
      const info = await thumbError(img.src);
      const note = el("span", "okg-failed-note", info.code === "no_preview" ? "No preview" : "Unavailable");
      note.title = info.message ?? "";
      frame.append(note);
      btn.setAttribute("aria-label", `${accessibleName(asset)}, ${note.textContent.toLowerCase()}`);
    }, { once: true });
    frame.append(img);

    const badges = el("span", "okg-badges");
    badges.append(el("span", "okg-kind ok-mono", kindLabel(asset)));
    if (asset.edited) badges.append(el("span", "okg-edited ok-mono", `rev ${asset.edit_rev}`));
    if (asset.flag === "pick") badges.append(el("span", "okg-flag okg-flag-pick", "★ pick"));
    if (asset.flag === "reject") badges.append(el("span", "okg-flag okg-flag-reject", "✕ reject"));
    frame.append(badges);

    const caption = el("span", "okg-caption");
    caption.append(el("span", "okg-name", asset.name));
    const marks = el("span", "okg-marks");
    if (LABELS.has(asset.label)) {
      const dot = el("span", `okg-label okg-label-${asset.label}`);
      dot.setAttribute("aria-hidden", "true");
      marks.append(dot);
    }
    const stars = el("span", "okg-stars", "★".repeat(asset.rating) + "☆".repeat(5 - asset.rating));
    stars.setAttribute("aria-hidden", "true");
    marks.prepend(stars);
    caption.append(marks);

    btn.append(frame, caption);
    li.append(btn);
    return li;
  }

  function tiles() {
    return grid.querySelectorAll(".okg-tile");
  }

  function columns() {
    const tpl = getComputedStyle(grid).gridTemplateColumns;
    return Math.max(1, tpl.split(" ").filter(Boolean).length);
  }

  function focusTile(index) {
    const all = tiles();
    if (!all.length) return;
    const i = Math.max(0, Math.min(all.length - 1, index));
    all[state.focus]?.setAttribute("tabindex", "-1");
    state.focus = i;
    all[i].setAttribute("tabindex", "0");
    all[i].focus();
    if (i >= all.length - columns() * 2 && state.next && !state.failed) loadPage();
  }

  grid.addEventListener("keydown", (e) => {
    const t = e.target.closest?.(".okg-tile");
    if (!t) return;
    const i = Number(t.dataset.index);
    const step = { ArrowRight: 1, ArrowLeft: -1, ArrowDown: columns(), ArrowUp: -columns(),
      PageDown: columns() * 4, PageUp: -columns() * 4 }[e.key];
    if (step !== undefined) focusTile(i + step);
    else if (e.key === "Home") focusTile(0);
    else if (e.key === "End") focusTile(state.items.length - 1);
    else return;
    e.preventDefault();
  });
  grid.addEventListener("click", (e) => {
    const t = e.target.closest?.(".okg-tile");
    if (!t) return;
    focusTile(Number(t.dataset.index));
    openDetail(Number(t.dataset.index));
  });

  // ---- pages ----
  async function loadPage({ first = false } = {}) {
    if (state.loading || (!first && !state.next)) return;
    const ctl = new AbortController();
    state.abort = ctl;
    state.loading = true;
    state.failed = false;
    loadMore.hidden = true;
    grid.setAttribute("aria-busy", "true");
    more.hidden = first;
    try {
      const page = await client.get("/api/assets", {
        query: first ? { limit: PAGE } : { limit: PAGE, after: state.next },
        signal: ctl.signal,
      });
      if (ctl.signal.aborted) return;
      if (first) {
        state.total = page.total;
        grid.replaceChildren();
        root.removeAttribute("data-okg-skeleton");
      }
      const frag = document.createDocumentFragment();
      for (const asset of page.items) {
        frag.append(tile(asset, state.items.length));
        state.items.push(asset);
      }
      grid.append(frag);
      state.next = page.next;
      message.hidden = true;
      setText(countEl, `${state.items.length} of ${state.total} photo${state.total === 1 ? "" : "s"}`);
      if (!state.items.length) {
        showMessage("No photos yet", "This library has no photos outside the trash.");
      }
    } catch (err) {
      if (ctl.signal.aborted) return;
      state.failed = true;
      if (first) grid.replaceChildren();
      showMessage("Could not load the library", safeErrorMessage(err), { canRetry: true });
    } finally {
      if (state.abort === ctl) {
        state.abort = null;
        state.loading = false;
        grid.setAttribute("aria-busy", "false");
        more.hidden = true;
        // Without an IntersectionObserver a button pages (keyboard paging works either way).
        loadMore.hidden = Boolean(observer) || state.failed || !state.next;
        recheck();
      }
    }
  }

  // The observer reports only changes, so a sentinel still inside the margin after a page (a tall
  // viewport, small tiles) would never load the next one: observing it again reports it afresh.
  let observer = null;
  function recheck() {
    if (!observer || state.loading || state.failed || !state.next) return;
    observer.unobserve(sentinel);
    observer.observe(sentinel);
  }

  function skeleton() {
    root.setAttribute("data-okg-skeleton", "");
    const frag = document.createDocumentFragment();
    for (let i = 0; i < 12; i++) {
      const li = el("li", "okg-cell okg-skeleton");
      li.setAttribute("aria-hidden", "true");
      frag.append(li);
    }
    grid.replaceChildren(frag);
  }

  loadMore.addEventListener("click", () => loadPage());
  retry.addEventListener("click", () => {
    message.hidden = true;
    state.failed = false;
    if (state.items.length) loadPage();
    else start();
  });

  if ("IntersectionObserver" in globalThis) {
    observer = new IntersectionObserver((entries) => {
      if (entries.some((e) => e.isIntersecting) && state.items.length && !state.failed) loadPage();
    }, { rootMargin: "800px 0px" });
    observer.observe(sentinel);
    globalThis.addEventListener("resize", recheck);
  }

  // ---- detail dialog ----
  function row(dl, term, value, mono = false) {
    if (value === "" || value === null || value === undefined) return;
    dl.append(el("dt", "", term), el("dd", mono ? "ok-mono" : "", String(value)));
  }

  function openDetail(index) {
    const a = state.items[index];
    if (!a) return;
    state.open = index;
    setText($("[data-okg-detail-name]"), a.name);
    const fig = $("[data-okg-detail-figure]");
    const img = el("img", "okg-detail-img");
    img.alt = `Thumbnail of ${a.name}`;
    img.src = thumbUrl(a);
    img.addEventListener("error", async () => {
      const info = await thumbError(img.src);
      fig.replaceChildren(el("p", "okg-detail-missing ok-muted", info.message ?? "No thumbnail"));
    }, { once: true });
    fig.replaceChildren(img);
    const dl = $("[data-okg-detail-meta]");
    dl.replaceChildren();
    row(dl, "Captured", a.captured_at ? a.captured_at.replace("T", " ") : "unknown");
    row(dl, "Camera", [a.model, a.lens].filter(Boolean).join(" · "));
    row(dl, "Exposure", exposureLine(a));
    row(dl, "Pixels", a.width && a.height ? `${a.width} × ${a.height}` : "");
    row(dl, "File", `${kindLabel(a)} · ${formatBytes(a.size)}`);
    row(dl, "Rating", a.rating ? "★".repeat(a.rating) : "unrated");
    row(dl, "Flag", a.flag);
    row(dl, "Label", a.label);
    row(dl, "Develop", a.develop.ok ? "available" : `not available (${a.develop.reason})`);
    row(dl, "Edit", a.edited ? `revision ${a.edit_rev}` : "none");
    row(dl, "Thumbnail", thumbUrl(a).slice(1), true);
    $("[data-okg-prev]").disabled = index === 0;
    $("[data-okg-next]").disabled = index === state.items.length - 1;
    if (!dialog.open) dialog.showModal();
  }

  function step(delta) {
    const i = state.open + delta;
    if (i < 0 || i >= state.items.length) return;
    focusTile(i);
    openDetail(i);
  }

  $("[data-okg-prev]").addEventListener("click", () => step(-1));
  $("[data-okg-next]").addEventListener("click", () => step(1));
  $("[data-okg-close]").addEventListener("click", () => dialog.close());
  dialog.addEventListener("keydown", (e) => {
    if (e.key === "ArrowLeft") step(-1);
    else if (e.key === "ArrowRight") step(1);
    else return;
    e.preventDefault();
  });
  dialog.addEventListener("click", (e) => { if (e.target === dialog) dialog.close(); });
  dialog.addEventListener("close", () => {
    state.open = -1;
    tiles()[state.focus]?.focus();
  });

  function start() {
    state.abort?.abort();
    state.abort = null;
    state.loading = false;
    state.failed = false;
    state.items = [];
    state.next = null;
    state.focus = 0;
    skeleton();
    loadStatus();
    loadPage({ first: true });
  }

  start();
}

const root = document.querySelector("[data-okg-app]");
if (root) mount(root);
