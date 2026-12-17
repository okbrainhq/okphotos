// shell.js - the application shell: top bar with the module switcher and the status area,
// hash routing, the module lifecycle, global keys, the cheat sheet, toasts and the SSE feed.
//
// Routes: #<module>[/<path>][?<params>], for example #library, #library/loupe?id=4211,
// #settings/activity. Unknown modules fall back to #library.
//
// The context a module gets in mount(root, ctx):
//   ctx.id            the module id
//   ctx.route         {module, path, params: URLSearchParams, hash}
//   ctx.navigate(to, {replace})   to: "#develop?id=3" or {module, path, params}
//   ctx.api           the api.js namespace (api, get, post, put, del, apiFrame, query, thumbURL, …)
//   ctx.store         the app store: {status, connection, events, jobs: Map, mode, module, capsLock}
//   ctx.events.on(name, fn)         SSE events (API.md 2) plus "reconnect"; removed on unmount
//   ctx.keys.register({keys, label, group, run, allowInInput, repeat, when})   module scope; removed on unmount
//   ctx.keys.format("Mod+Z")        "⌘Z" or "Ctrl+Z"
//   ctx.ui            {toast, job, dialog, confirm, prompt, alert, contextMenu}
//   ctx.css(href)     load a stylesheet once, e.g. ctx.css("./static/modules/library.css")
//   ctx.signal        AbortSignal aborted on unmount (pass it to fetches)
//   ctx.onCleanup(fn) run on unmount
//   ctx.setTitle(t)   document title suffix
import * as API from "./api.js";
import {el, $, render, setText} from "./lib/dom.js";
import {icon, hydrateIcons} from "./lib/icons.js";
import {createStore} from "./lib/store.js";
import {createKeyboard} from "./lib/keys.js";
import {connectEvents} from "./lib/events.js";
import {openDialog, confirm, prompt, alert, useKeyboard} from "./lib/dialog.js";
import {createToaster} from "./lib/toast.js";
import {installTooltips, contextMenu, progressBar, iconButton, setTip, kbd} from "./lib/components.js";
import {count, jobTitle, jobProgressText} from "./lib/format.js";
import {MODULES, DEFAULT_MODULE, moduleById} from "./modules/index.js";
import {RESERVED, NOTES} from "./keymap.js";
import {createGlobalHistory, catalogKey} from "./lib/history.js";
import {QuickCollection} from "./modules/library/model.js";

function safeSessionStorage() {
  try { return globalThis.sessionStorage || null; } catch { return null; }
}

