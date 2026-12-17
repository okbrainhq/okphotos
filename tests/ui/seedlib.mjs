#!/usr/bin/env node
// tests/ui/seedlib.mjs - Go-free synthetic library and import-source seeder for UI browser passes.
//
// CLI:
//   node tests/ui/seedlib.mjs -state DIR [-cache DIR] [-originals] [-assets 40] [-seed 1]
//   node tests/ui/seedlib.mjs -source DIR [-files 12] [-seed 1]
//
// Creates a complete okphotos-native STATE/CACHE layout (config.json, lock, jobs/, snapshots/,
// inbox/, cache subdirs, WAL catalog with all internal/catalog/migrations/*.sql applied) or an
// import source directory with synthetic developable Leica Q2 DNGs, 2 damaged DNGs, and 1 JPEG.
import {createHash, randomBytes} from "node:crypto";
import {execFileSync} from "node:child_process";
import {chmodSync, existsSync, mkdirSync, readdirSync, readFileSync, statSync, writeFileSync} from "node:fs";
import {dirname, extname, isAbsolute, join, resolve} from "node:path";
import {DatabaseSync} from "node:sqlite";
import {fileURLToPath} from "node:url";

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const MIG_DIR = join(REPO, "internal", "catalog", "migrations");

const DNG_RAW_W = 1208;
const DNG_RAW_H = 808;
const DNG_CROP_X = 4;
const DNG_W = 1200;
const DNG_H = 800;
const DNG_BLACK = 512;
const DNG_WHITE = 16383;
const DNG_NEUTRAL = [4780, 10000, 5640];

// Tiny valid 1x1 baseline JPEG fallback when okphotoctl is unavailable.
const FALLBACK_JPEG = Buffer.from(
  "/9j/4AAQSkZJRgABAQEASABIAAD/2wBDAP//////////////////////////////////////////////////////////////////////////////////////wgALCAABAAEBAREA/8QAFBABAAAAAAAAAAAAAAAAAAAAAP/aAAgBAQABPxA=",
  "base64",
);

function clamp(v, lo, hi) {
  return v < lo ? lo : v > hi ? hi : v;
}

function dngScene(x, y, seed) {
  if (y === DNG_H - 1) {
    const v = 200 + (((seed >> (x % 24)) & 1) * 1800);
    return [v, v, v];
  }
  if (y < (DNG_H >> 1)) {
    const b = (((x * 8) / DNG_W | 0) + seed) % 8;
    return [300 + (b & 1) * 2800, 300 + ((b >> 1) & 1) * 2800, 300 + ((b >> 2) & 1) * 2800];
  }
  const v = 150 + ((x * 3400) / (DNG_W - 1) | 0);
  return [v, v, v];
}

