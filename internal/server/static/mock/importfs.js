// mock/importfs.js - the mock's synthetic filesystem (GET /api/fs/list), import sources, scans,
// imports and add-in-place (API.md section 7). Nothing here touches a real disk: the tree is built
// in memory from a seeded PRNG, and directories inside the configured tier roots are listed from
// the catalog.
import {prng, fail, badRequest, ts, isCleanAbs, isInside, encodeCursor, decodeCursor} from "./util.js";
import {KINDS, TIERS} from "./library.js";

const KIND_OF_EXT = {DNG: 0, ARW: 0, JPG: 1, JPEG: 1, MP4: 2, MOV: 2, TIF: 3, TIFF: 3, HEIC: 3};

export class MockFS {
  constructor(m, seed) {
    this.m = m;
    this.nodes = new Map(); // path -> {dir, size, mtime, readable, writable, tag, children:Set}
    this.r = prng(seed * 31 + 7);
    this.build();
  }

  mkdir(path, {readable = true, writable = true} = {}) {
    if (this.nodes.has(path)) return this.nodes.get(path);
    if (path !== "/") this.mkdir(parentOf(path));
    const node = {dir: true, size: null, mtime: Date.UTC(2026, 10, 2, 9), readable, writable, children: new Set()};
    this.nodes.set(path, node);
    if (path !== "/") this.nodes.get(parentOf(path)).children.add(baseOf(path));
    return node;
  }
  file(path, size, tag = null, mtime = Date.UTC(2026, 10, 20, 10)) {
    this.mkdir(parentOf(path));
    this.nodes.set(path, {dir: false, size, mtime, readable: true, writable: true, tag});
    this.nodes.get(parentOf(path)).children.add(baseOf(path));
  }

  build() {
    const r = this.r;
    this.mkdir("/");
    this.mkdir("/root", {readable: false, writable: false});
    this.mkdir("/tmp");
    this.mkdir("/home/mock/Documents");
    this.file("/home/mock/Documents/notes.txt", 1200);
    this.file("/home/mock/.profile", 300);
    this.mkdir("/home/mock/.cache");
    this.mkdir("/home/mock/Downloads");
    for (let k = 1; k <= 20; k++) this.file(`/home/mock/Pictures/Exports/EXP_${String(k).padStart(4, "0")}.JPG`, r.int(2, 9) * 1048576);
    for (let k = 1; k <= 8; k++) this.file(`/home/mock/Pictures/Scans/FILM_${String(k).padStart(3, "0")}.TIF`, r.int(60, 140) * 1048576);
    for (let k = 1; k <= 30; k++) this.file(`/home/mock/Pictures/Phone/PHN_${String(k).padStart(4, "0")}.JPG`, r.int(2, 5) * 1048576);
    this.file("/home/mock/Pictures/Phone/PHN_0031.MP4", 180 * 1048576);
    this.file("/home/mock/Pictures/Phone/PHN_0032.HEIC", 3 * 1048576);

    // A camera card: 100MOCK (Q2) with AppleDouble companions, one empty file, three truncated
    // files and a pair of names that differ only in case; 101MOCK (A7C II) with RAW+JPEG pairs.
    const card = "/media/mock/CARD";
    this.mkdir(`${card}/.Trashes`);
    this.file(`${card}/.DS_Store`, 6148);
    const t0 = Date.UTC(2026, 11, 3, 9, 14, 22);
    for (let k = 0; k < 120; k++) {
      const name = `LQ2_9${String(k + 1).padStart(4, "0")}.DNG`;
      const tag = k === 7 || k === 51 || k === 99 ? "truncated" : null;
      this.file(`${card}/DCIM/100MOCK/${name}`, k === 30 ? 0 : r.int(70, 95) * 1048576, tag, t0 + k * 47000);
      if (k % 10 === 0) this.file(`${card}/DCIM/100MOCK/._${name}`, 4096);
    }
    this.file(`${card}/DCIM/100MOCK/lq2_90002.dng`, 81 * 1048576, null, t0 + 2 * 47000 + 1000);
    for (let k = 0; k < 40; k++) {
      const base = `A7C_9${String(k + 1).padStart(4, "0")}`;
      this.file(`${card}/DCIM/101MOCK/${base}.ARW`, r.int(35, 70) * 1048576, null, t0 + 86400000 + k * 60000);
      if (k % 5 === 0) this.file(`${card}/DCIM/101MOCK/${base}.JPG`, r.int(6, 12) * 1048576, null, t0 + 86400000 + k * 60000);
    }
    this.file(`${card}/MISC/SETTINGS.DAT`, 2048);

    // An external drive (read-only) with older shoots.
    const drive = "/media/mock/ARCHIVE";
    for (let k = 0; k < 60; k++) this.file(`${drive}/Q2/2024-05 Coast/LQ2_7${String(k + 1).padStart(4, "0")}.DNG`, r.int(70, 95) * 1048576, null, Date.UTC(2024, 4, 11, 8) + k * 90000);
    for (let k = 0; k < 30; k++) this.file(`${drive}/Sony/RX/RX7_8${String(k + 1).padStart(4, "0")}.ARW`, r.int(18, 24) * 1048576, null, Date.UTC(2025, 6, 2, 15) + k * 30000);

    // Storage folders. The roots' contents come from the catalog; "Dropped by hand" holds files
    // put into the working root outside the app (for add in place).
    for (const p of ["/mnt/mock/photos", "/mnt/mock/photos-picked", "/mnt/mock/okphotos-backup", "/mnt/mock/okphotos-previews", "/mnt/nas/photos", "/mnt/nas/photos-picked", "/mnt/nas/backup", "/mnt/nas/previews"]) this.mkdir(p);
    for (let k = 0; k < 40; k++) this.file(`/mnt/mock/photos/Dropped by hand/A74_6${String(k + 1).padStart(4, "0")}.ARW`, r.int(35, 75) * 1048576, "dropped", Date.UTC(2026, 10, 28, 12) + k * 20000);
  }

