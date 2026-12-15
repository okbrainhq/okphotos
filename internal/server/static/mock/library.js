// mock/library.js - the synthetic catalog of the mock API: a columnar store of assets (typed
// arrays, so 100,000 assets stay small and fast), folders, keywords, collections, the marks rules
// of docs/API.md 4.5 (PLAN 6.13, R1-R5), trash and move. Every name is synthetic.
import {prng, fnv, fnvInt, hex8, fail, badRequest, ts, wallClock, isInt} from "./util.js";

export const KINDS = ["raw", "jpeg", "video", "other"];
export const FLAGS = ["none", "pick", "reject"];                     // internal codes
export const FLAG_ORDER = ["pick", "none", "reject"];               // table order (API.md 3.3)
export const LABELS = ["none", "red", "yellow", "green", "blue", "purple"];
export const LABEL_ORDER = ["red", "yellow", "green", "blue", "purple", "none"];
export const TIERS = ["working", "picked", "inbox"];
export const LOCALS = ["none", "cached", "inbox"];

// Camera bodies of the owner's kit (model strings as recorded); file names are synthetic.
const CAMERAS = [
  {model: "LEICA Q2", make: "LEICA CAMERA AG", prefix: "LQ2_", ext: "DNG", w: 8368, h: 5584, weight: 40,
    lenses: [{name: "SUMMILUX 1:1.7/28 ASPH.", f: [28, 28], a: [1.7, 16]}], mb: [70, 95], offset: "+09:00"},
  {model: "ILCE-7CM2", make: "SONY", prefix: "A7C_", ext: "ARW", w: 7008, h: 4672, weight: 25,
    lenses: [{name: "FE 35mm F1.8", f: [35, 35], a: [1.8, 16]}, {name: "FE 24-70mm F2.8 GM II", f: [24, 70], a: [2.8, 22]},
      {name: "", f: [0, 0], a: [0, 0]}], mb: [35, 70], offset: null},
  {model: "ILCE-7M4", make: "SONY", prefix: "A74_", ext: "ARW", w: 7008, h: 4672, weight: 20,
    lenses: [{name: "FE 24-105mm F4 G OSS", f: [24, 105], a: [4, 22]}, {name: "FE 50mm F1.2 GM", f: [50, 50], a: [1.2, 16]}],
    mb: [35, 75], offset: "+00:00"},
  {model: "DSC-RX100M7", make: "SONY", prefix: "RX7_", ext: "ARW", w: 5472, h: 3648, weight: 15,
    lenses: [{name: "24-200mm F2.8-4.5", f: [9, 72], a: [2.8, 11]}], mb: [18, 24], offset: null},
];
const WORDS = ["Harbour", "Coast", "Market", "Forest", "Studio", "Garden", "Bridge", "Rooftops", "Lanterns",
  "Snowfield", "Riverside", "Station", "Orchard", "Dunes", "Old Town", "Night Walk", "Workshop", "Lakeside",
  "Hills", "Ferry", "Temple Steps", "Canal", "Viaduct", "Meadow"];
const ISOS = [100, 125, 160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600, 2000, 3200, 6400, 12800];
const SHUTTERS = [1 / 8000, 1 / 4000, 1 / 2000, 1 / 1000, 1 / 500, 1 / 250, 1 / 125, 1 / 60, 1 / 30, 1 / 15, 1 / 8, 0.5];

const COLUMNS = {
  folder: Uint32Array, kind: Uint8Array, cam: Uint8Array, lens: Uint16Array, iso: Uint32Array,
  shutter: Float64Array, aperture: Float64Array, focal: Float64Array, width: Uint16Array, height: Uint16Array,
  orient: Uint8Array, captured: Float64Array, day: Int32Array, imported: Float64Array, size: Float64Array,
  rating: Uint8Array, flag: Uint8Array, label: Uint8Array, damaged: Uint8Array, tier: Uint8Array, local: Uint8Array,
  edited: Uint8Array, editRev: Uint32Array, metaRev: Uint32Array, sidecarRev: Uint32Array, stack: Int32Array,
  stackTop: Uint8Array, trashed: Float64Array, trashDone: Uint8Array, gone: Uint8Array, unsupported: Uint8Array,
  embedded: Uint8Array, importNo: Uint32Array, verified: Float64Array, copyOf: Uint32Array,
};

