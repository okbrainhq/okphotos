// mock/develop.js - stored edits, history, Develop sessions, render/histogram/WB picker, paste,
// presets and export of the mock (API.md section 6). Frames come from mock/render.js.
//
// Persistence (opt-in, added by WP-D3): with createMock({persist: true}) or "mock_persist=1" in
// the page's query string, stored edits, their history and the presets are kept in the tab's
// sessionStorage, so a reload of the page finds them again (as it would on the daemon). Off by
// default: every other mock user keeps the deterministic state of the seed.
import {fail, badRequest, ts, isInt, cleanAbs, isInside, hex8, fnv, reqIds} from "./util.js";
import {DEFAULTS, GROUPS, parseParams, canonicalParams, normalise, pasteGroups, checkGroups, clone, f32} from "./params.js";
import {renderFrame, buildBase, histogram, wbPick, developedSize, AS_SHOT} from "./render.js";
import {parseFilterString, select} from "./filter.js";
import {DEFAULT_NAMING, validateNaming, renderFilename} from "../modules/export/naming.js";

const PERSIST_KEY = "okphotos-mock-develop";

function persistStore(m) {
  const want = m.opts?.persist ?? /[?&]mock_persist=1(&|$)/.test(globalThis.location?.search || "");
  if (!want) return null;
  try {
    const st = globalThis.sessionStorage;
    st.getItem(PERSIST_KEY);
    return st;
  } catch {
    return null;
  }
}

const LENS_CAPS = {
  "LEICA Q2": {distortion: true, vignette: false, ca: true},
  "ILCE-7M4": {distortion: true, vignette: true, ca: true},
  "DSC-RX100M7": {distortion: true, vignette: true, ca: true},
};

export class Develop {
  constructor(m) {
    this.m = m;
    this.sessions = new Map();
    this.proxies = new Set(); // asset ids whose preview base was built once (WP-E3 proxies)
    this.presets = new Map();
    this.presetSeq = 0;
    this.exportPresets = new Map();
    this.exportPresetSeq = 0;
    const t = ts(Date.UTC(2026, 9, 1, 12));
    this.addPreset({name: "Warm contrast", groups: ["wb", "tone"], params: {v: 1, wb: {mode: "custom", temp: 6200, tint: 8}, contrast: 25, highlights: -20}}, t);
    this.addPreset({name: "Mono soft", groups: ["color", "tone"], params: {v: 1, saturation: -100, contrast: -10, shadows: 15}}, t);
    this.persist = persistStore(m);
    this.touched = new Set();
    this.exportDelay = 30;
    this.exportFaults = {n: 0, code: "io_error"};
    this.restore();
  }

  // ---- persistence (opt-in, see the header) ----------------------------------------------------

  persistKey() { return `${PERSIST_KEY}:${this.m.opts.seed}:${this.lib.n}`; }

  restore() {
    if (!this.persist || !this.lib?.n) return;
    let data;
    try { data = JSON.parse(this.persist.getItem(this.persistKey()) || "null"); } catch { data = null; }
    if (!data) return;
    for (const [id, e] of data.edits || []) {
      if (!this.lib.has(id)) continue;
      const i = id - 1;
      this.lib.edits.set(id, {params: e.params, updated_at: e.updated_at, history: e.history});
      this.lib.editRev[i] = e.editRev;
      this.lib.metaRev[i] = e.metaRev;
      this.lib.edited[i] = e.params ? 1 : 0;
      this.touched.add(id);
    }
    if (Array.isArray(data.presets)) {
      this.presets = new Map(data.presets.map((p) => [p.id, p]));
      this.presetSeq = data.presetSeq || 0;
    }
    if (Array.isArray(data.exportPresets)) {
      this.exportPresets = new Map(data.exportPresets.map((p) => [p.id, p]));
      this.exportPresetSeq = data.exportPresetSeq || 0;
    }
  }

  save() {
    if (!this.persist) return;
    const edits = [...this.touched].map((id) => {
      const e = this.lib.edits.get(id);
      return [id, {params: e.params, updated_at: e.updated_at, history: e.history.slice(0, 100), editRev: this.lib.editRev[id - 1], metaRev: this.lib.metaRev[id - 1]}];
    });
    try {
      this.persist.setItem(this.persistKey(), JSON.stringify({
        edits, presets: [...this.presets.values()], presetSeq: this.presetSeq,
        exportPresets: [...this.exportPresets.values()], exportPresetSeq: this.exportPresetSeq,
      }));
    } catch { /* quota: persistence is best effort */ }
  }

  get lib() { return this.m.lib; }

  assetOr404(id) {
    if (!this.lib.has(id)) throw fail(404, "asset_not_found", `no asset ${id}`);
    return id - 1;
  }