  readOnly(path) { return isInside(path, "/media/mock/ARCHIVE"); }

  // The root that contains path, with the folder relative to it.
  inRoot(path) {
    for (const role of ["working", "picked", "backup", "previews"]) {
      const rp = this.m.storage.roots[role].path;
      if (rp && !rp.startsWith("okdisk://") && isInside(path, rp)) return {role, folder: path === rp ? "" : path.slice(rp.length + 1), rootPath: rp};
    }
    return null;
  }

  // Directory or file info for a path, including catalog-backed paths inside tier roots.
  stat(path) {
    const n = this.nodes.get(path);
    if (n) return {dir: n.dir, size: n.size, mtime: n.mtime, readable: n.readable, writable: n.writable && !this.readOnly(path), tag: n.tag};
    const ir = this.inRoot(path);
    if (ir && (ir.role === "working" || ir.role === "picked") && this.m.lib && this.m.storage.online(ir.role)) {
      if (this.m.lib.folderByPath(ir.folder)) return {dir: true, size: null, mtime: Date.UTC(2026, 11, 1), readable: true, writable: true};
      const f = this.catalogFiles(ir).find((x) => x.path === path);
      if (f) return {dir: false, size: f.size, mtime: f.mtime, readable: true, writable: true, assetId: f.assetId};
    }
    return null;
  }

  // Catalogued files stored on a tier root directly in folder ir.folder.
  catalogFiles(ir, {recursive = false} = {}) {
    const lib = this.m.lib;
    const out = [];
    if (!lib || !this.m.libraryId) return out;
    const code = TIERS.indexOf(ir.role);
    for (const i of lib.live()) {
      if (lib.tier[i] !== code || lib.trashDone[i]) continue;
      const sp = lib.storedPath(i);
      const dir = sp.includes("/") ? sp.slice(0, sp.lastIndexOf("/")) : "";
      if (recursive ? !(ir.folder === "" || isInside(dir, ir.folder)) : dir !== ir.folder) continue;
      out.push({path: `${ir.rootPath}/${sp}`, rel: sp, size: lib.size[i], mtime: lib.imported[i], assetId: i + 1});
    }
    return out;
  }