export function shaOf(id) {
  let h = fnv("okphotos-mock-" + id);
  let out = hex8(id);
  while (out.length < 64) { h = fnvInt(h, id + out.length); out += hex8(h); }
  return out.slice(0, 64);
}
export function idOfSha(sha) {
  if (!/^[0-9a-f]{64}$/.test(sha)) return 0;
  const id = parseInt(sha.slice(0, 8), 16);
  return id > 0 && shaOf(id) === sha ? id : 0;
}

export class Library {
  constructor({assets = 100000, seed = 1, now = Date.now(), empty = false} = {}) {
    this.seed = seed;
    this.now = now;
    this.n = 0;
    this.cap = 0;
    this.cols = {};
    this.grow(Math.max(16, assets + 1024));
    this.names = [];
    this.nameLower = [];
    this.copyName = [];
    this.sourcePath = [];
    this.models = [""];
    this.makes = [""];
    this.lenses = [""];
    this.folders = new Map(); // id -> {id, parent_id, name, path}
    this.folderSeq = 0;
    this.keywords = new Map(); // id -> {id, name}
    this.keywordSeq = 0;
    this.assetKeywords = new Map(); // asset id -> Set(keyword id)
    this.collections = new Map(); // id -> {id, name, created_at, members: Set}
    this.collectionSeq = 0;
    this.edits = new Map(); // asset id -> {params, updated_at, history: [...]}
    this.liveOps = new Map(); // asset id -> op record (non-terminal ops)
    this.movedFrom = new Map(); // asset id -> stored path while a move is pending
    this.importIds = [];
    this.version = 0; // bumps on any change that affects filters or sorting
    this.sortCache = new Map();
    this.settings = () => ({auto_demote: false});
    if (!empty) this.generate(assets);
  }

  // ---- storage -----------------------------------------------------------------------------

  grow(cap) {
    for (const [name, Type] of Object.entries(COLUMNS)) {
      const next = new Type(cap);
      if (this.cols[name]) next.set(this.cols[name].subarray(0, this.n));
      this.cols[name] = next;
      this[name] = next;
    }
    this.cap = cap;
  }

  stringIndex(table, value) {
    let i = table.indexOf(value);
    if (i < 0) { table.push(value); i = table.length - 1; }
    return i;
  }

  // Adds an asset row; returns its id. `a` holds column values by name plus name/model/lens.
  addRow(a) {
    if (this.n >= this.cap) this.grow(this.cap * 2);
    const i = this.n++;
    for (const name of Object.keys(COLUMNS)) this[name][i] = a[name] ?? 0;
    this.cam[i] = this.stringIndex(this.models, a.model || "");
    if (this.makes.length < this.models.length) this.makes.push(a.make || "");
    this.lens[i] = this.stringIndex(this.lenses, a.lensName || "");
    this.names[i] = a.name;
    this.nameLower[i] = a.name.toLowerCase();
    this.copyName[i] = a.copyName || "";
    this.sourcePath[i] = a.source || null;
    this.version++;
    return i + 1;
  }

  // ---- folders -----------------------------------------------------------------------------

  addFolder(parentId, name) {
    const parent = parentId ? this.folders.get(parentId) : null;
    const f = {id: ++this.folderSeq, parent_id: parentId || null, name, path: parent ? `${parent.path}/${name}` : name};
    this.folders.set(f.id, f);
    this.folderList = null;
    return f;
  }
  folderByPath(path) {
    const low = String(path || "").toLowerCase();
    for (const f of this.folders.values()) if (f.path.toLowerCase() === low) return f;
    return null;
  }
  // Creates every missing folder of a "/"-separated library path; returns the last one.
  ensureFolderPath(path) {
    if (!path) return null;
    let parent = null;
    let cur = "";
    for (const part of path.split("/")) {
      cur = cur ? `${cur}/${part}` : part;
      parent = this.folderByPath(cur) || this.addFolder(parent?.id || null, part);
    }
    return parent;
  }
  children(id) { return [...this.folders.values()].filter((f) => f.parent_id === id); }
  descendants(id) {
    const out = new Set([id]);
    let grew = true;
    while (grew) {
      grew = false;
      for (const f of this.folders.values()) {
        if (f.parent_id && out.has(f.parent_id) && !out.has(f.id)) { out.add(f.id); grew = true; }
      }
    }
    return out;
  }
  sortedFolders() {
    return [...this.folders.values()].sort((a, b) => (a.path < b.path ? -1 : a.path > b.path ? 1 : 0));
  }

  // ---- generation --------------------------------------------------------------------------