  // The stored edit of an asset: {params (canonical) | null, updated_at, history}.
  editOf(id) {
    const lib = this.lib;
    let e = lib.edits.get(id);
    if (!e) {
      const i = id - 1;
      if (lib.edited[i]) {
        const exposure = f32(((id * 37) % 200 - 100) / 100);
        const params = canonicalParams(parseParams({v: 1, exposure, contrast: (id * 13) % 40}));
        const at = lib.imported[i] + 86400000;
        e = {params, updated_at: at, history: [{rev: lib.editRev[i], at: ts(at), label: "Exposure", params}]};
      } else {
        e = {params: null, updated_at: null, history: []};
      }
      lib.edits.set(id, e);
    }
    return e;
  }

  editBody(id) {
    const i = id - 1;
    const e = this.editOf(id);
    return {id, edit_rev: this.lib.editRev[i], meta_rev: this.lib.metaRev[i], params: e.params ? clone(e.params) : null,
      updated_at: e.updated_at ? ts(e.updated_at) : null};
  }

  getEdit(id) { this.assetOr404(id); return this.editBody(id); }

  store(id, params, label) {
    const lib = this.lib;
    const i = id - 1;
    const e = this.editOf(id);
    if (JSON.stringify(e.params) === JSON.stringify(params)) return false;
    e.params = params;
    e.updated_at = this.m.now();
    lib.editRev[i]++;
    lib.metaRev[i]++;
    lib.edited[i] = params ? 1 : 0;
    e.history.unshift({rev: lib.editRev[i], at: ts(e.updated_at), label, params: params ? clone(params) : null});
    lib.version++;
    this.touched.add(id);
    this.save();
    return true;
  }