export function parseHash(hash) {
  const h = String(hash || "").replace(/^#\/?/, "");
  const q = h.indexOf("?");
  const pathPart = q >= 0 ? h.slice(0, q) : h;
  const params = new URLSearchParams(q >= 0 ? h.slice(q + 1) : "");
  const [module, ...rest] = pathPart.split("/");
  return {module: decodeURIComponent(module || ""), path: rest.map(decodeURIComponent).join("/"), params};
}

export function formatHash({module, path = "", params = null}) {
  const p = params instanceof URLSearchParams ? params : new URLSearchParams(params || {});
  const qs = p.toString();
  return `#${module}${path ? `/${path}` : ""}${qs ? `?${qs}` : ""}`;
}

const ROOT_LABEL = {working: "W", picked: "P", backup: "B", previews: "PR"};
const ROOT_TONE = {online: "good", offline: "error", stalled: "attention", foreign: "error", unset: "dim"};

export function startShell({mode = "real"} = {}) {
  const store = createStore({status: null, connection: "connecting", events: "connecting", jobs: new Map(), mode, module: null, capsLock: false});
  const keyboard = createKeyboard({onReserved: (b, combo) => toaster.show({kind: "info", id: "reserved-key", title: `${keyboard.format(combo)} · ${b.label}`, message: `Reserved for this module; work package ${b.owner} implements it.`, timeout: 2500})});
  useKeyboard(keyboard);
  const toaster = createToaster(document.body, {store, cancelJob: (id) => API.cancelJob(id).catch(() => {})});
  const undoHistory = createGlobalHistory({limit: 100, onNotify: (n) => toaster.show(n)});
  const quick = new QuickCollection(safeSessionStorage());
  installTooltips(document.body);
  API.onApiError((err) => toaster.show({kind: err.status >= 500 || err.status === 0 ? "error" : "warn", id: `api:${err.code}`, title: err.code === "network" ? "Daemon unreachable" : `Error: ${err.code}`, message: err.message}));

  // ---- top bar ----------------------------------------------------------------------------
  const tabs = $("#module-tabs");
  const tabButtons = new Map();
  MODULES.forEach((m, i) => {
    const a = el("a.module-tab", {href: `#${m.id}`, dataset: {module: m.id}}, icon(m.glyph), el("span", m.title));
    setTip(a, m.summary, `${keyboard.format(`Mod+Alt+${i + 1}`)}`);
    if (m.id === "develop" || m.id === "library") a.addEventListener("click", (e) => {
      if (e.button || e.metaKey || e.ctrlKey || e.shiftKey || e.altKey || e.defaultPrevented) return;
      e.preventDefault();
      navigate(`#${m.id}`);
    });
    tabButtons.set(m.id, a);
    tabs.append(a);
  });
  hydrateIcons(document);
  const statusArea = $("#status-area");
  const undoKeyTip = keyboard.format("Mod+Z");
  const redoKeyTip = `${keyboard.format("Mod+Shift+Z")} / ${keyboard.format("Ctrl+Y")}`;
  const undoBtn = el("button.status-chip.history-btn.history-undo", {type: "button", dataset: {historyAction: "undo"}}, icon("undo"), el("span.history-btn-label", "Undo"));
  const redoBtn = el("button.status-chip.history-btn.history-redo", {type: "button", dataset: {historyAction: "redo"}}, icon("redo"), el("span.history-btn-label", "Redo"));
  const historyGroup = el("div.history-controls", {role: "group", "aria-label": "Undo and Redo"}, undoBtn, redoBtn);
  undoBtn.addEventListener("click", () => undoHistory.undo());
  redoBtn.addEventListener("click", () => undoHistory.redo());
  function paintHistory(hs = undoHistory.state()) {
    const undoTip = hs.undoLabel ? `Undo: ${hs.undoLabel}` : "Nothing to undo";
    const redoTip = hs.redoLabel ? `Redo: ${hs.redoLabel}` : "Nothing to redo";
    undoBtn.disabled = !hs.canUndo || !!hs.busy;
    redoBtn.disabled = !hs.canRedo || !!hs.busy;
    undoBtn.setAttribute("aria-label", undoTip);
    redoBtn.setAttribute("aria-label", redoTip);
    undoBtn.dataset.stepLabel = hs.undoLabel || "";
    redoBtn.dataset.stepLabel = hs.redoLabel || "";
    undoBtn.dataset.count = String(hs.undoCount);
    redoBtn.dataset.count = String(hs.redoCount);
    setTip(undoBtn, undoTip, undoKeyTip);
    setTip(redoBtn, redoTip, redoKeyTip);
  }
  undoHistory.subscribe(paintHistory);
  paintHistory();
  const rootsNode = el("a.status-roots", {href: "#storage", "aria-label": "Storage folders"});
  const pendingNode = el("a.status-chip", {href: "#storage"});
  const jobsBtn = el("button.status-chip.status-jobs", {type: "button", "aria-haspopup": "menu"});
  const connNode = el("span.status-chip.status-conn");
  const modeNode = el("span.badge.attention.mode-badge", "mock");
  setTip(modeNode, "In-browser mock API (?mock=1 or the daemon answered 501). Add ?mock=0 to force the daemon.");
  modeNode.hidden = mode !== "mock";
  const helpBtn = iconButton("keyboard", "Keyboard shortcuts", () => openCheatSheet(), {keys: "?"});
  render(statusArea, historyGroup, rootsNode, pendingNode, jobsBtn, connNode, modeNode, helpBtn);
  jobsBtn.addEventListener("click", () => openJobsMenu());

  function paintStatus() {
    const {status, connection, events, jobs} = store.get();
    const lib = status?.library;
    // roots
    rootsNode.replaceChildren();
    const roots = lib?.roots || [{role: "working", state: "unset"}, {role: "picked", state: "unset"}, {role: "backup", state: "unset"}];
    const tip = [];
    for (const r of roots) {
      if (r.role === "previews" && r.state === "unset") continue;
      rootsNode.append(el("span.root-pip", {class: `tone-${ROOT_TONE[r.state] || "dim"}`, dataset: {role: r.role, state: r.state}}, ROOT_LABEL[r.role] || "?"));
      tip.push(`${r.role}: ${r.state}${r.path ? ` (${r.path})` : ""}`);
    }
    setTip(rootsNode, lib ? tip.join(" · ") : "No library yet: set up the storage folders");
    // pending ops. Without a working or picked root there is no plan to show (API.md 8.2 answers
    // 503 root_offline), so the chip does not promise one, whatever pending_ops estimates.
    const unsetRoot = lib?.roots?.find((r) => (r.role === "working" || r.role === "picked") && r.state === "unset");
    const pending = lib && !unsetRoot ? lib.pending_ops ?? 0 : 0;
    pendingNode.replaceChildren(icon("pending"), el("span", !lib ? "no library" : unsetRoot ? "no roots" : `${count(pending)} pending`));
    pendingNode.className = `status-chip ${pending ? "tone-attention" : ""}`;
    pendingNode.dataset.pending = String(pending);
    pendingNode.href = unsetRoot ? "#settings" : "#storage";
    setTip(pendingNode, !lib ? "Storage is not set up yet" : unsetRoot ? `The ${unsetRoot.role} folder is not set: set the storage folders in Settings to plan and apply` : `${count(pending)} storage operations pending${lib.held_demotions ? `, ${count(lib.held_demotions)} demotions held for approval` : ""}`);
    // jobs
    const active = [...jobs.values()].filter((j) => j.state === "queued" || j.state === "running");
    jobsBtn.replaceChildren(active.length ? el("span.spinner") : icon("activity"), el("span", active.length ? `${active.length} ${active.length === 1 ? "job" : "jobs"}` : "idle"));
    jobsBtn.classList.toggle("tone-attention", active.length > 0);
    setTip(jobsBtn, active.length ? active.map((j) => `${jobTitle(j)}: ${jobProgressText(j) || j.state}`).join("\n") : "No running jobs");
    // connection
    const online = connection === "online";
    const live = online && events === "open";
    connNode.replaceChildren(el("span.dot", {class: live ? "good" : online ? "attention-dot" : "error"}), el("span", live ? "live" : online ? "polling" : connection === "connecting" ? "connecting" : "offline"));
    setTip(connNode, live ? "Connected; events stream open" : online ? "Connected; event stream unavailable, polling status" : "The daemon does not answer");
  }
  store.subscribe(paintStatus);
  paintStatus();

  function openJobsMenu() {
    const jobs = [...store.get().jobs.values()].sort((a, b) => String(b.created_at).localeCompare(String(a.created_at)));
    const active = jobs.filter((j) => j.state === "queued" || j.state === "running");
    const items = active.map((j) => ({label: `${jobTitle(j)} · ${jobProgressText(j) || j.state}`, glyph: "activity", run: () => toaster.job(j.id)}));
    if (!items.length) items.push({label: "No running jobs", disabled: true});
    items.push("-", {label: "Open activity", glyph: "list", run: () => navigate("#settings/activity")});
    contextMenu(jobsBtn, items, {label: "Jobs"});
  }

  // ---- data feed: status + SSE --------------------------------------------------------------
  let statusTimer = 0;
  let statusInFlight = null;
  async function refreshStatus() {
    if (statusInFlight) return statusInFlight;
    statusInFlight = (async () => {
      try {
        const status = await API.get("/api/status", {quiet: true});
        store.set({status, connection: "online"});
      } catch {
        store.set({connection: "offline"});
      } finally {
        statusInFlight = null;
      }
    })();
    return statusInFlight;
  }
  let throttle = 0;
  const refreshSoon = () => { if (!throttle) throttle = setTimeout(() => { throttle = 0; refreshStatus(); }, 700); };
  const poll = () => {
    clearTimeout(statusTimer);
    statusTimer = setTimeout(async () => { await refreshStatus(); poll(); }, store.get().events === "open" ? 30000 : 5000);
  };
  const events = connectEvents();
  const seenDoneRestoreJobs = new Set();
  let hadHello = false;
  events.on("state", (s) => { store.set({events: s}); poll(); });
  events.on("hello", (data) => {
    const jobs = new Map();
    let newDoneRestore = false;
    for (const j of data.jobs || []) {
      jobs.set(j.id, j);
      if ((j?.kind === "restore" || j?.kind === "catalog_rebuild") && j?.state === "done") {
        if (!seenDoneRestoreJobs.has(j.id)) {
          seenDoneRestoreJobs.add(j.id);
          if (hadHello) newDoneRestore = true;
        }
      }
    }
    hadHello = true;
    // Keep finished jobs we already know about (the activity list shows them).
    for (const [id, j] of store.get().jobs) if (!jobs.has(id) && j.state !== "queued" && j.state !== "running") jobs.set(id, j);
    store.set({status: data.status, connection: "online", jobs});
    if (newDoneRestore) undoHistory.clear("restore");
  });
  events.on("job", ({job}) => {
    const prev = store.get().jobs.get(job.id);
    const jobs = new Map(store.get().jobs);
    jobs.set(job.id, job);
    // Bound the map: drop the oldest finished jobs beyond 200.
    if (jobs.size > 200) for (const [id, j] of jobs) { if (jobs.size <= 200) break; if (j.state !== "running" && j.state !== "queued") jobs.delete(id); }
    store.set({jobs});
    if ((job?.kind === "restore" || job?.kind === "catalog_rebuild") && job?.state === "done") {
      seenDoneRestoreJobs.add(job.id);
      undoHistory.clear("restore");
    }
    if (!prev || prev.state !== job.state) refreshSoon();
  });
  events.on("assets", (d) => { if (d?.reason === "restore") undoHistory.clear("restore"); });
  events.on("folders", (d) => { if (d?.reason === "restore") undoHistory.clear("restore"); });
  store.select((s) => catalogKey(s.status, s.mode), (key) => {
    undoHistory.setCatalog(key);
    if (quick.setCatalog(key)) undoHistory.host("library")?.onQuickChanged?.();
  });
  for (const name of ["root", "plan", "backup", "assets", "folders", "settings"]) events.on(name, refreshSoon);
  refreshStatus().then(poll);
  addEventListener("keydown", (e) => { const caps = e.getModifierState?.("CapsLock"); if (caps !== store.get().capsLock) store.set({capsLock: !!caps}); }, true);

  // ---- global keys ------------------------------------------------------------------------------
  MODULES.forEach((m, i) => keyboard.register({keys: `Mod+Alt+${i + 1}`, label: `Go to ${m.title}`, group: "Modules", run: () => navigate(`#${m.id}`)}));
  keyboard.register({keys: "G", label: "Library grid", group: "Modules", run: () => navigate("#library/grid")});
  keyboard.register({keys: "E", label: "Library loupe", group: "Modules", run: () => navigate("#library/loupe")});
  keyboard.register({keys: "D", label: "Develop", group: "Modules", run: () => navigate("#develop")});
  keyboard.register({keys: "Mod+Shift+I", label: "Import", group: "Modules", run: () => navigate("#import")});
  const redoKeys = keyboard.isMac ? ["Mod+Shift+Z", "Ctrl+Y", "Mod+Y"] : ["Mod+Shift+Z", "Ctrl+Y"];
  keyboard.register({keys: "Mod+Z", label: "Undo", group: "Edit", run: () => { undoHistory.undo(); }});
  keyboard.register({keys: redoKeys, label: "Redo", group: "Edit", run: () => { undoHistory.redo(); }});
  keyboard.register({keys: ["?", "Mod+/"], label: "Keyboard shortcuts", group: "Help", run: () => openCheatSheet()});
  keyboard.register({keys: "Mod+Alt+J", label: "Activity (jobs and logs)", group: "Help", run: () => navigate("#settings/activity")});
  for (const [moduleId, spec] of Object.entries(RESERVED)) {
    for (const [keys, label, group] of spec.keys) keyboard.reserve(`module:${moduleId}`, keys, label, {group, owner: spec.owner});
  }
  keyboard.attach(window);

  function openCheatSheet() {
    if (keyboard.dialogOpen) return;
    const current = store.get().module;
    const all = keyboard.list();
    const section = (title, entries, note = null) => {
      const groups = new Map();
      for (const e of entries) {
        if (e.shadowed) continue;
        const g = e.group || "General";
        if (!groups.has(g)) groups.set(g, []);
        groups.get(g).push(e);
      }
      const body = el("div.keys-section", el("h3", title));
      for (const [g, list] of groups) {
        body.append(el("div.keys-group", el("p.eyebrow", g), el("dl.keys-list", list.map((e) => [
          el("dt", e.keys.map((k, i) => [i ? " " : null, kbd(k)])),
          el("dd", {class: e.reserved ? "reserved" : null}, e.label, e.reserved ? el("span.muted", ` · reserved, ${e.owner}`) : null),
        ]))));
      }
      for (const n of note || []) body.append(el("p.keys-note.muted", n));
      return body;
    };
    const order = [current, ...MODULES.map((m) => m.id).filter((id) => id !== current)].filter(Boolean);
    const sections = [section("Global", all.filter((e) => e.scope === "global"))];
    for (const id of order) {
      const entries = all.filter((e) => e.scope === `module:${id}`);
      if (!entries.length && !NOTES[id]) continue;
      sections.push(section(`${moduleById(id).title}${id === current ? " (current)" : ""}`, entries, NOTES[id]));
    }
    const intro = el("p.muted", `${keyboard.isMac ? "⌘ is Cmd" : "Ctrl"} for the Mod keys. Keys do not fire while you type in a field. `, "Press ", kbd("Esc"), " to close.");
    openDialog({title: "Keyboard shortcuts", body: el("div.cheat-sheet", intro, el("div.keys-columns", sections)), size: "lg", cls: "cheat-dialog", actions: [{label: "Close", value: null, kind: "primary"}]});
  }

  // ---- routing and module lifecycle -----------------------------------------------------------
  const host = $("#main");
  let current = null; // {id, def, root, cleanups, controller, route}
  let generation = 0;
  let pendingHandoff = null; // one-shot handoff across modules (e.g. Develop → Library active photo)

  function navigate(to, {replace = false} = {}) {
    let hash = typeof to === "string" ? (to.startsWith("#") ? to : `#${to}`) : formatHash(to);
    pendingHandoff = null;
    if (hash === "#develop" && current?.id === "library") {
      hash = current.def?.developHash?.() || hash;
      const np = parseHash(hash);
      const id = Number(np.params.get("id"));
      const h = current.def?.developHandoff?.(Number.isInteger(id) && id > 0 ? id : null);
      if (h) pendingHandoff = {...h, module: "develop", hash, from: "library"};
    } else if (current?.id === "library") {
      const target = parseHash(hash);
      if (target.module === "develop") {
        const id = Number(target.params.get("id"));
        const h = current.def?.developHandoff?.(Number.isInteger(id) && id > 0 ? id : null);
        if (h) pendingHandoff = {...h, module: "develop", hash, from: "library"};
      }
    } else if (current?.id === "develop") {
      const target = parseHash(hash);
      if (target.module === "library") {
        const keys = [...target.params.keys()];
        if (!keys.length && (target.path === "" || target.path === "grid" || target.path === "loupe")) {
          const next = current.def?.libraryHash?.(hash);
          if (next) {
            const np = parseHash(next);
            const id = Number(np.params.get("id"));
            if (Number.isInteger(id) && id > 0) pendingHandoff = {module: "library", hash: next, id, from: "develop"};
            hash = next;
          }
        } else if (keys.length === 1 && keys[0] === "id") {
          const id = Number(target.params.get("id"));
          if (Number.isInteger(id) && id > 0) pendingHandoff = {module: "library", hash, id, from: "develop"};
        }
      }
    }
    if (hash === location.hash) return route();
    if (replace) { globalThis.history.replaceState(null, "", hash); route(); } else location.hash = hash;
  }

  const cssLoaded = new Set();
  function loadCss(href) {
    if (cssLoaded.has(href)) return;
    cssLoaded.add(href);
    document.head.append(el("link", {rel: "stylesheet", href}));
  }

  function makeCtx(id, root, routeInfo) {
    const cleanups = [];
    const controller = new AbortController();
    const ctx = {
      id,
      route: routeInfo,
      navigate,
      api: API,
      store,
      history: undoHistory,
      quick,
      events: {on: (name, fn) => { const off = events.on(name, fn); cleanups.push(off); return off; }},
      keys: {
        register: (spec) => { const off = keyboard.register({...spec, scope: `module:${id}`}); cleanups.push(off); return off; },
        format: (combo) => keyboard.format(combo),
        get capsLock() { return store.get().capsLock; },
      },
      ui: {
        toast: (opts) => toaster.show(opts),
        job: (jobId, opts) => toaster.job(jobId, opts),
        dialog: openDialog, confirm, prompt, alert, contextMenu,
      },
      css: loadCss,
      signal: controller.signal,
      onCleanup: (fn) => cleanups.push(fn),
      setTitle: (t) => { document.title = t ? `${t} · OKPhotos` : "OKPhotos"; },
    };
    return {ctx, cleanups, controller};
  }

  async function unmountCurrent() {
    if (!current) return;
    const c = current;
    current = null;
    try { await c.def?.unmount?.(); } catch (err) { console.error(`unmount ${c.id} failed`, err); }
    c.controller.abort();
    for (const fn of c.cleanups.reverse()) { try { fn(); } catch (err) { console.error(err); } }
    keyboard.setModule(null);
    c.root.remove();
  }

  async function route() {
    const r = parseHash(location.hash);
    if (r.module === "system") return navigate("#settings/system", {replace: true});
    const meta = moduleById(r.module);
    if (!meta) return navigate(`#${DEFAULT_MODULE}`, {replace: true});
    const handoff = pendingHandoff && pendingHandoff.module === meta.id && pendingHandoff.hash === location.hash
      ? pendingHandoff : null;
    pendingHandoff = null;
    const routeInfo = {...r, hash: location.hash, handoff};
    if (current && current.id === meta.id) {
      current.route = routeInfo;
      current.ctx.route = routeInfo;
      if (current.def?.onRoute) { try { await current.def.onRoute(routeInfo); } catch (err) { console.error(err); } return; }
    }
    const gen = ++generation;
    await unmountCurrent();
    for (const [id, a] of tabButtons) {
      if (id === meta.id) a.setAttribute("aria-current", "page"); else a.removeAttribute("aria-current");
    }
    store.set({module: meta.id});
    // The module's scope is active at once, so keys pressed while its file loads are not lost.
    keyboard.setModule(meta.id, null);
    document.title = `${meta.title} · OKPhotos`;
    const root = el("section.module", {dataset: {module: meta.id}, "aria-label": meta.title});
    host.append(root);
    const {ctx, cleanups, controller} = makeCtx(meta.id, root, routeInfo);
    current = {id: meta.id, def: null, root, cleanups, controller, route: routeInfo, ctx};
    root.append(el("div.module-loading", el("span.spinner"), el("span.muted", `Loading ${meta.title}…`)));
    try {
      const mod = (await meta.load()).default;
      if (gen !== generation) return;
      current.def = mod;
      keyboard.setModule(meta.id, mod.onKey ? (e, combo) => mod.onKey(e, combo) : null);
      root.replaceChildren();
      await mod.mount(root, ctx);
    } catch (err) {
      if (gen !== generation) return;
      console.error(`module ${meta.id} failed`, err);
      keyboard.setModule(meta.id, null);
      render(root, el("div.page", el("div.card.empty", el("span.tile", icon("error")), el("h2", `${meta.title} failed to load`), el("p", err?.message || String(err)), el("button", {type: "button", onclick: () => { current = null; route(); }}, "Try again"))));
    }
  }
  addEventListener("hashchange", route);
  route();

  return {store, keyboard, toaster, events, history: undoHistory, quick, navigate, refreshStatus, openCheatSheet};
}