  entries(path, withFiles) {
    const out = new Map();
    const n = this.nodes.get(path);
    if (n?.dir) {
      for (const name of n.children) {
        const p = path === "/" ? `/${name}` : `${path}/${name}`;
        const c = this.nodes.get(p);
        out.set(name, {name, path: p, dir: c.dir, size: c.dir ? null : c.size, mtime: ts(c.mtime), readable: c.readable});
      }
    }
    const ir = this.inRoot(path);
    if (ir && (ir.role === "working" || ir.role === "picked") && this.m.lib && this.m.libraryId && this.m.storage.online(ir.role)) {
      for (const f of this.m.lib.folders.values()) {
        const parent = f.path.includes("/") ? f.path.slice(0, f.path.lastIndexOf("/")) : "";
        if (parent === ir.folder) out.set(f.name, {name: f.name, path: `${ir.rootPath}/${f.path}`, dir: true, size: null, mtime: ts(Date.UTC(2026, 11, 1)), readable: true});
      }
      if (withFiles) {
        for (const f of this.catalogFiles(ir)) {
          const name = baseOf(f.path);
          out.set(name, {name, path: f.path, dir: false, size: f.size, mtime: ts(f.mtime), readable: true});
        }
      }
    }
    return [...out.values()].filter((e) => !e.name.startsWith(".") && (withFiles || e.dir));
  }

  list(query) {
    for (const [k] of query) if (!["path", "files"].includes(k)) throw badRequest(k, `unknown query parameter "${k}"`);
    const path = query.find(([k]) => k === "path")?.[1] ?? "/home/mock";
    const filesRaw = query.find(([k]) => k === "files")?.[1] ?? "0";
    if (filesRaw !== "0" && filesRaw !== "1") throw badRequest("files", "files must be 1 or 0");
    if (!isCleanAbs(path)) throw badRequest("path", "path must be an absolute, clean path");
    const st = this.stat(path);
    if (!st) throw fail(404, "fs_not_found", `${path} does not exist`);
    if (!st.dir) throw fail(400, "fs_not_dir", `${path} is not a directory`);
    if (!st.readable) throw fail(403, "fs_denied", `${path} is not readable`);
    const all = this.entries(path, filesRaw === "1").sort((a, b) => (a.dir !== b.dir ? (a.dir ? -1 : 1) : ciCompare(a.name, b.name)));
    const ir = this.inRoot(path);
    return {
      path, parent: path === "/" ? null : parentOf(path), in_root: ir ? {role: ir.role, folder: ir.folder} : null,
      entries: all.slice(0, 5000), truncated: all.length > 5000,
    };
  }

  // Every file below a directory: [{abs, rel, name, size, mtime, tag, hidden, assetId}]
  walk(source) {
    const out = [];
    const ir = this.inRoot(source);
    const visit = (path, rel, hiddenDir) => {
      const n = this.nodes.get(path);
      if (!n?.dir) return;
      for (const name of [...n.children].sort()) {
        const p = path === "/" ? `/${name}` : `${path}/${name}`;
        const r = rel ? `${rel}/${name}` : name;
        const c = this.nodes.get(p);
        const hidden = hiddenDir || name.startsWith(".");
        if (c.dir) {
          if (this.isProtected(p)) continue;
          visit(p, r, hidden);
        } else {
          out.push({abs: p, rel: r, name, size: c.size, mtime: c.mtime, tag: c.tag, hidden});
        }
      }
    };
    visit(source, "", false);
    if (ir && (ir.role === "working" || ir.role === "picked")) {
      for (const f of this.catalogFiles(ir, {recursive: true})) {
        const rel = ir.folder ? f.rel.slice(ir.folder.length + 1) : f.rel;
        out.push({abs: f.path, rel, name: baseOf(f.path), size: f.size, mtime: f.mtime, tag: null, hidden: false, assetId: f.assetId});
      }
    }
    return out.sort((a, b) => (a.rel < b.rel ? -1 : a.rel > b.rel ? 1 : 0));
  }