  generate(total) {
    const r = prng(this.seed);
    const leaves = [];
    for (let year = 2019; year <= 2026; year++) {
      const yearFolder = this.addFolder(null, String(year));
      const months = [];
      for (let m = 1; m <= 12; m++) if (r.chance(0.7) || (year === 2026 && m === 12)) months.push(m);
      for (const m of months) {
        const name = `${year}-${String(m).padStart(2, "0")} ${r.pick(WORDS)}`;
        const shoot = this.addFolder(yearFolder.id, name);
        const start = Date.UTC(year, m - 1, r.int(1, 20), r.int(6, 17), r.int(0, 59), r.int(0, 59));
        if (r.chance(0.15)) {
          const days = r.int(2, 3);
          for (let d = 1; d <= days; d++) {
            leaves.push({folder: this.addFolder(shoot.id, `Day ${d}`), start: start + (d - 1) * 86400000, weight: r() + 0.3});
          }
        } else {
          leaves.push({folder: shoot, start, weight: r() + 0.4});
        }
      }
    }
    const scans = this.addFolder(null, "Scans");
    leaves.push({folder: this.addFolder(scans.id, "Film 01"), start: NaN, weight: 0.05, scans: true});
    leaves.push({folder: this.addFolder(scans.id, "Film 02"), start: NaN, weight: 0.04, scans: true});
    this.addFolder(null, "Unsorted"); // an empty top-level folder

    leaves.sort((a, b) => (a.scans ? 1 : 0) - (b.scans ? 1 : 0) || a.start - b.start);
    const wsum = leaves.reduce((s, l) => s + l.weight, 0);
    // Quotas that add up to exactly `total`; every leaf (the scans too) gets its share.
    const quotas = leaves.map((l) => Math.floor((l.weight / wsum) * total));
    const lastPhoto = leaves.map((l) => !l.scans).lastIndexOf(true);
    quotas[lastPhoto] += total - quotas.reduce((s, q) => s + q, 0);
    const counters = CAMERAS.map(() => r.int(100, 4000));
    let made = 0;
    const lastLeaf = leaves.filter((l) => !l.scans).at(-1);
    for (let li = 0; li < leaves.length && made < total; li++) {
      const leaf = leaves[li];
      const quota = Math.min(quotas[li], total - made);
      const camIdx = weightedCamera(r);
      const cam = CAMERAS[camIdx];
      const lens = r.pick(cam.lenses);
      let t = leaf.start;
      const importedAt = Math.min(this.now - 3600000, (Number.isNaN(leaf.start) ? Date.UTC(2025, 3, 2) : leaf.start) + r.int(1, 9) * 86400000);
      const importNo = this.importIds.push(`i_${String(this.importIds.length + 1).padStart(5, "0")}`);
      for (let k = 0; k < quota && made < total; k++) {
        t += r.int(2, 120) * 1000 + (r.chance(0.02) ? r.int(1, 5) * 3600000 : 0);
        const isInbox = leaf === lastLeaf && k >= quota - 60;
        if (leaf.scans) {
          this.addRow(this.syntheticScan(r, leaf.folder.id, made, importedAt, importNo));
          made++;
          continue;
        }
        const roll = r();
        const kindCode = roll < 0.02 ? 1 : roll < 0.03 ? 2 : 0;
        const counter = (counters[camIdx] = (counters[camIdx] + 1) % 100000);
        const base = `${cam.prefix}${String(counter).padStart(5, "0")}`;
        const row = this.syntheticPhoto(r, cam, lens, kindCode, base, leaf.folder.id, t, importedAt, importNo, isInbox);
        const id = this.addRow(row);
        made++;
        if (kindCode === 0 && r.chance(0.03) && made < total && k + 1 < quota) {
          k++; // the pair's JPEG counts towards the folder's quota
          // RAW+JPEG pair: a stack whose top is the RAW.
          const jpg = {...row, kind: 1, name: `${base}.JPG`, size: Math.round(row.size / 7), embedded: 0,
            unsupported: 0, damaged: 0, edited: 0, editRev: 0, stack: id, stackTop: 0, source: row.source.replace(/\.\w+$/, ".JPG")};
          if (row.damaged) { jpg.flag = row.flag; }
          this.stack[id - 1] = id;
          this.stackTop[id - 1] = 1;
          this.addRow(jpg);
          made++;
        }
      }
    }
    // A few keywords and collections.
    for (const name of ["boats", "night", "portrait", "street", "texture", "family", "rain", "light"]) {
      const kw = {id: ++this.keywordSeq, name};
      this.keywords.set(kw.id, kw);
    }
    for (let id = 1; id <= this.n; id++) {
      if (r.chance(0.05)) {
        const set = new Set([r.int(1, this.keywordSeq)]);
        if (r.chance(0.3)) set.add(r.int(1, this.keywordSeq));
        this.assetKeywords.set(id, set);
      }
    }
    for (const name of ["Portfolio", "Prints 2026", "Family album"]) {
      const c = {id: ++this.collectionSeq, name, created_at: ts(Date.UTC(2026, 0, 3 + this.collectionSeq)), members: new Set()};
      this.collections.set(c.id, c);
    }
    for (let id = 1; id <= this.n; id++) {
      if (this.flag[id - 1] === 1 && this.rating[id - 1] >= 4 && r.chance(0.3)) this.collections.get(1).members.add(id);
      else if (r.chance(0.002)) this.collections.get(r.int(2, 3)).members.add(id);
    }
    // A few pending moves (files whose folder changed in the catalog, not yet on the root).
    for (let k = 0; k < 6 && this.n > 100; k++) {
      const id = r.int(1, this.n);
      if (this.tier[id - 1] !== 2 && !this.trashed[id - 1]) this.movedFrom.set(id, `Unsorted/${this.names[id - 1]}`);
    }
    this.version++;
  }

