// mock/catalog.js - Library endpoints of the mock (API.md section 4): folders, asset lists, ids,
// batch, detail, facets, marks, trash, move, saved filters, keywords and collections.
import {fail, badRequest, ts, isInt, reqIds} from "./util.js";
import {parseFilter, parseFilterString, canonical, select, makeCursor, readCursor, facets, FACETS} from "./filter.js";
import {validFolderName} from "./importfs.js";

export class Catalog {
  constructor(m) {
    this.m = m;
    this.filters = new Map();
    this.filterSeq = 0;
  }
  get lib() { return this.m.lib; }

  seedFilters() {
    const at = ts(Date.UTC(2026, 8, 14, 18));
    for (const [name, query] of [["Keepers", "rating=ge:3"], ["Picked, never starred", "flag=pick&rating=eq:0"],
      ["Starred, then unpicked", "rating=ge:1&flag=none"], ["Waiting for promotion", "tier=working&flag=pick"]]) {
      const id = ++this.filterSeq;
      this.filters.set(id, {id, name, query: canonical(parseFilterString(query, this.lib)), created_at: at, updated_at: at});
    }
  }

  // ---- folders (4.2) -----------------------------------------------------------------------

  folderObj(f, counts = this.lib.folderCounts()) {
    return {id: f.id, parent_id: f.parent_id, name: f.name, path: f.path, count: counts.direct.get(f.id) || 0, count_recursive: counts.rec.get(f.id) || 0};
  }
  folders() {
    const counts = this.lib.folderCounts();
    return {folders: this.lib.sortedFolders().map((f) => this.folderObj(f, counts)), total: counts.total};
  }