  isProtected(path) {
    return path === this.m.stateDir || path === this.m.cacheDir ||
      ["working", "picked", "backup", "previews"].some((r) => this.m.storage.roots[r].path === path);
  }
}

export class Importer {
  constructor(m) {
    this.m = m;
    this.scans = new Map();
    this.scanSeq = 0;
    this.imported = new Map(); // source path -> asset id
    this.recent = [];
    // Test hooks for the import job (WP-D4): hold the inbox (back-pressure: the copier waits and
    // the `import` events say inbox_paused), fail single files with read_error, or fail the
    // whole job after some files with a job error.
    this.inboxHeld = false;
    this.failFiles = 0;
    this.failJobAfter = null; // {files: N, code, message}
  }

  // Back-pressure on or off (WP-D4 test hook): like an inbox at its high-water mark.
  holdInbox(on) {
    this.inboxHeld = !!on;
    this.m.inboxPaused = this.inboxHeld && !!this.m.jobs.running("import");
    this.m.cacheChanged();
  }

  sources() {
    const list = [
      {kind: "card", label: "CARD (64 GB)", path: "/media/mock/CARD", fs_type: "exfat", read_only: false, total_bytes: 63999836160, free_bytes: 51200000000},
      {kind: "drive", label: "ARCHIVE", path: "/media/mock/ARCHIVE", fs_type: "exfat", read_only: true, total_bytes: 1000169537536, free_bytes: 8000000000},
      {kind: "home", label: "Home", path: "/home/mock", fs_type: null, read_only: false, total_bytes: null, free_bytes: null},
    ];
    for (const path of this.recent) {
      list.push({kind: "recent", label: baseOf(path) || path, path, fs_type: null, read_only: false, total_bytes: null, free_bytes: null});
    }
    return {sources: list};
  }