  syntheticPhoto(r, cam, lens, kind, base, folder, t, importedAt, importNo, isInbox) {
    const ext = kind === 0 ? cam.ext : kind === 1 ? "JPG" : "MP4";
    const rr = r();
    const rating = rr < 0.72 ? 0 : rr < 0.78 ? 1 : rr < 0.85 ? 2 : rr < 0.93 ? 3 : rr < 0.98 ? 4 : 5;
    let flag;
    if (rating >= 1) flag = r.chance(0.92) ? 1 : 0;
    else flag = r.chance(0.03) ? 1 : r.chance(0.04) ? 2 : 0;
    const damaged = kind === 0 && r.chance(0.0015) ? 1 : 0;
    if (damaged) flag = 0;
    const want = flag === 1 && !damaged ? 1 : 0;
    let tier = want;
    if (want === 1 && r.chance(0.004)) tier = 0;           // waiting for promotion
    else if (want === 0 && r.chance(0.001)) tier = 1;      // demotion held for approval
    let local = r.chance(0.1) ? 1 : 0;
    if (isInbox) { tier = 2; local = 2; }
    const edited = kind === 0 && !damaged && r.chance(0.08) ? 1 : 0;
    const editRev = edited ? r.int(1, 6) : 0;
    const metaRev = 1 + (rating ? r.int(1, 3) : 0) + editRev;
    const sidecarRev = r.chance(0.003) ? metaRev - 1 : metaRev;
    const portrait = r();
    const orient = portrait < 0.1 ? 6 : portrait < 0.15 ? 8 : 1;
    const trashed = r.chance(0.003) ? importedAt + 86400000 * r.int(1, 30) : 0;
    const captured = r.chance(0.002) ? NaN : t;
    const [fa, fb] = lens.f;
    const focal = kind === 2 ? 0 : fa === fb ? fa : Math.round((fa + r() * (fb - fa)) * 10) / 10;
    const [aa, ab] = lens.a;
    const aperture = kind === 2 || !aa ? 0 : Math.round((aa + Math.pow(r(), 2) * (ab - aa)) * 10) / 10;
    const lr = r();
    return {
      folder, kind, model: cam.model, make: cam.make, lensName: lens.name, name: `${base}.${ext}`,
      iso: kind === 2 ? 0 : r.chance(0.01) ? 0 : r.pick(ISOS), shutter: kind === 2 ? 0 : r.pick(SHUTTERS), aperture, focal,
      width: cam.w, height: cam.h, orient: kind === 2 ? 1 : orient,
      captured, day: Number.isNaN(captured) ? -1 : Math.floor(captured / 86400000), imported: importedAt,
      size: kind === 2 ? r.int(200, 900) * 1048576 : kind === 1 ? r.int(6, 14) * 1048576 : r.int(cam.mb[0], cam.mb[1]) * 1048576 + r.int(0, 1048575),
      rating, flag, label: lr < 0.93 ? 0 : r.int(1, 5), damaged, tier, local, edited, editRev, metaRev, sidecarRev,
      stack: 0, stackTop: 0, trashed, trashDone: trashed && r.chance(0.8) ? 1 : 0, gone: 0,
      unsupported: kind === 0 && !damaged && r.chance(0.001) ? 1 : 0, embedded: kind === 0 ? 1 : 0, importNo,
      verified: tier === 2 ? 0 : importedAt + 120000,
      source: `/media/mock/CARD/DCIM/100MOCK/${base}.${ext}`,
    };
  }

