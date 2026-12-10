// lib/toast.js - the toast stack (bottom right) and job-progress toasts.
//
//   toaster.show({kind: "error", title: "Apply failed", message: "…"})   → {close, update}
//   toaster.job(jobId, {title})   follows a job from the store (SSE `job` events) until it ends
//
// kinds: info, success, warn, error. Timeouts default by kind; 0 keeps the toast until closed.
// A timer pauses while the pointer moves over the toast or the focus is in it. `id` replaces an open toast
// with the same id (used to collapse repeated errors).
import {el, setText} from "./dom.js";
import {icon} from "./icons.js";
import {progressBar} from "./components.js";
import {jobTitle, jobProgressText} from "./format.js";

const GLYPH = {info: "info", success: "success", warn: "warn", error: "error"};
const TIMEOUT = {info: 4000, success: 3500, warn: 7000, error: 9000};
const MAX_VISIBLE = 5;

export function createToaster(root, {store = null, cancelJob = null} = {}) {
  const stack = el("div.toast-stack", {"aria-live": "polite", "aria-relevant": "additions"});
  root.append(stack);
  const byId = new Map();

  function show({kind = "info", title = "", message = "", timeout = TIMEOUT[kind] ?? 4000, actions = [], id = null, extra = null} = {}) {
    if (id && byId.has(id)) byId.get(id).close();
    const titleNode = el("strong.toast-title", title);
    const msgNode = el("div.toast-message", message || "");
    msgNode.hidden = !message;
    const actionRow = el("div.toast-actions");
    const closeBtn = el("button.icon-button.quiet.toast-close", {type: "button", "aria-label": "Dismiss"}, icon("x"));
    const glyph = el("span.toast-icon", icon(GLYPH[kind] || "info"));
    const node = el("div.toast", {class: `kind-${kind}`, role: kind === "error" ? "alert" : "status"},
      glyph, el("div.toast-main", titleNode, msgNode, extra, actionRow), closeBtn);
    let timer = 0;
    let remaining = timeout;
    let started = 0;
    const handle = {node, closed: false};
    const setActions = (list) => {
      actionRow.replaceChildren(...list.map((a) => {
        const b = el("button", {type: "button", class: a.kind || "quiet"}, a.label);
        b.addEventListener("click", () => { a.run?.(); if (a.close !== false) handle.close(); });
        return b;
      }));
      actionRow.hidden = !list.length;
    };
    setActions(actions);
    const arm = () => {
      clearTimeout(timer);
      if (remaining > 0) { started = Date.now(); timer = setTimeout(() => handle.close(), remaining); }
    };
    const pause = () => { if (timer) { clearTimeout(timer); timer = 0; remaining -= Date.now() - started; } };
    // Pause on a pointer that moves over the toast, not on pointerenter: a toast that appears
    // under a resting pointer (a slider at the bottom right of Develop) must still time out.
    node.addEventListener("pointermove", pause);
    node.addEventListener("pointerleave", arm);
    node.addEventListener("focusin", pause);
    node.addEventListener("focusout", arm);
    closeBtn.addEventListener("click", () => handle.close());
    handle.close = () => {
      if (handle.closed) return;
      handle.closed = true;
      clearTimeout(timer);
      node.classList.add("leaving");
      setTimeout(() => node.remove(), 160);
      if (id && byId.get(id) === handle) byId.delete(id);
      handle.onClose?.();
    };
    handle.update = ({kind: k, title: t, message: m, timeout: to, actions: acts} = {}) => {
      if (k) {
        for (const c of [...node.classList]) if (c.startsWith("kind-")) node.classList.remove(c);
        node.classList.add(`kind-${k}`);
        node.setAttribute("role", k === "error" ? "alert" : "status");
        glyph.replaceChildren(icon(GLYPH[k] || "info"));
      }
      if (t != null) setText(titleNode, t);
      if (m != null) { setText(msgNode, m); msgNode.hidden = !m; }
      if (acts) setActions(acts);
      if (to != null) { remaining = to; arm(); }
    };
    if (id) byId.set(id, handle);
    stack.append(node);
    // Keep the stack short: the oldest go first.
    const live = [...stack.children].filter((n) => !n.classList.contains("leaving"));
    for (const n of live.slice(0, Math.max(0, live.length - MAX_VISIBLE))) n.querySelector(".toast-close")?.click();
    arm();
    return handle;
  }

  // Follow a job until it ends. Needs the store's `jobs` map (filled from SSE by the shell).
  function job(jobId, {title = null, success = null, onDone = null} = {}) {
    const bar = progressBar({label: "Job progress"});
    const id = `job:${jobId}`;
    const t = show({kind: "info", title: title || "Job", message: "Queued", timeout: 0, id, extra: bar,
      actions: cancelJob ? [{label: "Cancel", close: false, run: () => cancelJob(jobId)}] : []});
    t.node.classList.add("toast-job");
    let stop = () => {};
    const paint = (j) => {
      if (!j) return;
      if (!title) t.update({title: jobTitle(j)});
      const p = j.progress || {};
      if (j.state === "queued" || j.state === "running") {
        bar.set({done: p.done, total: p.total});
        t.update({message: jobProgressText(j) || (j.state === "queued" ? "Queued" : "Running")});
        return;
      }
      stop();
      bar.set({done: 1, total: 1, tone: j.state === "done" ? "good" : "error"});
      if (j.state === "done") t.update({kind: "success", message: success ? success(j) : "Done", timeout: TIMEOUT.success, actions: []});
      else if (j.state === "cancelled") t.update({kind: "warn", message: "Cancelled", timeout: TIMEOUT.warn, actions: []});
      else t.update({kind: "error", message: j.error ? `${j.error.message} (${j.error.error})` : "Failed", timeout: 0, actions: []});
      onDone?.(j);
    };
    if (store) {
      stop = store.select((st) => st.jobs?.get?.(jobId), paint);
      paint(store.get().jobs?.get?.(jobId));
    }
    t.onClose = () => stop();
    return t;
  }

  return {show, job, info: (title, message) => show({kind: "info", title, message}), success: (title, message) => show({kind: "success", title, message}),
    warn: (title, message) => show({kind: "warn", title, message}), error: (title, message) => show({kind: "error", title, message}), node: stack};
}