export function chartDNG(seed) {
  const cfa = [1, 2, 0, 1]; // GBRG
  const strip = Buffer.allocUnsafe(DNG_RAW_W * DNG_RAW_H * 2);
  let p = 0;
  for (let y = 0; y < DNG_RAW_H; y++) {
    const sy = clamp(y - DNG_CROP_X, 0, DNG_H - 1);
    const rowOff = (y & 1) * 2;
    for (let x = 0; x < DNG_RAW_W; x++) {
      const sx = clamp(x - DNG_CROP_X, 0, DNG_W - 1);
      const c = cfa[rowOff + (x & 1)];
      const scene = dngScene(sx, sy, seed)[c];
      const v = DNG_BLACK + Math.trunc(((DNG_WHITE - DNG_BLACK) * scene * DNG_NEUTRAL[c] + 20480000) / 40960000);
      strip.writeUInt16LE(clamp(v, 0, DNG_WHITE), p);
      p += 2;
    }
  }
  const u16 = (...vals) => {
    const b = Buffer.allocUnsafe(vals.length * 2);
    vals.forEach((v, i) => b.writeUInt16LE(v, i * 2));
    return b;
  };
  const u32 = (...vals) => {
    const b = Buffer.allocUnsafe(vals.length * 4);
    vals.forEach((v, i) => b.writeUInt32LE(v >>> 0, i * 4));
    return b;
  };
  const model = Buffer.from("LEICA Q2\0");
  const entries = [
    {tag: 0x00FE, typ: 4, count: 1, val: u32(0)},
    {tag: 0x0100, typ: 4, count: 1, val: u32(DNG_RAW_W)},
    {tag: 0x0101, typ: 4, count: 1, val: u32(DNG_RAW_H)},
    {tag: 0x0102, typ: 3, count: 1, val: u16(16)},
    {tag: 0x0103, typ: 3, count: 1, val: u16(1)},
    {tag: 0x0106, typ: 3, count: 1, val: u16(32803)},
    {tag: 0x010F, typ: 2, count: 7, val: Buffer.from("OKTEST\0")},
    {tag: 0x0110, typ: 2, count: model.length, val: model},
    {tag: 0x0111, typ: 4, count: 1, val: null}, // StripOffsets
    {tag: 0x0115, typ: 3, count: 1, val: u16(1)},
    {tag: 0x0116, typ: 4, count: 1, val: u32(DNG_RAW_H)},
    {tag: 0x0117, typ: 4, count: 1, val: u32(strip.length)},
    {tag: 0x828D, typ: 3, count: 2, val: u16(2, 2)},
    {tag: 0x828E, typ: 1, count: 4, val: Buffer.from(cfa)},
    {tag: 0xC612, typ: 1, count: 4, val: Buffer.from([1, 4, 0, 0])},
    {tag: 0xC619, typ: 3, count: 2, val: u16(2, 2)},
    {tag: 0xC61A, typ: 3, count: 4, val: u16(DNG_BLACK, DNG_BLACK, DNG_BLACK, DNG_BLACK)},
    {tag: 0xC61D, typ: 4, count: 1, val: u32(DNG_WHITE)},
    {tag: 0xC61F, typ: 4, count: 2, val: u32(DNG_CROP_X, DNG_CROP_X)},
    {tag: 0xC620, typ: 4, count: 2, val: u32(DNG_W, DNG_H)},
    {tag: 0xC628, typ: 5, count: 3, val: u32(DNG_NEUTRAL[0], 10000, DNG_NEUTRAL[1], 10000, DNG_NEUTRAL[2], 10000)},
  ];
  const ifdOff = 8;
  let extra = ifdOff + 2 + 12 * entries.length + 4;
  const valueOff = new Array(entries.length).fill(0);
  for (let i = 0; i < entries.length; i++) {
    const e = entries[i];
    if (e.val && e.val.length > 4) {
      valueOff[i] = extra;
      extra += (e.val.length + 1) & ~1;
    }
  }
  const stripOff = extra;
  const out = Buffer.alloc(stripOff + strip.length);
  out.write("II", 0, "ascii");
  out.writeUInt16LE(42, 2);
  out.writeUInt32LE(ifdOff, 4);
  out.writeUInt16LE(entries.length, ifdOff);
  for (let i = 0; i < entries.length; i++) {
    const e = entries[i];
    const q = ifdOff + 2 + 12 * i;
    out.writeUInt16LE(e.tag, q);
    out.writeUInt16LE(e.typ, q + 2);
    out.writeUInt32LE(e.count, q + 4);
    if (e.tag === 0x0111) {
      out.writeUInt32LE(stripOff, q + 8);
    } else if (e.val.length > 4) {
      out.writeUInt32LE(valueOff[i], q + 8);
      e.val.copy(out, valueOff[i]);
    } else {
      e.val.copy(out, q + 8);
    }
  }
  strip.copy(out, stripOff);
  return out;
}

function makeSyntheticJpeg(outPath) {
  const ctl = process.env.OKPHOTOS_CTL || join(REPO, "build", "okphotoctl");
  if (existsSync(ctl)) {
    try {
      execFileSync(ctl, ["export", "synthetic:480x320", "--out", outPath, "--quality", "85", "--metadata", "none"], {
        stdio: ["ignore", "ignore", "pipe"],
      });
      return;
    } catch {
      // fall through to fallback JPEG
    }
  }
  writeFileSync(outPath, FALLBACK_JPEG);
}