  syntheticScan(r, folder, n, importedAt, importNo) {
    const name = `SCAN_${String(n % 10000).padStart(4, "0")}.TIF`;
    const rating = r.chance(0.2) ? r.int(1, 4) : 0;
    const flag = rating ? 1 : 0;
    return {
      folder, kind: 3, model: "", make: "", lensName: "", name, iso: 0, shutter: 0, aperture: 0, focal: 0,
      width: 6000, height: 4000, orient: 1, captured: NaN, day: -1, imported: importedAt, size: r.int(60, 140) * 1048576,
      rating, flag, label: 0, damaged: 0, tier: flag, local: 0, edited: 0, editRev: 0, metaRev: 1 + rating, sidecarRev: 1 + rating,
      stack: 0, stackTop: 0, trashed: 0, trashDone: 0, gone: 0, unsupported: 0, embedded: 0, importNo, verified: importedAt + 120000,
      source: `/home/mock/Pictures/Scans/${name}`,
    };
  }

  // ---- derived values ----------------------------------------------------------------------

  has(id) { return isInt(id) && id >= 1 && id <= this.n && !this.gone[id - 1]; }
  wantTier(i) { return this.flag[i] === 1 && !this.damaged[i] ? 1 : 0; }
  folderPath(id) { return this.folders.get(id)?.path ?? ""; }
  wantPath(i) { const p = this.folderPath(this.folder[i]); return p ? `${p}/${this.names[i]}` : this.names[i]; }
  storedPath(i) {
    if (this.tier[i] === 2) return null;
    const moved = this.movedFrom.get(i + 1);
    const p = moved ?? this.wantPath(i);
    return this.trashDone[i] ? `.okphotos/trash/${p}` : p;
  }
  sidecarStale(i) { return this.sidecarRev[i] < this.metaRev[i]; }

  // The storage operation an asset waits for (API.md 4.1 `pending`), with the precedence store,
  // trash, promote, demote, move, sidecar_put. Returns null or {kind, state, op_id}.
  pending(i) {
    const op = this.liveOps.get(i + 1);
    if (op) return {kind: op.kind, state: op.state, op_id: op.id};
    return this.plannedKind(i);
  }
  plannedKind(i) {
    if (this.gone[i] || this.copyOf[i]) return null;
    if (this.tier[i] === 2) return {kind: "store", state: "planned", op_id: null};
    if (this.trashed[i] && !this.trashDone[i]) return {kind: "trash", state: "planned", op_id: null};
    if (this.trashed[i]) return null;
    const want = this.wantTier(i);
    if (want === 1 && this.tier[i] === 0) return {kind: "promote", state: "planned", op_id: null};
    if (want === 0 && this.tier[i] === 1) {
      return {kind: "demote", state: this.settings().auto_demote ? "planned" : "held", op_id: null};
    }
    if (this.movedFrom.has(i + 1) || this.trashDone[i]) return {kind: "move", state: "planned", op_id: null};
    if (this.sidecarStale(i)) return {kind: "sidecar_put", state: "planned", op_id: null};
    return null;
  }
  hasPending(i) { return this.liveOps.has(i + 1) || this.plannedKind(i) !== null; }

  developOf(i) {
    const k = this.kind[i];
    if (this.damaged[i]) return {ok: false, reason: "damaged"};
    if (k === 1) return {ok: false, reason: "jpeg"};
    if (k === 2) return {ok: false, reason: "video"};
    if (k === 3) return {ok: false, reason: this.names[i].endsWith(".TIF") ? "tiff" : "other"};
    if (this.unsupported[i]) return {ok: false, reason: "unsupported_raw"};
    return {ok: true, reason: null};
  }

  stackOf(i) {
    const s = this.stack[i];
    if (!s) return null;
    return {id: s, top: this.stackTop[i] === 1, count: this.stackMembers(i).length};
  }
  stackMembers(i) {
    const s = this.stack[i];
    if (!s) return [i + 1];
    const out = [];
    for (let id = s; id <= Math.min(this.n, s + 1); id++) if (this.stack[id - 1] === s && !this.gone[id - 1]) out.push(id);
    return out;
  }

  virtualCopiesOf(masterId, {includeTrashed = false} = {}) {
    const out = [];
    for (let i = 0; i < this.n; i++) {
      if (this.gone[i] || this.copyOf[i] !== masterId) continue;
      if (!includeTrashed && this.trashed[i]) continue;
      out.push(i + 1);
    }
    return out;
  }