  putEdit(id, body) {
    const i = this.assetOr404(id);
    for (const k of Object.keys(body)) if (!["params", "base_rev", "label"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (body.params === undefined) throw badRequest("params", "params is required (null removes the stored edit)");
    if (body.base_rev !== undefined && (!isInt(body.base_rev) || body.base_rev < 0)) throw badRequest("base_rev", "base_rev must be a non-negative integer");
    if (body.label !== undefined && (typeof body.label !== "string" || [...body.label].length > 60)) throw badRequest("label", "label is at most 60 characters");
    const dev = this.lib.developOf(i);
    if (!dev.ok) throw fail(409, "unsupported_file", "this file cannot be developed", {reason: dev.reason});
    const params = body.params === null ? null : normalise(body.params);
    if (body.base_rev !== undefined && body.base_rev !== this.lib.editRev[i]) {
      const cur = this.editOf(id);
      throw fail(409, "edit_conflict", "the edit changed since it was loaded", {edit_rev: this.lib.editRev[i], params: cur.params});
    }
    if (this.store(id, params, body.label ?? "Edit")) {
      this.m.bus.emit("assets", {reason: "edit", ids: [id], folder_ids: [this.lib.folder[i]]});
      this.m.storage.planChanged();
    }
    return this.editBody(id);
  }

  history(id, query) {
    this.assetOr404(id);
    for (const [k] of query) if (k !== "limit") throw badRequest(k, `unknown query parameter "${k}"`);
    const raw = query.find(([k]) => k === "limit")?.[1] ?? "100";
    if (!/^\d+$/.test(raw) || Number(raw) < 1 || Number(raw) > 500) throw badRequest("limit", "limit must be between 1 and 500");
    return {items: this.editOf(id).history.slice(0, Number(raw)).map((h) => clone(h))};
  }

  // ---- sessions (6.2) ------------------------------------------------------------------------

  upright(i) {
    const lib = this.lib;
    const o = lib.orient[i];
    return o >= 5 ? {W: lib.height[i], H: lib.width[i]} : {W: lib.width[i], H: lib.height[i]};
  }
  defaultsFor() { return clone(DEFAULTS); }
  effective(s, params) {
    if (params) return parseParams(params);
    const e = this.editOf(s.id);
    return e.params ? parseParams(e.params) : this.defaultsFor(s.id);
  }

  prefetch(body) {
    for (const k of Object.keys(body)) if (k !== "asset_ids") throw badRequest(k, `unknown field "${k}"`);
    if (!Array.isArray(body.asset_ids) || body.asset_ids.length < 1 || body.asset_ids.length > 3) {
      throw badRequest("asset_ids", "expected one to three asset IDs");
    }
    const seen = new Set();
    for (const id of body.asset_ids) {
      if (!isInt(id) || id <= 0 || seen.has(id)) throw badRequest("asset_ids", "IDs must be distinct and positive");
      seen.add(id);
    }
    return {status: 204};
  }

  open(body) {
    for (const k of Object.keys(body)) if (k !== "id") throw badRequest(k, `unknown field "${k}"`);
    if (!isInt(body.id)) throw badRequest("id", "id must be an asset id");
    const id = body.id;
    const i = this.assetOr404(id);
    const lib = this.lib;
    const dev = lib.developOf(i);
    const sha = this.m.shaOf(id);
    if (!dev.ok) {
      return {session: null, id, sha, edit_rev: lib.editRev[i], params: this.editOf(id).params, defaults: null, size: null, full: null,
        base: null, capabilities: {develop: false, reason: dev.reason, lens: null, wb_as_shot: null, full_res: false}};
    }
    const role = lib.tier[i] === 1 ? "picked" : "working";
    const away = lib.local[i] === 0 && lib.tier[i] !== 2 && !this.m.storage.online(role);
    if (away && !this.proxies.has(id)) {
      throw fail(503, "root_offline", `the original is on the ${role} root, which is not online`, {root: role});
    }
    this.expire();
    let s = [...this.sessions.values()].find((x) => x.id === id);
    if (!s) {
      const {W, H} = this.upright(i);
      const scale = [1, 2, 4, 8].find((sc) => Math.max(W, H) / sc <= 2560) ?? 8;
      s = {session: `s_${hex8(fnv(`${id}/${this.m.now()}/${this.sessions.size}`)).slice(0, 6)}${hex8(id).slice(4)}`, id, seq: -1, hseq: -1,
        state: lib.local[i] === 0 && lib.tier[i] !== 2 ? "fetching" : "decoding", W, H, scale,
        baseW: Math.round(W / scale), baseH: Math.round(H / scale), used: Date.now(), role, fullRes: true};
      if (this.proxies.has(id)) {
        // Opened from the proxy: ready at once, without the original (full_res while its root is online).
        s.proxy = true;
        s.state = "ready";
        s.fullRes = !away;
      }
      this.sessions.set(s.session, s);
      while (this.sessions.size > 4) {
        const oldest = [...this.sessions.values()].sort((a, b) => a.used - b.used)[0];
        this.sessions.delete(oldest.session);
      }
      if (!s.proxy) this.warm(s);
    }
    s.used = Date.now();
    const e = this.editOf(id);
    const p = e.params ? parseParams(e.params) : this.defaultsFor(id);
    const model = lib.models[lib.cam[i]];
    const lensName = lib.lenses[lib.lens[i]];
    const lens = lensName && LENS_CAPS[model] ? {...LENS_CAPS[model]} : {distortion: false, vignette: false, ca: false};
    return {
      session: s.session, id, sha, edit_rev: lib.editRev[i], params: e.params ? clone(e.params) : null,
      defaults: this.defaultsFor(id), size: developedSize(p, s.W, s.H), full: developedSize(p, s.W, s.H, {noCrop: true}),
      base: {scale: s.scale, width: s.baseW, height: s.baseH, state: s.state},
      capabilities: {develop: true, reason: null, lens, wb_as_shot: {...AS_SHOT}, full_res: s.proxy ? this.fullRes(s) : true},
    };
  }

  // A session opened from a proxy has its original when it is local or its root is online.
  fullRes(s) {
    const i = this.assetOr404(s.id);
    const lib = this.lib;
    const v = !(lib.local[i] === 0 && lib.tier[i] !== 2 && !this.m.storage.online(s.role));
    if (v !== s.fullRes) {
      s.fullRes = v;
      this.m.bus.emit("develop", {session: s.session, state: s.state, error: null, full_res: v});
    }
    return v;
  }

  async warm(s) {
    const emit = () => this.m.bus.emit("develop", {session: s.session, state: s.state, error: null, full_res: true});
    if (s.state === "fetching") {
      emit();
      await this.m.wait(300);
      s.state = "decoding";
    }
    emit();
    await this.m.wait(400);
    this.base(s);
    s.state = "ready";
    this.proxies.add(s.id);
    emit();
  }

  base(s) {
    const baseId = this.lib.copyOf[s.id - 1] || s.id;
    if (!s.base) s.base = buildBase(s.W, s.H, baseId % 8);
    return s.base;
  }

  expire() {
    const now = Date.now();
    for (const [k, s] of this.sessions) if (now - s.used > 600000) this.sessions.delete(k);
  }

  session(id) {
    this.expire();
    const s = typeof id === "string" ? this.sessions.get(id) : null;
    if (!s) throw fail(404, "session_gone", "the Develop session is closed; open it again");
    if (!this.lib.has(s.id)) { this.sessions.delete(id); throw fail(404, "session_gone", "the asset is gone"); }
    s.used = Date.now();
    return s;
  }

  close(body) {
    for (const k of Object.keys(body)) if (k !== "session") throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.session !== "string") throw badRequest("session", "session is required");
    this.sessions.delete(body.session);
    return {closed: true};
  }

  async ready(s, check) {
    const deadline = Date.now() + 30000 / Math.max(1, this.m.speed);
    while (s.state !== "ready") {
      if (s.state === "failed") throw fail(422, "decode_failed", "the core could not decode this file");
      if (Date.now() > deadline) throw fail(503, "not_ready", "the base image is not ready yet");
      await new Promise((r) => setTimeout(r, 15));
      check();
    }
  }

  checkParams(body) {
    if (body.params === undefined || body.params === null) return null;
    return body.params;
  }

  async render(body, signal) {
    for (const k of Object.keys(body)) if (!["session", "seq", "params", "view", "fmt", "quality"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.session !== "string") throw badRequest("session", "session is required");
    const s = this.session(body.session);
    if (!isInt(body.seq) || body.seq < 0) throw badRequest("seq", "seq must be a non-negative integer");
    const params = this.checkParams(body);
    const p = this.effective(s, params);
    const v = body.view;
    if (!v || typeof v !== "object" || Array.isArray(v)) throw badRequest("view", "view is required");
    for (const k of Object.keys(v)) if (!["x", "y", "w", "h", "out_w", "out_h", "flags"].includes(k)) throw badRequest(`view.${k}`, `unknown field view.${k}`);
    for (const k of ["x", "y", "w", "h"]) {
      if (typeof v[k] !== "number" || v[k] < 0 || v[k] > 1) throw badRequest(`view.${k}`, `view.${k} must be a number from 0 to 1`);
    }
    if (v.w <= 0) throw badRequest("view.w", "view.w must be above 0");
    if (v.h <= 0) throw badRequest("view.h", "view.h must be above 0");
    if (v.x + v.w > 1 + 1e-9) throw badRequest("view.w", "view.x + view.w must be at most 1");
    if (v.y + v.h > 1 + 1e-9) throw badRequest("view.h", "view.y + view.h must be at most 1");
    for (const k of ["out_w", "out_h"]) if (!isInt(v[k]) || v[k] < 1 || v[k] > 8192) throw badRequest(`view.${k}`, `view.${k} must be an integer from 1 to 8192`);
    const flags = v.flags ?? [];
    if (!Array.isArray(flags) || !flags.every((f) => f === "no_crop")) throw badRequest("view.flags", "view.flags may only contain no_crop");
    const fmt = body.fmt ?? "rgba8";
    if (fmt !== "rgba8" && fmt !== "jpeg") throw badRequest("fmt", "fmt must be rgba8 or jpeg");
    if (body.quality !== undefined && (fmt !== "jpeg" || !isInt(body.quality) || body.quality < 1 || body.quality > 100)) {
      throw badRequest("quality", "quality is an integer 1 to 100, with fmt jpeg only");
    }
    if (body.seq < s.seq) throw fail(409, "superseded", "a newer render replaced this one");
    s.seq = body.seq;
    const check = () => {
      if (signal?.aborted) throw new DOMException("The operation was aborted.", "AbortError");
      if (s.seq > body.seq) throw fail(409, "superseded", "a newer render replaced this one");
    };
    await this.ready(s, check);
    check();
    // 1:1 from a proxy needs the original (API.md 6.2).
    if (s.proxy && !this.fullRes(s) && v.w * developedSize(p, s.W, s.H).width / 2 < v.out_w) {
      throw fail(503, "root_offline", `the original is on the ${s.role} root, which is not online`, {root: s.role});
    }
    const pixels = renderFrame(p, {W: s.W, H: s.H, variant: s.id % 8, view: {...v, flags}, base: this.base(s)});
    const headers = {
      "X-OKPhotos-Width": String(v.out_w), "X-OKPhotos-Height": String(v.out_h), "X-OKPhotos-Seq": String(body.seq),
      "X-OKPhotos-Scale": String(s.scale), "X-OKPhotos-Format": "rgba8",
    };
    if (fmt === "jpeg" && typeof OffscreenCanvas === "function") {
      const c = new OffscreenCanvas(v.out_w, v.out_h);
      c.getContext("2d").putImageData(new ImageData(pixels, v.out_w, v.out_h), 0, 0);
      const blob = await c.convertToBlob({type: "image/jpeg", quality: (body.quality ?? 85) / 100});
      return {body: blob, type: "image/jpeg", headers: {...headers, "X-OKPhotos-Format": "jpeg"}};
    }
    // Without OffscreenCanvas (Node) a jpeg request gets the raw frame (mock simplification).
    return {body: pixels, type: "application/octet-stream", headers};
  }

  async histogram(body) {
    for (const k of Object.keys(body)) if (!["session", "seq", "params"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.session !== "string") throw badRequest("session", "session is required");
    const s = this.session(body.session);
    if (!isInt(body.seq) || body.seq < 0) throw badRequest("seq", "seq must be a non-negative integer");
    const p = this.effective(s, this.checkParams(body));
    if (body.seq < s.hseq) throw fail(409, "superseded", "a newer histogram request replaced this one");
    s.hseq = body.seq;
    await this.ready(s, () => { if (s.hseq > body.seq) throw fail(409, "superseded", "a newer histogram request replaced this one"); });
    const dev = developedSize(p, s.baseW, s.baseH);
    const w = Math.min(256, dev.width);
    const h = Math.max(1, Math.round((w * dev.height) / dev.width));
    const px = renderFrame(p, {W: s.W, H: s.H, variant: s.id % 8, view: {x: 0, y: 0, w: 1, h: 1, out_w: w, out_h: h, flags: []}, base: this.base(s)});
    return {seq: body.seq, ...histogram(px, dev.width * dev.height)};
  }

  wbPick(body) {
    for (const k of Object.keys(body)) if (!["session", "params", "x", "y", "flags"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.session !== "string") throw badRequest("session", "session is required");
    const s = this.session(body.session);
    const p = this.effective(s, this.checkParams(body));
    for (const k of ["x", "y"]) if (typeof body[k] !== "number" || body[k] < 0 || body[k] > 1) throw badRequest(k, `${k} must be a number from 0 to 1`);
    const flags = body.flags ?? [];
    if (!Array.isArray(flags) || !flags.every((f) => f === "no_crop")) throw badRequest("flags", "flags may only contain no_crop");
    if (s.state !== "ready") throw fail(503, "not_ready", "the base image is not ready yet");
    return wbPick(p, {W: s.W, H: s.H, variant: s.id % 8}, body.x, body.y, flags.includes("no_crop"));
  }

  // ---- paste and presets (6.5) ---------------------------------------------------------------

  paste(body) {
    for (const k of Object.keys(body)) if (!["from", "params", "to", "groups"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if ((body.from === undefined) === (body.params === undefined)) throw badRequest("from", "exactly one of from and params is required");
    const to = reqIds(body, "to", 10000);
    const groups = checkGroups(body.groups);
    let source;
    if (body.from !== undefined) {
      if (!isInt(body.from)) throw badRequest("from", "from must be an asset id");
      if (!this.lib.has(body.from)) throw fail(404, "asset_not_found", "unknown asset ids", {ids: [body.from]});
      const e = this.editOf(body.from);
      source = e.params ? parseParams(e.params) : this.defaultsFor(body.from);
    } else {
      source = parseParams(body.params);
    }
    const unknown = to.filter((id) => !this.lib.has(id));
    if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    const updated = [];
    const skipped = [];
    for (const id of to) {
      const i = id - 1;
      if (!this.lib.developOf(i).ok) { skipped.push({id, reason: "unsupported_file"}); continue; }
      const e = this.editOf(id);
      const base = e.params ? parseParams(e.params) : this.defaultsFor(id);
      const next = canonicalParams(pasteGroups(base, source, groups));
      if (e.params && JSON.stringify(next) === JSON.stringify(e.params)) { skipped.push({id, reason: "unchanged"}); continue; }
      this.store(id, next, "Paste");
      updated.push({id, edit_rev: this.lib.editRev[i], meta_rev: this.lib.metaRev[i]});
    }
    if (updated.length) {
      const ids = updated.map((u) => u.id);
      this.m.bus.emit("assets", {reason: "edit", ids: ids.length <= 500 ? ids : null, folder_ids: [...new Set(ids.map((x) => this.lib.folder[x - 1]))]});
      this.m.storage.planChanged();
    }
    return {updated, skipped};
  }

  addPreset({id, name, groups, params}, at) {
    const full = parseParams(params);
    const kept = {v: 1};
    for (const g of groups) for (const k of GROUPS[g]) kept[k] = clone(full[k]);
    const preset = {id: id ?? ++this.presetSeq, name, groups, params: kept, created_at: at};
    this.presets.set(preset.id, preset);
    return preset;
  }

  listPresets() {
    return {presets: [...this.presets.values()].sort((a, b) => a.name.toLowerCase().localeCompare(b.name.toLowerCase())).map((p) => clone(p))};
  }

  savePreset(body) {
    for (const k of Object.keys(body)) if (!["id", "name", "groups", "params"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (body.id !== undefined && (!isInt(body.id) || !this.presets.has(body.id))) throw fail(404, "preset_not_found", `no preset ${body.id}`);
    if (typeof body.name !== "string" || [...body.name].length < 1 || [...body.name].length > 100) throw badRequest("name", "name is 1 to 100 characters");
    const groups = checkGroups(body.groups);
    if (!body.params || typeof body.params !== "object") throw badRequest("params", "params is required");
    parseParams(body.params);
    for (const p of this.presets.values()) {
      if (p.id !== body.id && p.name.toLowerCase() === body.name.toLowerCase()) throw fail(409, "conflict", "a preset with this name exists");
    }
    const created = body.id ? this.presets.get(body.id).created_at : ts(this.m.now());
    const preset = clone(this.addPreset({id: body.id, name: body.name, groups, params: body.params}, created));
    this.save();
    return {preset};
  }

  deletePreset(id) {
    if (!this.presets.has(id)) throw fail(404, "preset_not_found", `no preset ${id}`);
    this.presets.delete(id);
    this.save();
    return {deleted: id};
  }

  // ---- export presets (6.6) ------------------------------------------------------------------

  parseExportNaming(raw, ext) {
    if (raw === undefined || raw === null) return null;
    if (typeof raw !== "object" || Array.isArray(raw)) throw badRequest("naming", "naming must be an object");
    for (const k of Object.keys(raw)) if (!["template", "custom_text", "seq_start", "seq_pad"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const cfg = {
      template: raw.template === undefined || raw.template === "" ? DEFAULT_NAMING.template : raw.template,
      custom_text: raw.custom_text === undefined ? "" : raw.custom_text,
      seq_start: raw.seq_start === undefined ? DEFAULT_NAMING.seq_start : raw.seq_start,
      seq_pad: raw.seq_pad === undefined ? DEFAULT_NAMING.seq_pad : raw.seq_pad,
    };
    if (typeof cfg.template !== "string") throw badRequest("naming", "naming template must be a string");
    if (typeof cfg.custom_text !== "string") throw badRequest("custom_text", "custom_text must be a string");
    const errs = validateNaming(cfg, {ext});
    const first = Object.keys(errs)[0];
    if (first) throw badRequest(first, errs[first]);
    return cfg;
  }

  listExportPresets() {
    return {presets: [...this.exportPresets.values()].sort((a, b) => a.name.toLowerCase().localeCompare(b.name.toLowerCase()) || a.id - b.id).map((p) => clone(p))};
  }

  saveExportPreset(body) {
    const allowed = ["id", "name", "ask_dest", "dest", "format", "gpu", "reencode", "quality", "subsampling", "long_edge", "colorspace", "sharpen", "metadata", "on_conflict", "naming"];
    for (const k of Object.keys(body)) if (!allowed.includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (body.id !== undefined && (!isInt(body.id) || !this.exportPresets.has(body.id))) throw fail(404, "preset_not_found", `no preset ${body.id}`);
    if (typeof body.name !== "string") throw badRequest("name", "name is 1 to 100 characters");
    const name = body.name.trim();
    if ([...name].length < 1 || [...name].length > 100 || /[\x00-\x1f\x7f]/.test(name)) throw badRequest("name", "name is 1 to 100 characters");
    const askDest = body.ask_dest === true;
    if (body.ask_dest !== undefined && typeof body.ask_dest !== "boolean") throw badRequest("ask_dest", "ask_dest must be a boolean");
    let dest = "";
    if (!askDest) {
      const cleaned = typeof body.dest === "string" && !/[\x00-\x1f\x7f]/.test(body.dest) ? cleanAbs(body.dest.trim()) : null;
      if (cleaned === null) throw badRequest("dest", "dest must be an absolute path");
      const roots = ["working", "picked", "backup", "previews"].map((r) => this.m.storage.roots[r].path).filter((p) => p && !p.startsWith("okdisk://"));
      if ([...roots, this.m.stateDir, this.m.cacheDir].some((r) => isInside(cleaned, r))) {
        throw badRequest("dest", "dest must not be inside a storage root, the state or the cache directory");
      }
      dest = cleaned;
    }
    const opt = (k, values, dflt) => {
      if (body[k] === undefined) return dflt;
      if (!values.includes(body[k])) throw badRequest(k, `${k} must be one of ${values.join(", ")}`);
      return body[k];
    };
    const format = opt("format", ["jpeg", "tiff8", "tiff16"], "jpeg");
    const quality = body.quality === undefined ? 90 : body.quality;
    if (!isInt(quality) || quality < 1 || quality > 100) throw badRequest("quality", "quality must be from 1 to 100");
    const subsampling = opt("subsampling", ["444", "420"], "420");
    const gpu = opt("gpu", [true, false], true);
    const reencode = opt("reencode", [true, false], false);
    const longEdge = body.long_edge === undefined ? 0 : body.long_edge;
    if (!isInt(longEdge) || (longEdge !== 0 && (longEdge < 16 || longEdge > 65535))) throw badRequest("long_edge", "long_edge must be 0 or from 16 to 65535");
    const colorspace = opt("colorspace", ["srgb"], "srgb");
    const sharpen = opt("sharpen", ["none", "screen", "print"], "screen");
    const metadata = opt("metadata", ["all", "no_gps", "none"], "all");
    const onConflict = opt("on_conflict", ["suffix", "skip", "replace"], "suffix");
    const ext = format === "jpeg" ? ".jpg" : ".tif";
    const naming = this.parseExportNaming(body.naming, ext) || {...DEFAULT_NAMING};
    for (const p of this.exportPresets.values()) {
      if (p.id !== body.id && p.name.toLowerCase() === name.toLowerCase()) throw fail(409, "conflict", "an export preset with this name exists");
    }
    const now = ts(this.m.now());
    const id = body.id ?? ++this.exportPresetSeq;
    const createdAt = body.id ? this.exportPresets.get(body.id).created_at : now;
    const preset = {
      id, name, ask_dest: askDest, dest, format, gpu, reencode, quality, subsampling,
      long_edge: longEdge, colorspace, sharpen, metadata, on_conflict: onConflict, naming,
      created_at: createdAt, updated_at: now,
    };
    this.exportPresets.set(id, preset);
    this.save();
    return {preset: clone(preset)};
  }

  deleteExportPreset(id) {
    if (!isInt(id) || !this.exportPresets.has(id)) throw fail(404, "preset_not_found", `no preset ${id}`);
    this.exportPresets.delete(id);
    this.save();
    return {deleted: 1};
  }

  // ---- export (6.6) --------------------------------------------------------------------------
  //
  // Checks run in the order of the real handler (internal/develop/export.go): body fields, ids or
  // filter, the options (dest first), the filter, the ids, then the destination is created. The
  // per-item behaviour follows the real job too (WP-D6):
  //   - progress unit "assets", the message is the asset's name;
  //   - an asset that cannot be developed is skipped as unsupported_file; an existing output name
  //     under on_conflict "skip" is skipped as dest_exists (names are looked up in the mock
  //     filesystem, where every exported file is written, so a second export into the same
  //     folder meets the first one's files);
  //   - without "export" in the core capabilities (GET /api/status core.caps) JPEG is rendered
  //     by the fallback (a warning in the job log) and TIFF items fail with not_implemented, as
  //     on the daemon until WP-A8b. control.setCoreCaps([... "export"]) is the switch;
  //   - control.failNextExports(n, code) fails the next n items (io_error by default);
  //   - exportDelay (ms per item, default 30, divided by the mock's speed) paces the job.
  export(body) {
    const allowed = ["ids", "filter", "dest", "format", "quality", "subsampling", "gpu", "reencode", "long_edge", "colorspace", "sharpen", "metadata", "on_conflict", "naming"];
    for (const k of Object.keys(body)) if (!allowed.includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if ((body.ids === undefined || body.ids === null) === (body.filter === undefined || body.filter === null)) throw badRequest("ids", "give exactly one of ids and filter");
    const useIds = body.ids !== undefined && body.ids !== null;
    if (useIds && (!Array.isArray(body.ids) || body.ids.length < 1 || body.ids.length > 50000)) throw badRequest("ids", "ids must list 1 to 50000 asset ids");
    // API.md 6.6: dest is cleaned (the result carries the cleaned path); a repeated id is exported once.
    const dest = cleanAbs(body.dest);
    if (dest === null) throw badRequest("dest", "dest must be an absolute path");
    body = {...body, dest};
    if (useIds && Array.isArray(body.ids)) body.ids = [...new Set(body.ids)];
    const roots = ["working", "picked", "backup", "previews"].map((r) => this.m.storage.roots[r].path).filter((p) => p && !p.startsWith("okdisk://"));
    if ([...roots, this.m.stateDir, this.m.cacheDir].some((r) => isInside(body.dest, r))) {
      throw badRequest("dest", "dest must not be inside a storage root, the state or the cache directory");
    }
    const opt = (k, values, dflt) => {
      if (body[k] === undefined) return dflt;
      if (!values.includes(body[k])) throw badRequest(k, `${k} must be one of ${values.join(", ")}`);
      return body[k];
    };
    const format = opt("format", ["jpeg", "tiff8", "tiff16"], "jpeg");
    if (body.quality !== undefined && (!isInt(body.quality) || body.quality < 1 || body.quality > 100)) throw badRequest("quality", "quality must be from 1 to 100");
    opt("subsampling", ["444", "420"], "420");
    opt("gpu", [true, false], true);
    opt("reencode", [true, false], false);
    if (body.long_edge !== undefined && (!isInt(body.long_edge) || (body.long_edge !== 0 && (body.long_edge < 16 || body.long_edge > 65535)))) {
      throw badRequest("long_edge", "long_edge must be 0 or from 16 to 65535");
    }
    opt("colorspace", ["srgb"], "srgb");
    opt("sharpen", ["none", "screen", "print"], "screen");
    opt("metadata", ["all", "no_gps", "none"], "all");
    const onConflict = opt("on_conflict", ["suffix", "skip", "replace"], "suffix");
    const ext = format === "jpeg" ? ".jpg" : ".tif";
    const naming = this.parseExportNaming(body.naming, ext);
    let ids;
    if (!useIds) {
      const f = parseFilterString(body.filter, this.lib);
      ids = select(this.lib, f).ids;
    } else {
      ids = reqIds(body, "ids", 50000);
      const unknown = ids.filter((id) => !this.lib.has(id));
      if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    }
    this.makeDest(body.dest);
    const exporter = this.m.coreCaps.includes("export");
    const job = this.m.jobs.start("export", {total: ids.length, unit: "assets", run: async (ctx) => {
      const result = {dest: body.dest, exported: 0, skipped: [], failed: [], files: []};
      ctx.partial = result;
      ctx.log("info", `export of ${ids.length} assets to ${body.dest}`);
      let warned = false;
      let seq = naming ? naming.seq_start : 1;
      for (let k = 0; k < ids.length; k++) {
        const id = ids[k];
        const i = id - 1;
        const name = this.lib.has(id) ? this.lib.names[i] : "";
        ctx.progress(k, undefined, name);
        await ctx.sleep(this.exportDelay);
        if (!this.lib.has(id)) { result.failed.push({id, error: "asset_not_found", message: "the asset no longer exists"}); ctx.progress(k + 1); continue; }
        if (!this.lib.developOf(i).ok) { result.skipped.push({id, reason: "unsupported_file"}); ctx.progress(k + 1, undefined, name); continue; }
        let out;
        if (naming) {
          const cap = Number.isNaN(this.lib.captured[i]) ? "" : ts(this.lib.captured[i]).replace("Z", "");
          const imp = ts(this.lib.imported[i]);
          const r = renderFilename(naming, {name, captured_at: cap, imported_at: imp}, seq++, ext);
          if (r.error) { result.failed.push({id, error: "bad_params", message: r.error}); ctx.progress(k + 1, undefined, name); continue; }
          out = r.name;
        } else {
          out = name.replace(/\.[^.]+$/, "") + ext;
        }
        const stem = out.slice(0, out.length - ext.length);
        const exists = (n) => !!this.m.fs.stat(`${body.dest}/${n}`);
        if (exists(out)) {
          if (onConflict === "skip") { result.skipped.push({id, reason: "dest_exists"}); ctx.progress(k + 1, undefined, name); continue; }
          if (onConflict === "suffix") { let n = 2; while (exists(`${stem}-${n}${ext}`)) n++; out = `${stem}-${n}${ext}`; }
        }
        const failure = this.exportFailure(i, format, exporter);
        if (failure) {
          ctx.log("error", `${name} (asset ${id}): ${failure.message}`);
          result.failed.push({id, ...failure});
          ctx.progress(k + 1, undefined, name);
          continue;
        }
        if (format === "jpeg" && !exporter && !warned) {
          warned = true;
          ctx.log("warn", "the C core has no exporter yet (WP-A8b): JPEG files are rendered without ICC profile, EXIF or output sharpening");
        }
        this.m.fs.file(`${body.dest}/${out}`, 1000000 + (fnv(`${id}-${out}`) % 9000000), "export", this.m.now());
        result.exported++;
        if (result.files.length < 1000) result.files.push(out);
        ctx.progress(k + 1, undefined, name);
      }
      ctx.log("info", `exported ${result.exported}, skipped ${result.skipped.length}, failed ${result.failed.length}`);
      return result;
    }});
    return {job_id: job.id};
  }

  // The output directory is created if missing (403 fs_denied where it cannot be, 400 fs_not_dir
  // when the path or a parent is a file).
  makeDest(dest) {
    const fsx = this.m.fs;
    let p = dest;
    const missing = [];
    for (;;) {
      const st = fsx.stat(p);
      if (st) {
        if (!st.dir) throw fail(400, "fs_not_dir", `${dest} is not a directory`);
        if (!st.writable) throw fail(403, "fs_denied", `cannot create or write ${dest}`);
        break;
      }
      missing.push(p);
      p = p.slice(0, p.lastIndexOf("/")) || "/";
    }
    for (const dir of missing.reverse()) fsx.mkdir(dir);
  }

  // Why item i fails, or null: an injected fault, TIFF without the core's exporter, a root that
  // is offline for an asset that is not in the cache.
  exportFailure(i, format, exporter) {
    if (this.exportFaults.n > 0) {
      this.exportFaults.n--;
      return {error: this.exportFaults.code, message: `injected ${this.exportFaults.code} (mock)`};
    }
    if (format !== "jpeg" && !exporter) return {error: "not_implemented", message: "export is not implemented yet (WP-A8b)"};
    const role = this.lib.tier[i] === 1 ? "picked" : "working";
    if (this.lib.local[i] === 0 && this.lib.tier[i] !== 2 && !this.m.storage.online(role)) {
      return {error: "root_offline", message: `the ${role} root is not online`};
    }
    return null;
  }
}