  folderOr404(id) {
    const f = isInt(id) ? this.lib.folders.get(id) : null;
    if (!f) throw fail(404, "folder_not_found", `no folder ${id}`);
    return f;
  }
  checkName(name) {
    if (!validFolderName(name)) throw badRequest("name", "a folder name is 1 to 255 bytes, without /, control characters, a leading dot or leading/trailing spaces");
  }
  checkSibling(parentId, name, selfId) {
    for (const f of this.lib.folders.values()) {
      if (f.parent_id === parentId && f.id !== selfId && f.name.toLowerCase() === name.toLowerCase()) {
        throw fail(409, "folder_exists", `a folder named ${f.name} exists there`);
      }
    }
  }
  // Rows directly in any folder of a subtree (trashed included).
  rowsIn(ids) {
    const out = [];
    for (const i of this.lib.live()) if (ids.has(this.lib.folder[i])) out.push(i);
    return out;
  }
  // Re-derives the paths of a subtree after a rename or move; records pending moves.
  relocate(folder, mutate) {
    const lib = this.lib;
    const sub = lib.descendants(folder.id);
    const rows = this.rowsIn(sub);
    for (const i of rows) {
      if (lib.tier[i] === 2 || lib.movedFrom.has(i + 1)) continue;
      lib.movedFrom.set(i + 1, lib.trashDone[i] ? lib.storedPath(i).replace(/^\.okphotos\/trash\//, "") : lib.wantPath(i));
    }
    mutate();
    const ordered = [...sub].map((id) => lib.folders.get(id)).sort((a, b) => a.path.split("/").length - b.path.split("/").length);
    for (const f of ordered) {
      const parent = f.parent_id ? lib.folders.get(f.parent_id) : null;
      f.path = parent ? `${parent.path}/${f.name}` : f.name;
    }
    for (const i of rows) if (lib.movedFrom.get(i + 1) === lib.wantPath(i)) lib.movedFrom.delete(i + 1);
    lib.touched();
    const ids = rows.map((i) => i + 1);
    this.m.bus.emit("assets", {reason: "move", ids: ids.length <= 500 ? ids : null, folder_ids: [...sub]});
    this.m.storage.planChanged();
    return rows.length;
  }

  postFolder(body) {
    const lib = this.lib;
    const op = body.op;
    const keys = {create: ["op", "parent_id", "name"], rename: ["op", "id", "name"], move: ["op", "id", "parent_id"], delete: ["op", "id"]}[op];
    if (!keys) throw badRequest("op", "op must be create, rename, move or delete");
    for (const k of Object.keys(body)) if (!keys.includes(k)) throw badRequest(k, `unknown field "${k}" for op ${op}`);
    for (const k of keys) if (body[k] === undefined) throw badRequest(k, `${k} is required`);
    let folder;
    let affected = 0;
    if (op === "create") {
      if (body.parent_id !== null) this.folderOr404(body.parent_id);
      this.checkName(body.name);
      this.checkSibling(body.parent_id, body.name, null);
      folder = lib.addFolder(body.parent_id, body.name);
    } else if (op === "rename") {
      folder = this.folderOr404(body.id);
      this.checkName(body.name);
      this.checkSibling(folder.parent_id, body.name, folder.id);
      if (folder.name !== body.name) affected = this.relocate(folder, () => { folder.name = body.name; });
    } else if (op === "move") {
      folder = this.folderOr404(body.id);
      if (body.parent_id !== null) {
        this.folderOr404(body.parent_id);
        if (lib.descendants(folder.id).has(body.parent_id)) throw badRequest("parent_id", "a folder cannot move into itself or a descendant");
      }
      this.checkSibling(body.parent_id, folder.name, folder.id);
      if (folder.parent_id !== body.parent_id) affected = this.relocate(folder, () => { folder.parent_id = body.parent_id; });
    } else {
      folder = this.folderOr404(body.id);
      if (lib.children(folder.id).length || this.rowsIn(new Set([folder.id])).length) {
        throw fail(409, "folder_not_empty", "only an empty folder without subfolders can be deleted");
      }
      const last = this.folderObj(folder);
      lib.folders.delete(folder.id);
      this.m.bus.emit("folders", {reason: "delete"});
      return {folder: last, affected_assets: 0};
    }
    this.m.bus.emit("folders", {reason: op});
    return {folder: this.folderObj(folder), affected_assets: affected};
  }

  // ---- lists (4.3) -------------------------------------------------------------------------

  assets(query) {
    const {f, rest} = parseFilter(query, this.lib, ["after", "limit"]);
    const limit = rest.limit === undefined ? 200 : Number(rest.limit);
    if (rest.limit !== undefined && (!/^\d+$/.test(rest.limit) || limit < 1 || limit > 1000)) throw badRequest("limit", "limit must be between 1 and 1000");
    const q = canonical(f);
    const after = rest.after !== undefined ? readCursor(rest.after, "assets", q) : null;
    const r = select(this.lib, f, {limit: limit + 1, after});
    const more = r.ids.length > limit;
    const ids = r.ids.slice(0, limit);
    return {
      items: ids.map((id) => this.lib.summary(id)),
      next: more ? makeCursor(this.lib, "assets", q, f, ids.at(-1)) : null,
      matched: after ? null : r.matched,
      total: after ? null : r.total,
      query: q,
    };
  }

  ids(query) {
    const {f} = parseFilter(query, this.lib);
    const r = select(this.lib, f, {limit: 1000000});
    const out = {ids: r.ids, matched: r.matched, total: r.total, query: canonical(f)};
    if (r.matched > 1000000) out.truncated = true;
    return out;
  }

  batch(body) {
    for (const k of Object.keys(body)) if (k !== "ids") throw badRequest(k, `unknown field "${k}"`);
    const ids = body.ids;
    if (!Array.isArray(ids) || ids.length < 1 || ids.length > 1000 || !ids.every((x) => isInt(x))) {
      throw badRequest("ids", "ids must be an array of 1 to 1000 asset ids");
    }
    return {items: ids.filter((id) => this.lib.has(id)).map((id) => this.lib.summary(id))};
  }

  asset(idStr) {
    const id = /^\d+$/.test(idStr) ? Number(idStr) : 0;
    if (!this.lib.has(id)) throw fail(404, "asset_not_found", `no asset ${idStr}`);
    return {asset: this.lib.detail(id)};
  }

  facets(query) {
    const {f, rest} = parseFilter(query, this.lib, ["fields"]);
    let fields = FACETS;
    if (rest.fields !== undefined) {
      fields = rest.fields.split(",");
      for (const name of fields) if (!FACETS.includes(name)) throw badRequest("fields", `fields takes ${FACETS.join(", ")}`);
    }
    return facets(this.lib, f, fields);
  }

  // ---- marks, trash, move (4.5, 4.6) -------------------------------------------------------

  marks(body) {
    const r = this.lib.setMarks(body);
    if (r.changed) {
      const ids = r.assets.filter((a) => a.prev.rating !== a.rating || a.prev.flag !== a.flag || a.prev.label !== a.label).map((a) => a.id);
      this.m.bus.emit("assets", {reason: "marks", ids: ids.length <= 500 ? ids : null, folder_ids: r.folderIds});
      this.m.storage.planChanged();
    }
    return {changed: r.changed, assets: r.assets};
  }

  expand(ids, withStack) {
    const out = [];
    const seen = new Set();
    for (const id of ids) {
      const members = withStack ? this.lib.stackMembers(id - 1) : [id];
      for (const m of [id, ...members]) if (!seen.has(m)) { seen.add(m); out.push(m); }
    }
    return out;
  }

  trash(body) {
    for (const k of Object.keys(body)) if (!["ids", "trashed", "with_stack", "with_copies"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const ids = reqIds(body, "ids", 50000);
    if (typeof body.trashed !== "boolean") throw badRequest("trashed", "trashed must be true or false");
    if (body.with_stack !== undefined && typeof body.with_stack !== "boolean") throw badRequest("with_stack", "with_stack must be true or false");
    if (body.with_copies !== undefined && typeof body.with_copies !== "boolean") throw badRequest("with_copies", "with_copies must be true or false");
    const unknown = ids.filter((id) => !this.lib.has(id));
    if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    const lib = this.lib;
    const all = this.expand(ids, body.with_stack !== false);
    const inAll = new Set(all);
    const masters = all.filter((id) => !lib.copyOf[id - 1]);
    const masterSet = new Set(masters);
    const withCopies = body.with_copies === true;
    const folders = new Set(all.map((x) => lib.folder[x - 1]));
    const now = this.m.now();

    if (body.trashed) {
      const surviving = [];
      for (const mid of masters) {
        for (const vcid of lib.virtualCopiesOf(mid)) {
          if (!inAll.has(vcid)) surviving.push(vcid);
        }
      }
      if (surviving.length && !withCopies) {
        throw fail(409, "has_virtual_copies", "one or more photos have virtual copies sharing the same file", {ids: surviving});
      }
      const out = [];
      const eventIds = [];
      for (const id of all) {
        const i = id - 1;
        const m = lib.copyOf[i];
        if (m && !masterSet.has(m)) {
          lib.gone[i] = 1;
          for (const c of lib.collections.values()) c.members.delete(id);
          lib.assetKeywords.delete(id);
          lib.edits.delete(id);
          eventIds.push(id);
          out.push({id, trashed_at: null, meta_rev: 0, pending: null, deleted: true});
          continue;
        }
        if (!lib.trashed[i]) lib.trashed[i] = now;
        eventIds.push(id);
        out.push({id, trashed_at: ts(lib.trashed[i]), meta_rev: lib.metaRev[i], pending: lib.pending(i)});
      }
      for (const vcid of surviving) {
        const vi = vcid - 1;
        if (!lib.trashed[vi]) lib.trashed[vi] = now;
        eventIds.push(vcid);
        folders.add(lib.folder[vi]);
        out.push({id: vcid, trashed_at: ts(lib.trashed[vi]), meta_rev: lib.metaRev[vi], pending: lib.pending(vi)});
      }
      lib.touched();
      this.m.bus.emit("assets", {reason: "trash", ids: eventIds.length <= 500 ? eventIds : null, folder_ids: [...folders]});
      this.m.bus.emit("folders", {reason: "counts"});
      this.m.storage.planChanged();
      return {assets: out};
    }

    // Restore: block restoring a virtual copy whose master stays trashed.
    for (const id of all) {
      const m = lib.copyOf[id - 1];
      if (m && !masterSet.has(m) && lib.trashed[m - 1]) {
        throw fail(409, "conflict", "restore the original photo before restoring its virtual copy", {ids: [id]});
      }
    }
    const restoreList = [...all];
    for (const mid of masters) {
      for (const vcid of lib.virtualCopiesOf(mid, {includeTrashed: true})) {
        if (!inAll.has(vcid) && lib.trashed[vcid - 1]) restoreList.push(vcid);
      }
    }
    for (const id of restoreList) lib.trashed[id - 1] = 0;
    lib.touched();
    this.m.bus.emit("assets", {reason: "trash", ids: restoreList.length <= 500 ? restoreList : null, folder_ids: [...folders]});
    this.m.bus.emit("folders", {reason: "counts"});
    this.m.storage.planChanged();
    return {assets: restoreList.map((id) => ({id, trashed_at: null, meta_rev: lib.metaRev[id - 1], pending: lib.pending(id - 1)}))};
  }

  virtualCopy(body) {
    for (const k of Object.keys(body)) if (k !== "ids") throw badRequest(k, `unknown field "${k}"`);
    const ids = reqIds(body, "ids", 100);
    const unknown = ids.filter((id) => !this.lib.has(id));
    if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    const lib = this.lib;
    for (const id of ids) {
      if (lib.trashed[id - 1]) throw fail(409, "trashed", "cannot create a virtual copy of a trashed photo", {ids: [id]});
    }
    const now = this.m.now();
    const created = ids.map((id) => lib.createCopyRow(id, {virtual: true, now}));
    const folders = [...new Set(created.map((id) => lib.folder[id - 1]))];
    const eventIds = [...created, ...ids];
    this.m.bus.emit("assets", {reason: "copy", ids: eventIds.length <= 500 ? eventIds : null, folder_ids: folders});
    this.m.bus.emit("folders", {reason: "counts"});
    return {assets: created.map((id) => lib.summary(id))};
  }

  duplicate(body) {
    for (const k of Object.keys(body)) if (k !== "ids") throw badRequest(k, `unknown field "${k}"`);
    const ids = reqIds(body, "ids", 100);
    const unknown = ids.filter((id) => !this.lib.has(id));
    if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    const lib = this.lib;
    for (const id of ids) {
      const i = id - 1;
      if (lib.trashed[i]) throw fail(409, "trashed", "cannot duplicate a trashed photo", {ids: [id]});
      const mi = (lib.copyOf[i] || id) - 1;
      const role = lib.tier[mi] === 1 ? "picked" : "working";
      if (lib.local[mi] === 0 && lib.tier[mi] !== 2 && !this.m.storage.online(role)) {
        throw fail(503, "root_offline", `cannot duplicate ${lib.names[i]}: the ${role} root is offline`, {root: role});
      }
    }
    const now = this.m.now();
    const created = ids.map((id) => lib.createCopyRow(id, {virtual: false, now}));
    const folders = [...new Set(created.map((id) => lib.folder[id - 1]))];
    this.m.bus.emit("assets", {reason: "duplicate", ids: created.length <= 500 ? created : null, folder_ids: folders});
    this.m.bus.emit("folders", {reason: "counts"});
    this.m.storage.planChanged();
    return {assets: created.map((id) => lib.summary(id))};
  }

  move(body) {
    for (const k of Object.keys(body)) if (!["ids", "folder_id", "with_stack"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const ids = reqIds(body, "ids", 50000);
    if (!isInt(body.folder_id)) throw badRequest("folder_id", "folder_id is required");
    const target = this.folderOr404(body.folder_id);
    if (body.with_stack !== undefined && typeof body.with_stack !== "boolean") throw badRequest("with_stack", "with_stack must be true or false");
    const unknown = ids.filter((id) => !this.lib.has(id));
    if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    const lib = this.lib;
    const all = this.expand(ids, body.with_stack !== false);
    const masters = all.filter((id) => !lib.copyOf[id - 1]);
    const masterSet = new Set(masters);
    const vcOnly = all.filter((id) => lib.copyOf[id - 1] && !masterSet.has(lib.copyOf[id - 1]));
    if (vcOnly.length) throw fail(409, "virtual_copy", "virtual copies stay in their original photo's folder", {ids: vcOnly});
    const followVCs = [];
    for (const mid of masters) {
      for (const vcid of lib.virtualCopiesOf(mid, {includeTrashed: true})) followVCs.push(vcid);
    }
    const moving = new Set([...masters, ...followVCs]);
    const names = new Map();
    for (const i of lib.live()) if (lib.folder[i] === target.id && !moving.has(i + 1)) names.set(lib.nameLower[i], i + 1);
    const clash = [];
    for (const id of masters) {
      const n = lib.nameLower[id - 1];
      if (names.has(n) && names.get(n) !== id) clash.push(id);
      else names.set(n, id);
    }
    if (clash.length) throw fail(409, "conflict", "a file of the same name is already in the target folder", {ids: clash});
    const from = new Set();
    for (const id of masters) {
      const i = id - 1;
      if (lib.folder[i] === target.id) continue;
      from.add(lib.folder[i]);
      if (lib.tier[i] !== 2 && !lib.movedFrom.has(id)) {
        lib.movedFrom.set(id, lib.trashDone[i] ? lib.storedPath(i).replace(/^\.okphotos\/trash\//, "") : lib.wantPath(i));
      }
      lib.folder[i] = target.id;
      if (lib.movedFrom.get(id) === lib.wantPath(i)) lib.movedFrom.delete(id);
    }
    for (const id of followVCs) {
      const i = id - 1;
      if (lib.folder[i] !== target.id) from.add(lib.folder[i]);
      lib.folder[i] = target.id;
      let nm = lib.names[i];
      if (names.has(nm.toLowerCase()) && names.get(nm.toLowerCase()) !== id) {
        const [stem, ext] = lib.splitStemExt(lib.names[lib.copyOf[i] - 1]);
        for (let n = 1; ; n++) {
          const cn = `Copy ${n}`;
          const cand = `${stem} (${cn})${ext}`;
          if (!names.has(cand.toLowerCase())) {
            nm = cand;
            lib.names[i] = cand;
            lib.nameLower[i] = cand.toLowerCase();
            lib.copyName[i] = cn;
            break;
          }
        }
      }
      names.set(nm.toLowerCase(), id);
    }
    const movedAll = [...masters, ...followVCs];
    lib.touched();
    this.m.bus.emit("assets", {reason: "move", ids: movedAll.length <= 500 ? movedAll : null, folder_ids: [...from, target.id]});
    this.m.bus.emit("folders", {reason: "counts"});
    this.m.storage.planChanged();
    return {assets: movedAll.map((id) => ({id, folder_id: lib.folder[id - 1], name: lib.names[id - 1], want_path: lib.wantPath(id - 1), pending: lib.pending(id - 1)}))};
  }

  // ---- saved filters (4.7) -----------------------------------------------------------------

  listFilters() {
    return {filters: [...this.filters.values()].sort((a, b) => a.name.toLowerCase().localeCompare(b.name.toLowerCase())).map((f) => ({...f}))};
  }
  saveFilter(body) {
    for (const k of Object.keys(body)) if (!["id", "name", "query"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (body.id !== undefined && (!isInt(body.id) || !this.filters.has(body.id))) throw fail(404, "filter_not_found", `no filter ${body.id}`);
    if (typeof body.name !== "string" || [...body.name].length < 1 || [...body.name].length > 100) throw badRequest("name", "name is 1 to 100 characters");
    if (typeof body.query !== "string") throw badRequest("query", "query is a filter query string");
    const query = canonical(parseFilterString(body.query, this.lib));
    for (const f of this.filters.values()) {
      if (f.id !== body.id && f.name.toLowerCase() === body.name.toLowerCase()) throw fail(409, "conflict", "a saved filter with this name exists");
    }
    const now = ts(this.m.now());
    const id = body.id ?? ++this.filterSeq;
    const prev = this.filters.get(id);
    const filter = {id, name: body.name, query, created_at: prev?.created_at ?? now, updated_at: now};
    this.filters.set(id, filter);
    return {filter: {...filter}};
  }
  deleteFilter(idStr) {
    const id = Number(idStr);
    if (!this.filters.has(id)) throw fail(404, "filter_not_found", `no filter ${idStr}`);
    this.filters.delete(id);
    return {deleted: id};
  }

  // ---- keywords and collections (4.8) ------------------------------------------------------

  keywordCounts() {
    const counts = new Map();
    for (const [id, set] of this.lib.assetKeywords) {
      if (!this.lib.has(id)) continue;
      for (const k of set) counts.set(k, (counts.get(k) || 0) + 1);
    }
    return counts;
  }
  keywords() {
    const counts = this.keywordCounts();
    return {keywords: [...this.lib.keywords.values()].sort((a, b) => a.name.localeCompare(b.name))
      .map((k) => ({id: k.id, name: k.name, count: counts.get(k.id) || 0}))};
  }
  assignKeywords(body) {
    for (const k of Object.keys(body)) if (!["ids", "add", "remove"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const lib = this.lib;
    const ids = reqIds(body, "ids", 50000);
    const add = body.add ?? [];
    const remove = body.remove ?? [];
    if (!Array.isArray(add) || !add.every((n) => typeof n === "string" && [...n.trim()].length >= 1 && [...n].length <= 100)) {
      throw badRequest("add", "add is a list of keyword names (1 to 100 characters)");
    }
    if (!Array.isArray(remove) || !remove.every((x) => isInt(x))) throw badRequest("remove", "remove is a list of keyword ids");
    if (!add.length && !remove.length) throw badRequest("add", "add or remove is required");
    const unknownKw = remove.filter((id) => !lib.keywords.has(id));
    if (unknownKw.length) throw fail(404, "keyword_not_found", `no keyword ${unknownKw[0]}`);
    const unknown = ids.filter((id) => !lib.has(id));
    if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    const touched = [];
    const addIds = add.map((name) => {
      const n = name.trim();
      let kw = [...lib.keywords.values()].find((k) => k.name.toLowerCase() === n.toLowerCase());
      if (!kw) { kw = {id: ++lib.keywordSeq, name: n}; lib.keywords.set(kw.id, kw); }
      touched.push(kw);
      return kw.id;
    });
    for (const id of remove) touched.push(lib.keywords.get(id));
    const assets = [];
    for (const id of ids) {
      const set = lib.assetKeywords.get(id) || new Set();
      const before = set.size + [...set].join();
      for (const k of addIds) set.add(k);
      for (const k of remove) set.delete(k);
      if (set.size) lib.assetKeywords.set(id, set); else lib.assetKeywords.delete(id);
      if (before !== set.size + [...set].join()) lib.metaRev[id - 1]++;
      assets.push({id, meta_rev: lib.metaRev[id - 1]});
    }
    const counts = this.keywordCounts();
    const out = [];
    for (const kw of touched) {
      if (out.some((o) => o.id === kw.id)) continue;
      const c = counts.get(kw.id) || 0;
      out.push({id: kw.id, name: kw.name, count: c});
      if (!c) lib.keywords.delete(kw.id);
    }
    lib.version++;
    this.m.bus.emit("assets", {reason: "keywords", ids: ids.length <= 500 ? ids : null, folder_ids: [...new Set(ids.map((x) => lib.folder[x - 1]))]});
    this.m.storage.planChanged();
    return {keywords: out, assets};
  }

  collectionObj(c) {
    let count = 0;
    for (const id of c.members) if (this.lib.has(id)) count++;
    return {id: c.id, name: c.name, count, created_at: c.created_at};
  }
  collections() {
    return {collections: [...this.lib.collections.values()].sort((a, b) => a.name.localeCompare(b.name)).map((c) => this.collectionObj(c))};
  }
  collectionOr404(idStr) {
    const c = this.lib.collections.get(Number(idStr));
    if (!c) throw fail(404, "collection_not_found", `no collection ${idStr}`);
    return c;
  }
  saveCollection(body) {
    for (const k of Object.keys(body)) if (!["id", "name"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const lib = this.lib;
    if (body.id !== undefined && !lib.collections.has(body.id)) throw fail(404, "collection_not_found", `no collection ${body.id}`);
    if (typeof body.name !== "string" || [...body.name.trim()].length < 1 || [...body.name].length > 100) throw badRequest("name", "name is 1 to 100 characters");
    for (const c of lib.collections.values()) {
      if (c.id !== body.id && c.name.toLowerCase() === body.name.toLowerCase()) throw fail(409, "conflict", "a collection with this name exists");
    }
    let c = body.id ? lib.collections.get(body.id) : null;
    if (c) c.name = body.name;
    else { c = {id: ++lib.collectionSeq, name: body.name, created_at: ts(this.m.now()), members: new Set()}; lib.collections.set(c.id, c); }
    return {collection: this.collectionObj(c)};
  }
  collectionAssets(idStr, body) {
    const c = this.collectionOr404(idStr);
    for (const k of Object.keys(body)) if (!["add", "remove"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const add = body.add ?? [];
    const remove = body.remove ?? [];
    for (const [name, list] of [["add", add], ["remove", remove]]) {
      if (!Array.isArray(list) || !list.every((x) => isInt(x))) throw badRequest(name, `${name} is a list of asset ids`);
    }
    if (add.length + remove.length < 1 || add.length + remove.length > 50000) throw badRequest("add", "add and remove take 1 to 50,000 ids in total");
    const unknown = [...add, ...remove].filter((id) => !this.lib.has(id));
    if (unknown.length) throw fail(404, "asset_not_found", "unknown asset ids", {ids: unknown});
    let added = 0;
    let removed = 0;
    for (const id of add) if (!c.members.has(id)) { c.members.add(id); added++; }
    for (const id of remove) if (c.members.delete(id)) removed++;
    this.lib.version++;
    const ids = [...add, ...remove];
    this.m.bus.emit("assets", {reason: "collections", ids: ids.length <= 500 ? ids : null, folder_ids: [...new Set(ids.map((x) => this.lib.folder[x - 1]))]});
    return {collection: this.collectionObj(c), added, removed};
  }
  deleteCollection(idStr) {
    const c = this.collectionOr404(idStr);
    this.lib.collections.delete(c.id);
    return {deleted: c.id};
  }
}