  splitStemExt(name) {
    const dot = name.lastIndexOf(".");
    if (dot <= 0) return [name, ""];
    return [name.slice(0, dot), name.slice(dot)];
  }

  folderNameSet(folderId) {
    const set = new Set();
    for (let i = 0; i < this.n; i++) {
      if (!this.gone[i] && this.folder[i] === folderId) set.add(this.nameLower[i]);
    }
    return set;
  }

  createCopyRow(srcId, {virtual, now}) {
    const si = srcId - 1;
    const masterId = this.copyOf[si] || srcId;
    const mi = masterId - 1;
    const folderId = this.folder[mi];
    const [stem, ext] = this.splitStemExt(this.names[mi]);
    const usedNames = this.folderNameSet(folderId);
    let name = "";
    let copyName = "";
    if (virtual) {
      const usedCN = new Set();
      for (let i = 0; i < this.n; i++) {
        if (!this.gone[i] && this.copyOf[i] === masterId && this.copyName[i]) usedCN.add(this.copyName[i].toLowerCase());
      }
      for (let n = 1; ; n++) {
        const cn = `Copy ${n}`;
        const cand = `${stem} (${cn})${ext}`;
        if (!usedCN.has(cn.toLowerCase()) && !usedNames.has(cand.toLowerCase())) {
          copyName = cn;
          name = cand;
          break;
        }
      }
    } else {
      for (let n = 1; ; n++) {
        const cand = n === 1 ? `${stem} copy${ext}` : `${stem} copy ${n}${ext}`;
        if (!usedNames.has(cand.toLowerCase())) {
          name = cand;
          break;
        }
      }
    }
    const srcEdit = this.edits.get(srcId);
    const hasEdit = !!(srcEdit ? srcEdit.params : this.edited[si]);
    const editRev = hasEdit ? 1 : 0;
    const hasKW = (this.assetKeywords.get(srcId)?.size || 0) > 0;
    const metaRev = virtual ? 0 : (this.rating[si] || this.flag[si] || this.label[si] || hasEdit || hasKW ? 1 : 0);
    const row = {};
    for (const col of Object.keys(COLUMNS)) row[col] = this[col][mi];
    row.rating = this.rating[si];
    row.flag = this.flag[si];
    row.label = this.label[si];
    row.imported = now;
    row.stack = 0;
    row.stackTop = 0;
    row.trashed = 0;
    row.trashDone = 0;
    row.gone = 0;
    row.edited = hasEdit ? 1 : 0;
    row.editRev = editRev;
    row.metaRev = metaRev;
    row.sidecarRev = virtual ? 0 : 0;
    row.copyOf = virtual ? masterId : 0;
    row.tier = virtual ? this.tier[mi] : this.tier[mi] === 2 ? 2 : 0;
    row.local = virtual ? this.local[mi] : 1;
    row.verified = virtual ? 0 : now;
    row.model = this.models[this.cam[mi]];
    row.make = this.makes[this.cam[mi]] || "";
    row.lensName = this.lenses[this.lens[mi]];
    row.name = name;
    row.copyName = copyName;
    row.source = null;
    const newId = this.addRow(row);
    if (hasEdit) {
      const clonedParams = srcEdit?.params ? JSON.parse(JSON.stringify(srcEdit.params)) : null;
      if (clonedParams) {
        this.edits.set(newId, {
          params: clonedParams,
          updated_at: now,
          history: [{rev: editRev, at: ts(now), label: virtual ? "Virtual copy" : "Duplicate", params: JSON.parse(JSON.stringify(clonedParams))}],
        });
      }
    }
    const kws = this.assetKeywords.get(srcId);
    if (kws?.size) this.assetKeywords.set(newId, new Set(kws));
    this.touched();
    return newId;
  }

  summary(id) {
    const i = id - 1;
    const cap = this.captured[i];
    const masterId = this.copyOf[i];
    const tierIdx = masterId ? this.tier[masterId - 1] : this.tier[i];
    const out = {
      id, sha: shaOf(id), kind: KINDS[this.kind[i]], name: this.names[i], folder_id: this.folder[i], size: this.size[i],
      captured_at: Number.isNaN(cap) ? null : wallClock(cap), imported_at: ts(this.imported[i]),
      model: this.models[this.cam[i]], lens: this.lenses[this.lens[i]],
      iso: this.iso[i], shutter: this.shutter[i], aperture: this.aperture[i], focal: this.focal[i],
      width: this.width[i], height: this.height[i], orientation: this.orient[i],
      rating: this.rating[i], flag: FLAGS[this.flag[i]], label: LABELS[this.label[i]],
      damaged: this.damaged[i] ? "truncated" : null,
      tier: TIERS[tierIdx], want_tier: TIERS[this.wantTier(i)], local: LOCALS[this.local[i]],
      pending: this.pending(i), edited: this.edited[i] === 1, edit_rev: this.editRev[i], meta_rev: this.metaRev[i],
      stack: this.stackOf(i), embedded: this.embedded[i] ? {width: this.width[i], height: this.height[i]} : null,
      develop: this.developOf(i), trashed_at: this.trashed[i] ? ts(this.trashed[i]) : null,
    };
    if (masterId) {
      out.copy_of = masterId;
      out.copy_name = this.copyName[i];
    } else {
      const vc = this.virtualCopiesOf(id).length;
      if (vc > 0) out.virtual_copy_count = vc;
    }
    return out;
  }