export function writeSource(dir, files = 12, seed = 1) {
  if (!dir || !isAbsolute(dir)) throw new Error("-source must be an absolute directory");
  if (files < 1 || files > 500) throw new Error("-files must be 1 to 500");
  if (existsSync(dir) && readdirSync(dir).length > 0) throw new Error(`${dir} is not empty`);
  const sub = join(dir, "DCIM", "100OKTST");
  mkdirSync(sub, {recursive: true});
  let lastDng = null;
  for (let i = 1; i <= files; i++) {
    lastDng = chartDNG(seed * 1000 + i);
    writeFileSync(join(sub, `OKT_${String(i).padStart(4, "0")}.DNG`), lastDng);
  }
  writeFileSync(join(sub, `OKT_${String(files + 1).padStart(4, "0")}.DNG`), Buffer.alloc(0));
  writeFileSync(join(sub, `OKT_${String(files + 2).padStart(4, "0")}.DNG`), lastDng.subarray(0, lastDng.length >> 1));
  makeSyntheticJpeg(join(sub, `OKT_${String(files + 3).padStart(4, "0")}.JPG`));
  return `seedlib: source ${sub}: ${files} DNG, 2 damaged, 1 JPEG`;
}

// Deterministic xorshift64* PRNG (fast, zero deps).
function makeRng(seed) {
  let x = (BigInt(seed || 1) ^ 0x9e3779b97f4a7c15n) & 0xffffffffffffffffn;
  if (x === 0n) x = 1n;
  return {
    nextU32() {
      x ^= x >> 12n;
      x ^= (x << 25n) & 0xffffffffffffffffn;
      x ^= x >> 27n;
      const out = (x * 0x2545f4914f6cdd1dn) & 0xffffffffffffffffn;
      return Number(out >> 32n);
    },
    intN(n) {
      return n <= 1 ? 0 : this.nextU32() % n;
    },
  };
}

const BODIES = [
  {make: "OKCAM WORKS", model: "OKCAM Q1", lenses: ["FIXED 28/1.7"], kindRaw: "DNG", prefix: "Q1", isos: [100, 200, 400, 800, 1600, 3200, 6400], focal: [28], aperture: [1.7, 2.8, 4, 5.6, 8]},
  {make: "NORDLICHT", model: "NL-7C2", lenses: ["NL 35/1.8", "NL 85/1.8", "NL 24-70/4", ""], kindRaw: "ARW", prefix: "NL7", isos: [100, 125, 200, 400, 640, 800, 1600, 3200, 6400, 12800], focal: [24, 35, 50, 70, 85], aperture: [1.8, 2, 2.8, 4, 5.6, 8, 11]},
  {make: "NORDLICHT", model: "NL-7M4", lenses: ["NL 20/2.8", "NL 50/1.4", "NL 70-200/4", ""], kindRaw: "ARW", prefix: "NM4", isos: [100, 200, 400, 800, 1600, 3200], focal: [20, 50, 70, 105, 135, 200], aperture: [1.4, 2.8, 4, 5.6, 8]},
  {make: "NORDLICHT", model: "NL-RX7", lenses: ["ZOOM 24-200 F2.8-4.5"], kindRaw: "ARW", prefix: "RX", isos: [125, 200, 400, 800, 1600, 3200, 6400], focal: [9, 12.5, 24.4, 56.7, 72], aperture: [2.8, 3.5, 4, 4.5]},
  {make: "PHONECO", model: "PocketPhone 12", lenses: ["back camera 4.2mm f/1.6"], kindRaw: "", prefix: "PP", isos: [32, 50, 64, 100, 250, 800], focal: [4.2], aperture: [1.6]},
];
const PLACES = ["Harbour", "Market", "Ridge", "Old Town", "Lakeside", "Station", "Gardens", "Coast", "Forest Walk", "Bridge", "Festival", "Rooftops", "Valley", "Island", "Museum", "Night Streets"];
const KEYWORDS = ["street", "portrait", "landscape", "night", "family", "food", "architecture", "rain", "snow", "sunset", "boats", "birds", "market", "trains", "bridges", "reflections", "people", "color", "monochrome", "detail", "wide", "tele", "macro", "travel", "home", "friends", "festival", "water", "mountains", "city", "village", "temple", "garden", "flowers", "dogs", "cats", "cars", "signs", "windows", "doors", "light", "shadow", "fog", "beach", "forest", "desert", "river", "lake", "sky", "stars"];
const LABELS = ["red", "yellow", "green", "blue", "purple"];

