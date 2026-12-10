// modules/storage/ops.js - the operation log (API.md 8.4): newest first, paged by cursor in a
// virtual list, filtered by state, kind and batch; counts of live and failed operations; rows
// update in place from `op` events; failed operations can be retried.
import {el, setText, render} from "../../lib/dom.js";
import {button, badge, select, textInput, setTip} from "../../lib/components.js";
import {count, plural, ago, stamp} from "../../lib/format.js";
import * as M from "./model.js";
import {createVirtualList} from "./vlist.js";
import {errorText, debounce} from "./shared.js";

const STATE_FILTERS = [
  {value: "", label: "Every state"},
  {value: "queued,running,retrying,blocked", label: "Live (queued, running, retrying, blocked)"},
  ...M.OP_STATES.map((s) => ({value: s, label: s})),
];
const KIND_FILTERS = [{value: "", label: "Every kind"}, ...["store", ...M.SYNC_KINDS, ...M.REPAIR_KINDS].map((k) => ({value: k, label: M.kindLabel(k)}))];
const clock = (t) => { const d = new Date(t); return Number.isNaN(d.getTime()) ? "" : d.toTimeString().slice(0, 8); };

export function createOpsLog(ctx, {keys = {}} = {}) {
  const filter = {state: "", kind: "", batch: ""};
  let fresh = 0;
  const stateSel = select(STATE_FILTERS, {label: "Filter by state", onChange: (v) => { filter.state = v; reload(); }});
  const kindSel = select(KIND_FILTERS, {label: "Filter by kind", onChange: (v) => { filter.kind = v; reload(); }});
  const batchIn = textInput({placeholder: "batch", label: "Filter by batch id", onInput: () => batchSoon()});
  batchIn.inputMode = "numeric";
  batchIn.classList.add("st-batch-input");
  const batchSoon = debounce(ctx, () => { filter.batch = /^\d+$/.test(batchIn.value.trim()) ? batchIn.value.trim() : ""; reload(); }, 300);
  const countsNode = el("div.st-op-counts", {"aria-label": "Live and failed operations"});
  const freshBtn = button("New operations: show", () => reload(), {kind: "small", glyph: "refresh", cls: "st-fresh"});
  freshBtn.hidden = true;
  const retryAll = button("Retry all failed", () => retryAllFailed(), {kind: "small", glyph: "refresh", keys: keys.retry || null, cls: "st-retry-all"});
  const errorNode = el("div.st-ops-error", {hidden: true});

  const head = el("div.st-op-row.st-op-headrow", {"aria-hidden": "true"},
    el("span", "#"), el("span", "Kind"), el("span", "Photo"), el("span", "Where"), el("span", "Step"), el("span", "State"), el("span", "Why / when"), el("span", "Updated"));
  const list = createVirtualList({
    fetchPage: (after, limit, signal) => fetchOps(after, limit, signal),
    total: null, rowHeight: 30, height: 440, pageSize: 200, label: "Operations", empty: "No operations match.",
    key: (op) => op.id, renderRow, cls: "st-ops",
    onError: (err) => { errorNode.hidden = false; errorNode.textContent = errorText(err); },
  });
  const node = el("div.card.st-ops-card",
    el("div.card-head.split", el("div", el("h2", "Operation log"), el("p", "Every storage operation, newest first. Finished ones are kept for 30 days.")), el("div.actions", freshBtn, retryAll)),
    el("div.inset.st-ops-tools", stateSel, kindSel, batchIn, countsNode),
    errorNode, head, list.node);

  async function fetchOps(after, limit, signal) {
    const q = ctx.api.query({state: filter.state || null, kind: filter.kind || null, batch: filter.batch || null, after, limit});
    const r = await ctx.api.get(`/api/storage/ops${q}`, {quiet: true, signal});
    paintCounts(r.counts);
    return r;
  }

  function paintCounts(c) {
    if (!c) return;
    render(countsNode, ...["running", "queued", "retrying", "blocked", "failed"].map((s) => {
      const b = el("button.st-count-chip", {type: "button", dataset: {state: s, n: c[s] ?? 0}, class: (c[s] ?? 0) ? `tone-${M.opTone(s) || "plain"}` : "zero"}, `${count(c[s] ?? 0)} ${s}`);
      b.addEventListener("click", () => { filter.state = s; stateSel.value = s; reload(); });
      setTip(b, `Show the ${s} operations`);
      return b;
    }));
    retryAll.disabled = !(c.failed > 0);
  }

  function renderRow(row, op) {
    if (!op) { render(row, el("span.muted", "Loading…")); row.className = "st-vrow st-op-row pending"; return; }
    row.className = "st-vrow st-op-row";
    row.dataset.state = op.state;
    row.dataset.op = String(op.id);
    const where = op.dst ? `${op.dst.root}:${op.dst.path}` : op.src ? `${op.src.root}:${op.src.path}` : "–";
    const why = op.state === "failed" ? `${op.last_error?.message || "failed"} (${op.last_error?.error || "error"})`
      : op.state === "retrying" ? `${op.last_error?.error ? `${op.last_error.error}; ` : ""}next try ${op.next_try_at ? clock(op.next_try_at) : "soon"} (attempt ${op.attempts})`
        : op.state === "blocked" ? "root not online" : op.attempts > 1 ? `attempt ${op.attempts}` : "";
    render(row, 
      el("span.muted", String(op.id)),
      el("span", M.kindLabel(op.kind)),
      el("span.st-op-name", op.name || (op.asset_id ? `#${op.asset_id}` : "–")),
      el("span.st-op-where.muted", where),
      el("span.muted", op.step || ""),
      el("span", badge(op.state, M.opTone(op.state))),
      el("span.st-op-why", {class: op.state === "failed" ? "error" : op.state === "retrying" || op.state === "blocked" ? "attention" : "muted"}, why),
      el("span.muted", {title: stamp(op.updated_at)}, ago(op.updated_at)));
  }

  function matches(op) {
    if (filter.state && !filter.state.split(",").includes(op.state)) return false;
    if (filter.kind && op.kind !== filter.kind) return false;
    if (filter.batch && String(op.batch_id) !== filter.batch) return false;
    return true;
  }

  const countsSoon = debounce(ctx, async () => {
    try { paintCounts((await ctx.api.get("/api/storage/ops?limit=1", {quiet: true, signal: ctx.signal})).counts); } catch { /* next time */ }
  }, 1500);

  ctx.events.on("op", ({op}) => {
    if (!node.isConnected) return;
    if (!list.update(op.id, op)) {
      if (list.items.length && matches(op) && op.id > list.items[0].id) {
        fresh++;
        setText(freshBtn.querySelector("span"), `${plural(fresh, "new operation")}: show`);
        freshBtn.hidden = false;
      }
    }
    countsSoon();
  });
  ctx.events.on("reconnect", () => { if (node.isConnected) reload(); });

  function reload() {
    fresh = 0;
    freshBtn.hidden = true;
    errorNode.hidden = true;
    return list.reset({total: null});
  }

  async function retryAllFailed() {
    try {
      const r = await ctx.api.post("/api/storage/ops/retry", {all_failed: true});
      ctx.ui.toast({kind: r.retried ? "success" : "info", title: "Retry", message: r.retried ? `${plural(r.retried, "failed operation")} queued again.` : "No failed operations."});
      reload();
    } catch { /* toast */ }
  }

  return {node, reload, retryAllFailed, list, setFilter(f) { Object.assign(filter, f); stateSel.value = filter.state; kindSel.value = filter.kind; batchIn.value = filter.batch; return reload(); }};
}