  detail(id) {
    const i = id - 1;
    const cam = CAMERAS.find((c) => c.model === this.models[this.cam[i]]);
    const kw = [...(this.assetKeywords.get(id) || [])].map((k) => this.keywords.get(k)).filter(Boolean)
      .sort((a, b) => a.name.localeCompare(b.name)).map(({id: kid, name}) => ({id: kid, name}));
    const cols = [...this.collections.values()].filter((c) => c.members.has(id)).map((c) => ({id: c.id, name: c.name}));
    const masterId = this.copyOf[i];
    const out = {
      ...this.summary(id),
      folder: this.folderPath(this.folder[i]), make: this.makes[this.cam[i]] || "",
      captured_offset: Number.isNaN(this.captured[i]) ? null : cam?.offset ?? null,
      stored_path: masterId ? this.storedPath(masterId - 1) : this.storedPath(i), want_path: this.wantPath(i),
      stored_verified_at: this.verified[i] ? ts(this.verified[i]) : null,
      sidecar_rev_stored: this.tier[i] === 2 ? null : this.sidecarRev[i],
      source_path: this.sourcePath[i], import_id: this.importNo[i] ? this.importIds[this.importNo[i] - 1] ?? null : null,
      keywords: kw, collections: cols, stack_members: this.stackMembers(i),
    };
    if (masterId) {
      out.copy_master_name = this.names[masterId - 1];
    } else {
      const vcs = this.virtualCopiesOf(id);
      if (vcs.length) out.virtual_copies = vcs;
    }
    return out;
  }

  // Asset rows that count: not removed by Empty trash or forget.
  *live() { for (let i = 0; i < this.n; i++) if (!this.gone[i]) yield i; }

  folderCounts() {
    const direct = new Map();
    for (let i = 0; i < this.n; i++) {
      if (this.gone[i] || this.trashed[i]) continue;
      direct.set(this.folder[i], (direct.get(this.folder[i]) || 0) + 1);
    }
    const rec = new Map();
    for (const f of this.folders.values()) {
      let id = f.id;
      const c = direct.get(f.id) || 0;
      while (id) { rec.set(id, (rec.get(id) || 0) + c); id = this.folders.get(id)?.parent_id; }
    }
    let total = 0;
    for (const c of direct.values()) total += c;
    return {direct, rec, total};
  }

  // ---- marks (API.md 4.5) ------------------------------------------------------------------