function fmtUTC(ms) {
  return new Date(ms).toISOString().slice(0, 19) + "Z";
}

function fmtWall(ms) {
  return new Date(ms).toISOString().slice(0, 19);
}

function ensurePrivateDir(p) {
  mkdirSync(p, {recursive: true, mode: 0o700});
  chmodSync(p, 0o700);
}

export function seedState({state, cache = "", assets = 40, seed = 1, originals = false} = {}) {
  if (!state || !isAbsolute(state)) throw new Error("-state must be an absolute directory");
  if (assets < 1 || assets > 100000) throw new Error("-assets must be 1 to 100000");
  const dbPath = join(state, "catalog", "okphotos.db");
  if (existsSync(dbPath)) throw new Error(`${dbPath} exists: seed an empty STATE`);

  ensurePrivateDir(state);
  for (const sub of ["catalog", "inbox", "jobs", "snapshots"]) {
    ensurePrivateDir(join(state, sub));
  }
  const lockPath = join(state, "lock");
  writeFileSync(lockPath, "", {mode: 0o600});
  chmodSync(lockPath, 0o600);

  if (cache) {
    ensurePrivateDir(cache);
    for (const sub of ["thumbs", "previews", "originals", "proxies", "embedded", "tmp"]) {
      ensurePrivateDir(join(cache, sub));
    }
  }

  const cfg = {
    version: 1,
    roots: {working: null, picked: null, backup: null},
    settings: {
      apply: {policy: "manual", at: "02:00", idle_minutes: 15},
      auto_demote: false,
      verify: "hash",
      transfers_per_root: 2,
      watchdog_seconds: 30,
      cache: {
        originals_cap_bytes: originals ? 500000000 : 0,
        previews_cap_bytes: 1000000000,
        embedded_cap_bytes: 0,
        proxies_cap_bytes: 1000000000,
        inbox_min_free_bytes: 1073741824,
      },
      backup: {
        schedule: {mode: "off", at: "03:00", interval_minutes: null, after_apply: false},
        retention: {daily: 7, weekly: 4, monthly: 12},
      },
      deep_verify: {mode: "off", at: "01:00", slice_minutes: 60},
    },
  };
  const cfgPath = join(state, "config.json");
  writeFileSync(cfgPath, JSON.stringify(cfg, null, 2) + "\n", {mode: 0o600});
  chmodSync(cfgPath, 0o600);

  const db = new DatabaseSync(dbPath);
  db.exec("PRAGMA journal_mode = WAL;");
  db.exec("PRAGMA synchronous = NORMAL;");
  db.exec("PRAGMA foreign_keys = OFF;");
  db.exec("PRAGMA legacy_alter_table = ON;");
  db.exec("CREATE TABLE IF NOT EXISTS schema_migrations (version INTEGER PRIMARY KEY, name TEXT NOT NULL, sha256 TEXT NOT NULL, applied_at TEXT NOT NULL);");

  const migFiles = readdirSync(MIG_DIR).filter((f) => /^\d{4}_[a-z0-9_]+\.sql$/.test(f)).sort();
  if (!migFiles.length) throw new Error(`no migrations in ${MIG_DIR}`);
  const nowStr = fmtUTC(Date.now());
  const insMig = db.prepare("INSERT INTO schema_migrations (version, name, sha256, applied_at) VALUES (?, ?, ?, ?)");
  for (let i = 0; i < migFiles.length; i++) {
    const name = migFiles[i];
    const ver = i + 1;
    const raw = readFileSync(join(MIG_DIR, name));
    const sum = createHash("sha256").update(raw).digest("hex");
    db.exec(raw.toString("utf8"));
    insMig.run(ver, name, sum, nowStr);
    db.exec(`PRAGMA user_version = ${ver};`);
  }
  db.exec("PRAGMA legacy_alter_table = OFF;");
  db.exec("PRAGMA foreign_keys = ON;");

  const libId = randomBytes(16).toString("hex");
  db.prepare("INSERT INTO settings (key, value) VALUES ('library_id', ?)").run(libId);

  const rng = makeRng(seed);
  const folderIds = new Map();
  let nextFolderId = 1;
  const insFolder = db.prepare("INSERT INTO folders (id, parent_id, name, name_fold, path, path_fold, created_at) VALUES (?, ?, ?, ?, ?, ?, ?)");
  function ensureFolder(fpath) {
    if (folderIds.has(fpath)) return folderIds.get(fpath);
    const parts = fpath.split("/");
    let parentId = null;
    let cur = "";
    for (const part of parts) {
      cur = cur ? `${cur}/${part}` : part;
      if (folderIds.has(cur)) {
        parentId = folderIds.get(cur);
        continue;
      }
      const id = nextFolderId++;
      insFolder.run(id, parentId, part, part.toLowerCase(), cur, cur.toLowerCase(), nowStr);
      folderIds.set(cur, id);
      parentId = id;
    }
    return parentId;
  }

  const insAsset = db.prepare(`INSERT INTO assets (
    sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top,
    captured_at, imported_at, make, model, lens, iso, shutter, aperture, focal,
    width, height, orientation, develop_reason, rating, flag, label, damaged,
    source_path, edit_rev, edit_json, edit_updated_at, meta_rev,
    tier, stored_path, sidecar_rev_stored, local_state, want_tier, want_path, trashed_at
  ) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`);
  const updStack = db.prepare("UPDATE assets SET stack_id = ?, stack_top = ? WHERE id = ?");
  const insKw = db.prepare("INSERT INTO keywords (id, name, name_fold, created_at) VALUES (?, ?, ?, ?)");
  const insAssetKw = db.prepare("INSERT OR IGNORE INTO asset_keywords (keyword_id, asset_id) VALUES (?, ?)");
  const insCol = db.prepare("INSERT INTO collections (id, name, name_fold, created_at, updated_at) VALUES (?, ?, ?, ?, ?)");
  const insColAsset = db.prepare("INSERT OR IGNORE INTO collection_assets (collection_id, asset_id, added_at) VALUES (?, ?, ?)");

  const baseMs = Date.UTC(2026, 11, 10, 8, 0, 0);
  const developable = [];
  const usedNames = new Set();

  db.exec("BEGIN;");
  try {
    for (let i = 0; i < KEYWORDS.length; i++) {
      insKw.run(i + 1, KEYWORDS[i], KEYWORDS[i].toLowerCase(), nowStr);
    }
    for (let i = 1; i <= 10; i++) {
      const name = `Collection ${i}`;
      insCol.run(i, name, name.toLowerCase(), nowStr, nowStr);
    }

    let n = 0;
    let seq = 0;
    let year = 2016;
    let month = 1;
    let shaCounter = BigInt(seed || 1) * 1000000n + 1n;

    const makeSha = () => {
      const b = Buffer.alloc(32);
      b.writeBigUInt64BE(shaCounter++, 0);
      b.writeBigUInt64BE(BigInt(seed || 1), 8);
      return createHash("sha256").update(b).digest();
    };

    const insertRow = (folderId, fpath, name, kind, body, lens, iso, focal, aperture, capMs, impMs, forceClean = false) => {
      const rRating = rng.intN(100);
      const rating = rRating < 70 ? 0 : 1 + rng.intN(5);
      const rFlag = rng.intN(100);
      let flag = rFlag < 14 ? "pick" : rFlag < 18 ? "reject" : "none";
      if (rating > 0 && flag === "none") flag = "pick";
      const label = rng.intN(100) < 6 ? LABELS[rng.intN(LABELS.length)] : "none";
      const damaged = forceClean ? 0 : (rng.intN(500) === 0 ? 1 : 0);
      const developReason = damaged ? "damaged" : kind === "raw" ? null : kind;
      const wantTier = flag === "pick" && !damaged ? "picked" : "working";
      const wantPath = `${fpath}/${name}`;
      const rTier = rng.intN(100);
      const tier = rTier < 2 ? "" : wantTier;
      const storedPath = tier === "" ? "" : wantPath;
      const localState = tier === "" ? "inbox" : "none";
      const trashedAt = (!forceClean && tier !== "" && rng.intN(250) === 0) ? fmtUTC(impMs + 3600000) : null;
      const edited = !developReason && rng.intN(100) < 6;
      const editRev = edited ? 1 : 0;
      const editJson = edited ? JSON.stringify({exposure: 0.25}) : null;
      const editUpdated = edited ? fmtUTC(impMs + 60000) : null;
      const capStr = (!forceClean && rng.intN(100) === 0) ? "" : fmtWall(capMs);
      const sha = makeSha();
      const size = kind === "raw" ? 45000000 : kind === "jpeg" ? 4000000 : 15000000;
      const res = insAsset.run(
        sha, size, kind, folderId, name, name.toLowerCase(), null, 1,
        capStr, fmtUTC(impMs), body.make, body.model, lens, iso, 0.004, aperture, focal,
        6000, 4000, 1, developReason, rating, flag, label, damaged,
        `/synthetic/${wantPath}`, editRev, editJson, editUpdated, 1,
        tier, storedPath, 1, localState, wantTier, wantPath, trashedAt,
      );
      const id = Number(res.lastInsertRowid);
      if (kind === "raw" && !developReason) developable.push({id, name});
      if (rng.intN(5) === 0) {
        insAssetKw.run(1 + rng.intN(KEYWORDS.length), id);
      }
      if (rng.intN(20) === 0) {
        insColAsset.run(1 + rng.intN(10), id, nowStr);
      }
      return {id, rating, flag, label, wantTier};
    };

    while (n < assets) {
      const place = PLACES[rng.intN(PLACES.length)];
      const basePath = `${year}/${year}-${String(month).padStart(2, "0")} ${place} ${seq % 97}`;
      seq++;
      const days = rng.intN(3) === 0 ? 2 + rng.intN(3) : 1;
      const body = BODIES[rng.intN(BODIES.length)];
      const shotStart = Date.UTC(year, month - 1, 1 + rng.intN(25), 7 + rng.intN(5), rng.intN(60), 0);
      for (let d = 1; d <= days && n < assets; d++) {
        const fpath = days > 1 ? `${basePath}/day${d}` : basePath;
        const folderId = ensureFolder(fpath);
        const count = 50 + rng.intN(550);
        let t = shotStart + (d - 1) * 86400000;
        const impMs = baseMs - (assets - n) * 7000;
        for (let i = 0; i < count && n < assets; i++) {
          t += (5 + rng.intN(120)) * 1000;
          const num = 1000 + seq * 700 + i;
          let kind = "raw";
          let ext = body.kindRaw;
          const r = rng.intN(1000);
          const forceClean = n === 0 || n === assets - 1;
          // Ensure first and newest assets are clean developable RAWs (ids[0] in newest-first grid).
          if (forceClean) {
            ext = ext || "DNG";
          } else if (!ext || r < 220) {
            kind = "jpeg";
            ext = "JPG";
          } else if (r < 235) {
            kind = "video";
            ext = "MP4";
          } else if (r < 250) {
            kind = "other";
            ext = "TIF";
          }
          const stem = `${body.prefix}_${String(num % 100000).padStart(5, "0")}`;
          const name = `${stem}.${ext}`;
          const uniq = `${folderId}/${name.toLowerCase()}`;
          if (usedNames.has(uniq)) continue;
          usedNames.add(uniq);
          const lens = body.lenses[rng.intN(body.lenses.length)];
          const iso = body.isos[rng.intN(body.isos.length)];
          const focal = body.focal[rng.intN(body.focal.length)];
          const aperture = body.aperture[rng.intN(body.aperture.length)];
          const row = insertRow(folderId, fpath, name, kind, body, lens, iso, focal, aperture, t, impMs, forceClean);
          n++;
          if (kind === "raw" && n + 1 < assets && rng.intN(3) === 0) {
            const twin = `${stem}.JPG`;
            const tuniq = `${folderId}/${twin.toLowerCase()}`;
            if (!usedNames.has(tuniq)) {
              usedNames.add(tuniq);
              const jrow = insertRow(folderId, fpath, twin, "jpeg", body, "", 0, 0, 0, t, impMs);
              n++;
              updStack.run(row.id, 1, row.id);
              updStack.run(row.id, 0, jrow.id);
              db.prepare("UPDATE assets SET rating = ?, flag = ?, label = ?, want_tier = CASE WHEN ? = 'pick' AND damaged = 0 THEN 'picked' ELSE 'working' END WHERE id = ?")
                .run(row.rating, row.flag, row.label, row.flag, jrow.id);
            }
          }
        }
      }
      month++;
      if (month > 12) {
        month = 1;
        year++;
        if (year > 2026) year = 2016;
      }
    }

    let wroteOriginals = 0;
    if (originals && cache) {
      const updOrig = db.prepare("UPDATE assets SET sha256 = ?, size = ?, width = ?, height = ?, local_state = 'cached' WHERE id = ?");
      for (const a of developable) {
        const b = chartDNG(a.id);
        const sum = createHash("sha256").update(b).digest();
        const hex = sum.toString("hex");
        const ext = extname(a.name).replace(/^\./, "").toLowerCase().replace(/[^a-z0-9]/g, "") || "dng";
        const dir = join(cache, "originals", hex.slice(0, 2), hex.slice(2, 4));
        ensurePrivateDir(join(cache, "originals", hex.slice(0, 2)));
        ensurePrivateDir(dir);
        const dst = join(dir, `${hex}.${ext}`);
        writeFileSync(dst, b, {mode: 0o600});
        chmodSync(dst, 0o600);
        updOrig.run(sum, b.length, DNG_W, DNG_H, a.id);
        wroteOriginals++;
      }
    }

    db.exec("COMMIT;");
    db.exec("PRAGMA wal_checkpoint(TRUNCATE);");
    db.close();
    chmodSync(dbPath, 0o600);
    return `seedlib: ${n} assets in ${folderIds.size} folders in ${dbPath}${originals && cache ? `, ${wroteOriginals} originals in ${cache}` : ""}`;
  } catch (err) {
    try { db.exec("ROLLBACK;"); } catch { /* ignore */ }
    db.close();
    throw err;
  }
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const args = process.argv.slice(2);
  const opts = {};
  for (let i = 0; i < args.length; i++) {
    const a = args[i];
    if (a === "-originals" || a === "--originals") {
      opts.originals = true;
    } else if (a.startsWith("-")) {
      opts[a.replace(/^-+/, "")] = args[++i];
    }
  }
  try {
    if (opts.source) {
      console.log(writeSource(opts.source, Number(opts.files || 12), Number(opts.seed || 1)));
    } else {
      console.log(seedState({
        state: opts.state || "",
        cache: opts.cache || "",
        assets: Number(opts.assets || 40),
        seed: Number(opts.seed || 1),
        originals: Boolean(opts.originals || opts.cache),
      }));
    }
  } catch (err) {
    console.error("seedlib:", err.message);
    process.exit(1);
  }
}