  scan(body) {
    for (const k of Object.keys(body)) if (!["source", "dest_folder"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    const {source, dest_folder: dest} = body;
    if (typeof source !== "string" || !isCleanAbs(source)) throw badRequest("source", "source must be an absolute, clean path");
    if (typeof dest !== "string" || !validFolderPath(dest)) throw badRequest("dest_folder", "dest_folder must be a library folder path (\"\" for the top level)");
    const fsx = this.m.fs;
    const st = fsx.stat(source);
    if (!st) throw fail(404, "fs_not_found", `${source} does not exist`);
    if (!st.dir) throw fail(400, "fs_not_dir", `${source} is not a directory`);
    if (!st.readable) throw fail(403, "fs_denied", `${source} is not readable`);
    const ir = fsx.inRoot(source);
    if ([this.m.stateDir, this.m.cacheDir].some((d) => isInside(source, d)) || ir?.role === "backup" || ir?.role === "previews") {
      throw fail(409, "source_in_state", "the source is inside the state, cache, backup or previews folder");
    }
    const scanId = `sc_${String(++this.scanSeq).padStart(4, "0")}`;
    const scan = {
      scan_id: scanId, state: "running", source, dest_folder: dest, in_root: ir ? {role: ir.role, folder: ir.folder} : null,
      counts: {total: 0, new: 0, duplicate: 0, damaged: 0, collision: 0}, ignored: 0,
      bytes: {total: 0, to_import: 0},
      space: {inbox_free: 103000000000, inbox_min_free: this.m.settings.cache.inbox_min_free_bytes, fits: true},
      folders: [],
    };
    const rec = {scan, items: [], finished: null};
    this.scans.set(scanId, rec);
    const job = this.m.jobs.start("import_scan", {total: 0, unit: "files", refs: {scan_id: scanId}, run: async (ctx) => {
      const files = fsx.walk(source);
      const visible = files.filter((f) => !f.hidden);
      scan.ignored = files.length - visible.length;
      ctx.progress(0, visible.length);
      const lib = this.m.lib;
      const seenNames = new Map(); // dest dir lower -> Set(lower names)
      const folders = new Map();
      try {
        for (let k = 0; k < visible.length; k++) {
          if (k % 20 === 0) await ctx.sleep(25);
          const f = visible[k];
          const relDir = f.rel.includes("/") ? f.rel.slice(0, f.rel.lastIndexOf("/")) : "";
          const destDir = [dest, relDir].filter(Boolean).join("/");
          const ext = f.name.includes(".") ? f.name.slice(f.name.lastIndexOf(".") + 1).toUpperCase() : "";
          const kind = KINDS[KIND_OF_EXT[ext] ?? 3];
          let status = "new";
          let damaged = null;
          let duplicateOf = null;
          let destName = f.name;
          const dupId = this.imported.get(f.abs) ?? f.assetId;
          if (f.size === 0) { status = "damaged"; damaged = "empty"; }
          else if (dupId && lib?.has(dupId) && !lib.trashed[dupId - 1]) { status = "duplicate"; duplicateOf = dupId; }
          else {
            if (f.tag === "truncated") { status = "damaged"; damaged = "truncated"; }
            const key = destDir.toLowerCase();
            if (!seenNames.has(key)) {
              const set = new Set();
              const folder = lib && this.m.libraryId ? lib.folderByPath(destDir) : null;
              if (folder) for (const i of lib.live()) if (lib.folder[i] === folder.id) set.add(lib.nameLower[i]);
              seenNames.set(key, set);
            }
            const names = seenNames.get(key);
            if (names.has(destName.toLowerCase())) {
              if (status === "new") status = "collision";
              const dot = destName.lastIndexOf(".");
              const stem = dot > 0 ? destName.slice(0, dot) : destName;
              const tail = dot > 0 ? destName.slice(dot) : "";
              let n = 2;
              while (names.has(`${stem}-${n}${tail}`.toLowerCase())) n++;
              destName = `${stem}-${n}${tail}`;
            }
            names.add(destName.toLowerCase());
          }
          const imp = !(status === "duplicate" || damaged === "empty");
          rec.items.push({index: k, rel: f.rel, name: f.name, size: f.size, mtime: ts(f.mtime), kind, status, damaged,
            duplicate_of: duplicateOf, dest_name: destName, import: imp, preview: f.size > 0 && kind !== "video" && ext !== "HEIC",
            _abs: f.abs});
          scan.counts[status]++;
          scan.counts.total++;
          scan.bytes.total += f.size;
          if (imp) scan.bytes.to_import += f.size;
          const fo = folders.get(relDir) || {rel: relDir, new: 0, duplicate: 0, damaged: 0, collision: 0, bytes: 0};
          fo[status]++;
          if (imp) fo.bytes += f.size;
          folders.set(relDir, fo);
          scan.folders = [...folders.values()].sort((a, b) => (a.rel < b.rel ? -1 : 1));
          ctx.progress(k + 1, undefined, f.name);
        }
        scan.space.fits = scan.bytes.to_import <= scan.space.inbox_free - scan.space.inbox_min_free;
        scan.state = "done";
        rec.finished = this.m.now();
        return publicScan(scan);
      } catch (err) {
        scan.state = err?.cancelled || ctx.cancelled ? "cancelled" : "failed";
        rec.finished = this.m.now();
        ctx.partial = publicScan(scan);
        throw err;
      }
    }});
    return {scan_id: scanId, job_id: job.id};
  }

  getScan(id) {
    const rec = this.scans.get(id);
    if (!rec || (rec.finished && this.m.now() - rec.finished > 3600000)) throw fail(404, "scan_not_found", `no scan ${id}`);
    return rec;
  }

  scanItems(id, query) {
    for (const [k] of query) if (!["status", "folder", "after", "limit"].includes(k)) throw badRequest(k, `unknown query parameter "${k}"`);
    const rec = this.getScan(id);
    const get = (k) => query.find(([n]) => n === k)?.[1];
    let statuses = null;
    if (get("status") !== undefined) {
      statuses = get("status").split(",");
      for (const s of statuses) if (!["new", "duplicate", "damaged", "collision"].includes(s)) throw badRequest("status", "status takes new, duplicate, damaged, collision");
    }
    const folder = get("folder");
    const limitRaw = get("limit") ?? "200";
    if (!/^\d+$/.test(limitRaw) || Number(limitRaw) < 1 || Number(limitRaw) > 1000) throw badRequest("limit", "limit must be between 1 and 1000");
    const limit = Number(limitRaw);
    let start = -1;
    if (get("after") !== undefined) {
      const c = decodeCursor(get("after"));
      if (!c || c.s !== id || !Number.isInteger(c.i)) throw badRequest("after", "after is not a cursor of this scan");
      start = c.i;
    }
    const out = [];
    let more = false;
    for (const it of rec.items) {
      if (it.index <= start) continue;
      if (statuses && !statuses.includes(it.status)) continue;
      if (folder !== undefined) {
        const dir = it.rel.includes("/") ? it.rel.slice(0, it.rel.lastIndexOf("/")) : "";
        if (dir !== folder) continue;
      }
      if (out.length === limit) { more = true; break; }
      const {_abs, ...pub} = it;
      out.push(pub);
    }
    return {items: out, next: more ? encodeCursor({s: id, i: out.at(-1).index}) : null};
  }

  run(body) {
    for (const k of Object.keys(body)) if (!["scan_id", "exclude"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.scan_id !== "string") throw badRequest("scan_id", "scan_id is required");
    const rec = this.getScan(body.scan_id);
    if (rec.scan.state !== "done") throw fail(409, "scan_not_ready", "the scan has not finished");
    const exclude = body.exclude ?? [];
    if (!Array.isArray(exclude) || !exclude.every((e) => typeof e === "string")) throw badRequest("exclude", "exclude must be a list of rel paths");
    for (const e of exclude) {
      const ok = e.endsWith("/") ? rec.items.some((it) => it.rel.startsWith(e)) : rec.items.some((it) => it.rel === e);
      if (!ok) throw badRequest("exclude", `exclude entry ${e} names nothing in the scan`);
    }
    const excluded = (rel) => exclude.some((e) => (e.endsWith("/") ? rel.startsWith(e) : rel === e));
    // WP-B5 Prepare: files at the top of the source need a destination folder.
    if (rec.scan.dest_folder === "" && rec.items.some((it) => it.import && !it.rel.includes("/") && !excluded(it.rel))) {
      throw badRequest("dest_folder", "the source has files at its top level; choose a destination folder");
    }
    const busy = this.m.jobs.running("import");
    if (busy) throw fail(409, "job_running", "an import job is already running", {job_id: busy.job.id});
    const lib = this.m.lib;
    const importNo = lib.importIds.push(`i_${String(lib.importIds.length + 1).padStart(5, "0")}`);
    const importId = lib.importIds[importNo - 1];
    const scan = rec.scan;
    const todo = rec.items.filter((it) => it.import && !excluded(it.rel));
    const excludedCount = rec.items.filter((it) => it.import && excluded(it.rel)).length;
    const bytesTotal = todo.reduce((s, it) => s + it.size, 0);
    const job = this.m.jobs.start("import", {total: todo.length, unit: "files", refs: {import_id: importId, scan_id: scan.scan_id},
      run: async (ctx) => {
      const result = {import_id: importId, dest_folder_id: null, imported: 0, duplicates: scan.counts.duplicate,
        excluded: excludedCount, damaged: [], collisions: [], failed: []};
      for (const it of rec.items) if (it.damaged === "empty") result.damaged.push({rel: it.rel, damaged: "empty", asset_id: null});
      const destFolder = lib.ensureFolderPath(scan.dest_folder);
      result.dest_folder_id = destFolder?.id ?? null;
      this.m.bus.emit("folders", {reason: "import"});
      let bytesDone = 0;
      let lastEvent = 0;
      const newIds = [];
      const flushAssets = () => {
        if (!newIds.length) return;
        const ids = newIds.splice(0);
        this.m.bus.emit("assets", {reason: "import", ids: ids.length <= 500 ? ids : null, folder_ids: [...new Set(ids.map((x) => lib.folder[x - 1]))]});
        this.m.bus.emit("folders", {reason: "counts"});
      };
      const progressEvent = (phase, paused = false) => {
        let stored = 0;
        for (const id of result._ids || []) if (lib.tier[id - 1] !== 2) stored++;
        this.m.bus.emit("import", {import_id: importId, job_id: job.id, phase, files_done: result.imported + result.failed.length,
          files_total: todo.length, bytes_done: bytesDone, bytes_total: bytesTotal, stored, inbox_paused: paused});
        lastEvent = Date.now();
      };
      result._ids = [];
      ctx.partial = result;
      progressEvent("copy");
      try {
        for (let k = 0; k < todo.length; k++) {
          const it = todo[k];
          // Back-pressure: wait while the inbox is held, telling the UI twice a second.
          if (this.inboxHeld) {
            this.m.inboxPaused = true;
            this.m.cacheChanged();
            while (this.inboxHeld) {
              progressEvent("copy", true);
              await ctx.sleep(500 * this.m.speed); // real time: the pause is not sped up
            }
            this.m.inboxPaused = false;
            this.m.cacheChanged();
          }
          if (this.failJobAfter && k >= this.failJobAfter.files) {
            const f = this.failJobAfter;
            this.failJobAfter = null;
            const {_ids, ...pub} = result;
            throw ctx.fail(f.code || "io_error", f.message || "input/output error on the inbox disk", {...pub, damaged: [...pub.damaged], collisions: [...pub.collisions], failed: [...pub.failed]});
          }
          await ctx.sleep(Math.min(60, 8 + it.size / 8e6));
          if (this.failFiles > 0) {
            this.failFiles--;
            result.failed.push({rel: it.rel, error: "read_error", message: "input/output error"});
            bytesDone += it.size;
            ctx.progress(k + 1, undefined, it.name);
            continue;
          }
          const relDir = it.rel.includes("/") ? it.rel.slice(0, it.rel.lastIndexOf("/")) : "";
          const folder = lib.ensureFolderPath([scan.dest_folder, relDir].filter(Boolean).join("/"));
          const id = this.m.addImported({name: it.dest_name, folderId: folder?.id ?? 0, size: it.size, mtime: Date.parse(it.mtime),
            kind: it.kind, damaged: it.damaged === "truncated", source: it._abs, importNo});
          this.imported.set(it._abs, id);
          result._ids.push(id);
          newIds.push(id);
          result.imported++;
          bytesDone += it.size;
          if (it.damaged === "truncated") result.damaged.push({rel: it.rel, damaged: "truncated", asset_id: id});
          if (it.dest_name !== it.name) result.collisions.push({rel: it.rel, dest_name: it.dest_name, asset_id: id});
          ctx.progress(k + 1, undefined, it.name);
          if (Date.now() - lastEvent >= 500) { progressEvent("copy"); flushAssets(); }
        }
        // Every file copied: phase "store" while they wait for the working root (API.md 2).
        if (result.imported) { flushAssets(); progressEvent("store"); await ctx.sleep(100); }
      } finally {
        flushAssets();
        if (this.m.inboxPaused) { this.m.inboxPaused = false; this.m.cacheChanged(); }
        this.scans.delete(scan.scan_id);
        if (!this.recent.includes(scan.source)) this.recent.unshift(scan.source);
        this.recent = this.recent.slice(0, 5);
        progressEvent("done");
        this.m.cacheChanged();
        const {_ids, ...pub} = result;
        ctx.partial = pub;
      }
      const {_ids, ...pub} = result;
      return pub;
    }});
    return {job_id: job.id, import_id: importId};
  }

  inPlace(body) {
    for (const k of Object.keys(body)) if (!["folder", "tier"].includes(k)) throw badRequest(k, `unknown field "${k}"`);
    if (typeof body.folder !== "string" || !validFolderPath(body.folder)) throw badRequest("folder", "folder must be a library folder path (\"\" for the whole root)");
    const tier = body.tier ?? null;
    if (tier !== null && tier !== "working" && tier !== "picked") throw badRequest("tier", "tier must be working, picked or null");
    const roles = tier ? [tier] : ["working", "picked"];
    for (const r of roles) if (!this.m.storage.online(r)) throw fail(503, "root_offline", `the ${r} root is not online`, {root: r});
    const busy = this.m.jobs.running("import_in_place");
    if (busy) throw fail(409, "job_running", "an add-in-place job is already running", {job_id: busy.job.id});
    const fsx = this.m.fs;
    const lib = this.m.lib;
    const job = this.m.jobs.start("import_in_place", {total: 0, unit: "files", run: async (ctx) => {
      const result = {added: 0, known: 0, damaged: [], failed: []};
      ctx.partial = result;
      const found = [];
      for (const role of roles) {
        const rp = this.m.storage.roots[role].path;
        const base = body.folder ? `${rp}/${body.folder}` : rp;
        if (!fsx.stat(base)?.dir) continue;
        for (const f of fsx.walk(base)) {
          if (f.hidden || f.name.endsWith(".okp")) continue;
          if (f.assetId) { result.known++; continue; }
          found.push({...f, role, rootPath: rp});
        }
      }
      ctx.progress(0, found.length);
      const ids = [];
      for (let k = 0; k < found.length; k++) {
        await ctx.sleep(15);
        const f = found[k];
        const rel = f.abs.slice(f.rootPath.length + 1);
        const dir = rel.includes("/") ? rel.slice(0, rel.lastIndexOf("/")) : "";
        const folder = lib.ensureFolderPath(dir);
        const ext = f.name.slice(f.name.lastIndexOf(".") + 1).toUpperCase();
        const id = this.m.addImported({name: f.name, folderId: folder?.id ?? 0, size: f.size, mtime: f.mtime,
          kind: KINDS[KIND_OF_EXT[ext] ?? 3], damaged: f.size === 0, source: null, importNo: 0, tier: f.role});
        fsx.nodes.delete(f.abs);
        fsx.nodes.get(parentOf(f.abs))?.children.delete(f.name);
        ids.push(id);
        result.added++;
        ctx.progress(k + 1, undefined, f.name);
      }
      if (ids.length) {
        this.m.bus.emit("folders", {reason: "import"});
        this.m.bus.emit("assets", {reason: "import", ids: ids.length <= 500 ? ids : null, folder_ids: [...new Set(ids.map((x) => lib.folder[x - 1]))]});
      }
      return result;
    }});
    return {job_id: job.id};
  }
}

function publicScan(scan) { return JSON.parse(JSON.stringify(scan)); }
export {publicScan};
export function parentOf(p) { const i = p.lastIndexOf("/"); return i <= 0 ? "/" : p.slice(0, i); }
export function baseOf(p) { return p.slice(p.lastIndexOf("/") + 1); }
function ciCompare(a, b) {
  const x = a.replace(/[A-Z]/g, (c) => c.toLowerCase());
  const y = b.replace(/[A-Z]/g, (c) => c.toLowerCase());
  return x < y ? -1 : x > y ? 1 : 0;
}
export function validFolderName(name) {
  if (typeof name !== "string" || !name) return false;
  if (new TextEncoder().encode(name).length > 255) return false;
  if (name.includes("/") || /[\u0000-\u001f\u007f]/.test(name)) return false;
  if (name === "." || name === ".." || name.startsWith(".")) return false;
  if (name !== name.trim() || name.startsWith(" ") || name.endsWith(" ")) return false;
  return true;
}
export function validFolderPath(p) {
  if (p === "") return true;
  if (typeof p !== "string") return false;
  return p.split("/").every(validFolderName);
}