  setMarks(body) {
    const allowed = ["ids", "items", "rating", "rating_delta", "flag", "label", "with_stack"];
    for (const k of Object.keys(body)) if (!allowed.includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if ((body.ids === undefined) === (body.items === undefined)) throw badRequest("ids", "exactly one of ids and items is required");
    const checkWrite = (w, prefix) => {
      if (w.rating !== undefined && (!isInt(w.rating) || w.rating < 0 || w.rating > 5)) throw badRequest(prefix + "rating", "rating must be an integer 0 to 5");
      if (w.rating_delta !== undefined && w.rating_delta !== 1 && w.rating_delta !== -1) throw badRequest(prefix + "rating_delta", "rating_delta must be 1 or -1");
      if (w.rating !== undefined && w.rating_delta !== undefined) throw badRequest(prefix + "rating_delta", "rating and rating_delta cannot be combined");
      if (w.flag !== undefined && !FLAGS.includes(w.flag)) throw badRequest(prefix + "flag", "flag must be pick, none or reject");
      if (w.label !== undefined && !LABELS.includes(w.label)) throw badRequest(prefix + "label", "label must be none, red, yellow, green, blue or purple");
      if (w.rating === undefined && w.rating_delta === undefined && w.flag === undefined && w.label === undefined) {
        throw badRequest(prefix ? prefix.slice(0, -1) : "rating", "at least one of rating, rating_delta, flag, label is required");
      }
    };
    const writes = []; // [{id, w}]
    if (body.ids !== undefined) {
      const ids = body.ids;
      if (!Array.isArray(ids) || ids.length < 1 || ids.length > 50000 || !ids.every((x) => isInt(x) && x > 0)) {
        throw badRequest("ids", "ids must be an array of 1 to 50,000 asset ids");
      }
      if (new Set(ids).size !== ids.length) throw badRequest("ids", "ids contains a duplicate id");
      checkWrite(body, "");
      if (body.with_stack !== undefined && typeof body.with_stack !== "boolean") throw badRequest("with_stack", "with_stack must be true or false");
      const unknown = ids.filter((id) => !this.has(id));
      if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
      const w = {rating: body.rating, rating_delta: body.rating_delta, flag: body.flag, label: body.label};
      const seen = new Set();
      const withStack = body.with_stack !== false;
      for (const id of ids) {
        if (seen.has(id)) continue;
        seen.add(id);
        writes.push({id, w});
        if (withStack) {
          for (const m of this.stackMembers(id - 1)) {
            if (!seen.has(m)) { seen.add(m); writes.push({id: m, w}); }
          }
        }
      }
    } else {
      if (body.with_stack !== undefined) throw badRequest("with_stack", "with_stack is not accepted with items");
      for (const k of ["rating", "rating_delta", "flag", "label"]) {
        if (body[k] !== undefined) throw badRequest(k, `${k} goes inside each item in the items form`);
      }
      const items = body.items;
      if (!Array.isArray(items) || items.length < 1 || items.length > 50000) throw badRequest("items", "items must be an array of 1 to 50,000 objects");
      const seen = new Set();
      items.forEach((it, n) => {
        if (!it || typeof it !== "object" || Array.isArray(it)) throw badRequest(`items`, "each item must be an object");
        for (const k of Object.keys(it)) {
          if (k === "rating_delta") throw badRequest(`items.rating_delta`, "rating_delta is not allowed in items");
          if (!["id", "rating", "flag", "label"].includes(k)) throw badRequest(`items.${k}`, `unknown field "${k}"`);
        }
        if (!isInt(it.id) || it.id < 1) throw badRequest("items.id", "each item needs an integer id");
        if (seen.has(it.id)) throw badRequest("items", "items contains a duplicate id");
        seen.add(it.id);
        checkWrite(it, "items.");
        void n;
      });
      const unknown = items.map((it) => it.id).filter((id) => !this.has(id));
      if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
      for (const it of items) writes.push({id: it.id, w: it});
    }

    let changed = 0;
    const assets = [];
    const folderIds = new Set();
    for (const {id, w} of writes) {
      const i = id - 1;
      const prev = {rating: this.rating[i], flag: FLAGS[this.flag[i]], label: LABELS[this.label[i]]};
      let rating = prev.rating;
      if (w.rating !== undefined) rating = w.rating;
      else if (w.rating_delta !== undefined) rating = Math.min(5, Math.max(0, prev.rating + w.rating_delta));
      let flag = prev.flag;
      if (w.flag !== undefined) flag = w.flag;
      else if ((w.rating !== undefined || w.rating_delta !== undefined) && rating >= 1 && rating >= prev.rating) flag = "pick"; // R1; R2 otherwise
      const label = w.label !== undefined ? w.label : prev.label;
      const differs = rating !== prev.rating || flag !== prev.flag || label !== prev.label;
      if (differs) {
        this.rating[i] = rating;
        this.flag[i] = FLAGS.indexOf(flag);
        this.label[i] = LABELS.indexOf(label);
        this.metaRev[i]++;
        changed++;
        folderIds.add(this.folder[i]);
      }
      assets.push({
        id, rating, flag, label, damaged: this.damaged[i] ? "truncated" : null, meta_rev: this.metaRev[i],
        tier: TIERS[this.tier[i]], want_tier: TIERS[this.wantTier(i)], pending: this.pending(i), prev,
      });
    }
    if (changed) { this.version++; this.sortCache.delete("rating"); }
    return {changed, assets, folderIds: [...folderIds]};
  }

  touched() { this.version++; this.sortCache.clear(); }
}

function weightedCamera(r) {
  const total = CAMERAS.reduce((s, c) => s + c.weight, 0);
  let x = r() * total;
  for (let i = 0; i < CAMERAS.length; i++) { x -= CAMERAS[i].weight; if (x < 0) return i; }
  return 0;
}
export {CAMERAS};
