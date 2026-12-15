// tests/ui/mock.test.mjs - checks the in-browser mock API (internal/server/static/mock) against
// the contract in docs/API.md. Plain node:test, no dependencies:  node --test tests/ui/
//
// 1. Walks the endpoint index (API.md section 12) and sends a valid request to every endpoint,
//    asserting the status and the documented top-level shape. An index entry without a shape
//    below fails the test, so a contract addition cannot slip past the mock.
// 2. Filter grammar (section 3), pagination and facets (4.3, 4.4).
// 3. The marks table of 4.5, with_stack, undo and errors; the plan reacting to marks.
// 4. Guards, jobs, no-library mode and the event stream.
import {test, describe, before, after} from "node:test";
import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
import {fileURLToPath} from "node:url";
import {dirname, join} from "node:path";
import {createMock} from "../../internal/server/static/mock/index.js";

const here = dirname(fileURLToPath(import.meta.url));
const apiDoc = readFileSync(join(here, "../../docs/API.md"), "utf8");
const H = {"X-OKPhotos": "1", "Content-Type": "application/json"};

function client(mock) {
  const call = async (method, path, body) => {
    const init = {method, headers: {...H}};
    if (body !== undefined) init.body = JSON.stringify(body);
    const res = await mock.fetch(path, init);
    const type = res.headers.get("Content-Type") || "";
    const data = type.startsWith("application/json") ? await res.json() : null;
    return {res, status: res.status, data, type};
  };
  const ok = async (method, path, body, status = 200) => {
    const r = await call(method, path, body);
    assert.equal(r.status, status, `${method} ${path}: ${r.status} ${JSON.stringify(r.data)}`);
    return r.data;
  };
  const waitJob = async (id, ms = 20000) => {
    const end = Date.now() + ms;
    for (;;) {
      const {job} = await ok("GET", `/api/jobs/${id}`);
      if (["done", "failed", "cancelled"].includes(job.state)) return job;
      if (Date.now() > end) throw new Error(`job ${id} still ${job.state}`);
      await new Promise((r) => setTimeout(r, 10));
    }
  };
  return {call, ok, waitJob};
}

// ---- 1. the endpoint index -------------------------------------------------------------------

function indexEntries() {
  const section = apiDoc.slice(apiDoc.indexOf("## 12. Endpoint index"), apiDoc.indexOf("## 13."));
  const out = [];
  for (const line of section.split("\n")) {
    if (!line.startsWith("| `")) continue;
    const cell = line.split("|")[1];
    for (const m of cell.matchAll(/`(GET|POST|PUT|DELETE) ([^`]+)`/g)) {
      if (m[2] === "/" || m[2] === "/static/*") continue;
      out.push(`${m[1]} ${m[2]}`);
    }
  }
  return out;
}

const K = (s) => s.split(",");
// Documented top-level keys (sorted on comparison), or a special kind.
const SHAPES = {
  "GET /api/status": K("app,version,api,pid,started_at,port,state_dir,cache_dir,core,library"),
  "GET /api/dev/chart": "frame",
  "GET /api/events": "sse",
  "GET /api/jobs": K("jobs"),
  "GET /api/jobs/{id}": K("job,log,log_next"),
  "POST /api/jobs/{id}/cancel": K("job"),
  "GET /api/folders": K("folders,total"),
  "POST /api/folders": K("folder,affected_assets"),
  "GET /api/assets": K("items,next,matched,total,query"),
  "GET /api/assets/{id}": K("asset"),
  "GET /api/assets/ids": K("ids,matched,total,query"),
  "POST /api/assets/batch": K("items"),
  "GET /api/assets/facets": K("matched,total,facets"),
  "POST /api/assets/marks": K("changed,assets"),
  "POST /api/assets/trash": K("assets"),
  "POST /api/assets/move": K("assets"),
  "POST /api/assets/virtual-copy": K("assets"),
  "POST /api/assets/duplicate": K("assets"),
  "GET /api/filters": K("filters"),
  "POST /api/filters": K("filter"),
  "DELETE /api/filters/{id}": K("deleted"),
  "GET /api/keywords": K("keywords"),
  "POST /api/assets/keywords": K("keywords,assets"),
  "GET /api/collections": K("collections"),
  "POST /api/collections": K("collection"),
  "POST /api/collections/{id}/assets": K("collection,added,removed"),
  "DELETE /api/collections/{id}": K("deleted"),
  "GET /img/thumb/{sha}/{rev}": "image",
  "GET /img/preview/{sha}/{rev}": "image",
  "GET /img/embedded/{sha}": "image",
  "GET /api/assets/{id}/edit": K("id,edit_rev,meta_rev,params,updated_at"),
  "PUT /api/assets/{id}/edit": K("id,edit_rev,meta_rev,params,updated_at"),
  "GET /api/assets/{id}/edit/history": K("items"),
  "POST /api/develop/prefetch": "no_content",
  "POST /api/develop/open": K("session,id,sha,edit_rev,params,defaults,size,full,base,capabilities"),
  "POST /api/develop/close": K("closed"),
  "POST /api/develop/render": "frame",
  "POST /api/develop/histogram": K("seq,bins,pixels,r,g,b,luma"),
  "POST /api/develop/wb-pick": K("wb,reason"),
  "POST /api/edits/paste": K("updated,skipped"),
  "GET /api/presets": K("presets"),
  "POST /api/presets": K("preset"),
  "DELETE /api/presets/{id}": K("deleted"),
  "GET /api/export/presets": K("presets"),
  "POST /api/export/presets": K("preset"),
  "DELETE /api/export/presets/{id}": K("deleted"),
  "GET /api/export/gpu": K("available"),
  "POST /api/export": {status: 202, keys: K("job_id")},
  "GET /api/fs/list": K("path,parent,in_root,entries,truncated"),
  "GET /api/import/sources": K("sources"),
  "POST /api/import/scan": {status: 202, keys: K("scan_id,job_id")},
  "GET /api/import/scan/{scan_id}": K("scan_id,state,source,dest_folder,in_root,counts,ignored,bytes,space,folders"),
  "GET /api/import/scan/{scan_id}/items": K("items,next"),
  "GET /img/scan/{scan_id}/{index}": "image",
  "POST /api/import": {status: 202, keys: K("job_id,import_id")},
  "POST /api/import/in-place": {status: 202, keys: K("job_id")},
  "GET /api/storage/roots": K("library_id,roots"),
  "PUT /api/storage/roots": K("library_id,roots,probe_jobs"),
  "POST /api/storage/roots/probe": {status: 202, keys: K("job_id")},
  "GET /api/storage/plan": K("plan_id,kind,computed_at,policy,groups,totals,roots,in_flight"),
  "GET /api/storage/plan/items": K("items,next"),
  "POST /api/storage/apply": {status: 202, keys: K("job_id,batch_id")},
  "GET /api/storage/ops": K("items,next,counts"),
  "POST /api/storage/ops/retry": K("retried"),
  "GET /api/storage/cache": K("kinds,inbox,disks"),
  "POST /api/storage/cache/evict": K("freed_bytes,by_kind"),
  "GET /api/storage/temp": K("effective_path,configured_path,default_path,source,override_env,override_flag,overridden,restart_required,writable,fallback_reason,free_bytes,total_bytes,scope"),
  "PUT /api/storage/temp": K("effective_path,configured_path,default_path,source,override_env,override_flag,overridden,restart_required,writable,fallback_reason,free_bytes,total_bytes,scope"),
  "POST /api/storage/verify": {status: 202, keys: K("job_id")},
  "POST /api/storage/trash/empty": {status: 202, keys: K("job_id")},
  "POST /api/storage/rebuild": {status: 202, keys: K("job_id")},
  "POST /api/storage/rebuild/install": {status: 404, keys: K("error,message")},
  "POST /api/storage/previews/build": {status: 202, keys: K("job_id")},
  "POST /api/storage/previews/warm": K("ok"),
  "GET /api/backup": K("state,error,root,schedule,retention,last,last_attempt_at,next_at,snapshots"),
  "POST /api/backup/run": {status: 202, keys: K("job_id")},
  "POST /api/backup/restore": {status: 202, keys: K("job_id")},
  "GET /api/backup/snapshots": K("root,library_id,snapshots"),
  "GET /api/settings": K("apply,auto_demote,verify,transfers_per_root,watchdog_seconds,cache,backup,deep_verify"),
  "PUT /api/settings": K("apply,auto_demote,verify,transfers_per_root,watchdog_seconds,cache,backup,deep_verify"),
};

const ASSET_SUMMARY = K("id,sha,kind,name,folder_id,size,captured_at,imported_at,model,lens,iso,shutter,aperture,focal,width,height,orientation,rating,flag,label,damaged,tier,want_tier,local,pending,edited,edit_rev,meta_rev,stack,embedded,develop,trashed_at");
const ASSET_DETAIL = [...ASSET_SUMMARY, ...K("folder,make,captured_offset,stored_path,want_path,stored_verified_at,sidecar_rev_stored,source_path,import_id,keywords,collections,stack_members")];
const JOB_KEYS = K("id,kind,state,progress,created_at,started_at,finished_at,error,result,refs");
const sorted = (a) => [...a].sort();

describe("endpoint index (API.md section 12)", () => {
  let mock;
  let api;
  const ctx = {};
  before(async () => {
    mock = await createMock({speed: 50});
    api = client(mock);
    const lib = mock.control.state.lib;
    // A developable RAW in the working tier, not stacked, not trashed, with an embedded preview.
    for (let i = 0; i < lib.n; i++) {
      if (lib.kind[i] === 0 && !lib.stack[i] && !lib.trashed[i] && !lib.damaged[i] && !lib.unsupported[i] && lib.tier[i] === 0) {
        ctx.asset = (await api.ok("GET", `/api/assets/${i + 1}`)).asset;
        break;
      }
    }
    ctx.folder = (await api.ok("GET", "/api/folders")).folders.find((f) => f.count > 0);
    ctx.filterDel = (await api.ok("POST", "/api/filters", {name: "To delete", query: "flag=reject"})).filter.id;
    ctx.collection = (await api.ok("POST", "/api/collections", {name: "Test set"})).collection.id;
    ctx.collectionDel = (await api.ok("POST", "/api/collections", {name: "To delete"})).collection.id;
    ctx.presetDel = (await api.ok("POST", "/api/presets", {name: "To delete", groups: ["tone"], params: {v: 1, exposure: 1}})).preset.id;
    ctx.exportPresetDel = (await api.ok("POST", "/api/export/presets", {name: "To delete", ask_dest: true, format: "jpeg"})).preset.id;
    ctx.session = (await api.ok("POST", "/api/develop/open", {id: ctx.asset.id})).session;
    const scan = await api.ok("POST", "/api/import/scan", {source: "/media/mock/CARD", dest_folder: "2026/2026-12 Card test"}, 202);
    ctx.scan = scan.scan_id;
    await api.waitJob(scan.job_id);
    // configure the optional previews root so /api/storage/previews/* endpoints can be exercised
    const rootsSet = await api.ok("PUT", "/api/storage/roots", {
      working: "/mnt/mock/photos",
      picked: "/mnt/mock/photos-picked",
      backup: "/mnt/mock/okphotos-backup",
      previews: "/mnt/mock/okphotos-previews",
      create_markers: true,
    });
    for (const pj of rootsSet.probe_jobs) await api.waitJob(pj.job_id);
    // a long export to cancel
    const ids = (await api.ok("GET", "/api/assets/ids?kind=raw")).ids.slice(0, 3000);
    ctx.exportJob = (await api.ok("POST", "/api/export", {ids, dest: "/home/mock/Pictures/out"}, 202)).job_id;
  });
  after(() => mock.control.dispose());

  test("every index entry has a documented shape", () => {
    const entries = indexEntries();
    assert.ok(entries.length >= 60, `index parsed: ${entries.length} entries`);
    const missing = entries.filter((e) => !(e in SHAPES));
    assert.deepEqual(missing, [], "index entries without a shape in this test");
    const stale = Object.keys(SHAPES).filter((e) => !entries.includes(e));
    assert.deepEqual(stale, [], "shapes for endpoints that are not in the index");
  });

  // One valid request per endpoint: [method, path, body]
  const request = (entry) => {
    const a = ctx.asset;
    switch (entry) {
      case "GET /api/jobs/{id}": return ["GET", `/api/jobs/${ctx.exportJob}`];
      case "POST /api/jobs/{id}/cancel": return ["POST", `/api/jobs/${ctx.exportJob}/cancel`, {}];
      case "POST /api/folders": return ["POST", "/api/folders", {op: "create", parent_id: null, name: "Index test"}];
      case "GET /api/assets": return ["GET", "/api/assets?rating=ge:2&flag=pick,none&sort=name:desc&limit=50"];
      case "GET /api/assets/{id}": return ["GET", `/api/assets/${a.id}`];
      case "GET /api/assets/ids": return ["GET", `/api/assets/ids?folder=${ctx.folder.id}`];
      case "POST /api/assets/batch": return ["POST", "/api/assets/batch", {ids: [a.id, 1, 2]}];
      case "GET /api/assets/facets": return ["GET", "/api/assets/facets?rating=ge:1"];
      case "POST /api/assets/marks": return ["POST", "/api/assets/marks", {ids: [a.id], label: "red"}];
      case "POST /api/assets/trash": return ["POST", "/api/assets/trash", {ids: [2], trashed: true}];
      case "POST /api/assets/move": return ["POST", "/api/assets/move", {ids: [3], folder_id: ctx.folder.id}];
      case "POST /api/assets/virtual-copy": return ["POST", "/api/assets/virtual-copy", {ids: [a.id]}];
      case "POST /api/assets/duplicate": return ["POST", "/api/assets/duplicate", {ids: [a.id]}];
      case "POST /api/filters": return ["POST", "/api/filters", {name: "Index test", query: "rating=ge:4&sort=name"}];
      case "DELETE /api/filters/{id}": return ["DELETE", `/api/filters/${ctx.filterDel}`];
      case "POST /api/assets/keywords": return ["POST", "/api/assets/keywords", {ids: [a.id], add: ["index-test"]}];
      case "POST /api/collections": return ["POST", "/api/collections", {name: "Index test"}];
      case "POST /api/collections/{id}/assets": return ["POST", `/api/collections/${ctx.collection}/assets`, {add: [a.id]}];
      case "DELETE /api/collections/{id}": return ["DELETE", `/api/collections/${ctx.collectionDel}`];
      case "GET /img/thumb/{sha}/{rev}": return ["GET", `/img/thumb/${a.sha}/${a.edit_rev}`];
      case "GET /img/preview/{sha}/{rev}": return ["GET", `/img/preview/${a.sha}/${a.edit_rev}`];
      case "GET /img/embedded/{sha}": return ["GET", `/img/embedded/${a.sha}`];
      case "GET /api/assets/{id}/edit": return ["GET", `/api/assets/${a.id}/edit`];
      case "PUT /api/assets/{id}/edit": return ["PUT", `/api/assets/${a.id}/edit`, {params: {v: 1, exposure: 0.5}, label: "Exposure"}];
      case "GET /api/assets/{id}/edit/history": return ["GET", `/api/assets/${a.id}/edit/history`];
      case "POST /api/develop/prefetch": return ["POST", "/api/develop/prefetch", {asset_ids: [a.id, a.id + 1]}];
      case "POST /api/develop/open": return ["POST", "/api/develop/open", {id: a.id}];
      case "POST /api/develop/close": return ["POST", "/api/develop/close", {session: "s_unknown"}];
      case "POST /api/develop/render": return ["POST", "/api/develop/render", {session: ctx.session, seq: 1, params: null,
        view: {x: 0, y: 0, w: 1, h: 1, out_w: 64, out_h: 43}, fmt: "rgba8"}];
      case "POST /api/develop/histogram": return ["POST", "/api/develop/histogram", {session: ctx.session, seq: 1, params: {v: 1, exposure: 1}}];
      case "POST /api/develop/wb-pick": return ["POST", "/api/develop/wb-pick", {session: ctx.session, params: null, x: 0.5, y: 0.4}];
      case "POST /api/edits/paste": return ["POST", "/api/edits/paste", {from: a.id, to: [a.id + 1, a.id + 2], groups: ["tone"]}];
      case "POST /api/presets": return ["POST", "/api/presets", {name: "Index test", groups: ["color"], params: {v: 1, saturation: 20}}];
      case "DELETE /api/presets/{id}": return ["DELETE", `/api/presets/${ctx.presetDel}`];
      case "POST /api/export/presets": return ["POST", "/api/export/presets", {name: "Index export", ask_dest: true, format: "jpeg", quality: 85, naming: {template: "{date}_{seq}", seq_start: 1, seq_pad: 3}}];
      case "DELETE /api/export/presets/{id}": return ["DELETE", `/api/export/presets/${ctx.exportPresetDel}`];
      case "POST /api/export": return ["POST", "/api/export", {filter: "rating=eq:5&kind=raw", dest: "/home/mock/Pictures/export", format: "jpeg"}];
      case "GET /api/fs/list": return ["GET", "/api/fs/list?path=/media/mock/CARD/DCIM/100MOCK&files=1"];
      case "POST /api/import/scan": return ["POST", "/api/import/scan", {source: "/media/mock/ARCHIVE", dest_folder: "Archive"}];
      case "GET /api/import/scan/{scan_id}": return ["GET", `/api/import/scan/${ctx.scan}`];
      case "GET /api/import/scan/{scan_id}/items": return ["GET", `/api/import/scan/${ctx.scan}/items?status=new,collision&limit=10`];
      case "GET /img/scan/{scan_id}/{index}": return ["GET", `/img/scan/${ctx.scan}/0`];
      case "POST /api/import": return ["POST", "/api/import", {scan_id: ctx.scan, exclude: ["DCIM/101MOCK/"]}];
      case "POST /api/import/in-place": return ["POST", "/api/import/in-place", {folder: "", tier: "working"}];
      case "PUT /api/storage/roots": return ["PUT", "/api/storage/roots", {working: "/mnt/mock/photos", picked: "/mnt/mock/photos-picked", backup: "/mnt/mock/okphotos-backup", previews: "/mnt/mock/okphotos-previews"}];
      case "POST /api/storage/roots/probe": return ["POST", "/api/storage/roots/probe", {role: "picked"}];
      case "GET /api/storage/plan/items": return ["GET", `/api/storage/plan/items?plan_id=${ctx.planId}&kind=promote&limit=5`];
      case "POST /api/storage/apply": return ["POST", "/api/storage/apply", {plan_id: ctx.planId}];
      case "POST /api/storage/ops/retry": return ["POST", "/api/storage/ops/retry", {all_failed: true}];
      case "POST /api/storage/cache/evict": return ["POST", "/api/storage/cache/evict", {kinds: ["previews"], target_bytes: 1000000000}];
      case "PUT /api/storage/temp": return ["PUT", "/api/storage/temp", {path: "/tmp"}];
      case "POST /api/storage/verify": return ["POST", "/api/storage/verify", {depth: "quick"}];
      case "POST /api/storage/trash/empty": return ["POST", "/api/storage/trash/empty", {confirm: true}];
      case "POST /api/storage/rebuild": return ["POST", "/api/storage/rebuild", {}];
      case "POST /api/storage/rebuild/install": return ["POST", "/api/storage/rebuild/install", {rebuild_id: "rb_none"}];
      case "POST /api/storage/previews/build": return ["POST", "/api/storage/previews/build", {}];
      case "POST /api/storage/previews/warm": return ["POST", "/api/storage/previews/warm", {ids: [a.id, a.id + 1]}];
      case "POST /api/backup/run": return ["POST", "/api/backup/run", {}];
      case "POST /api/backup/restore": return ["POST", "/api/backup/restore", {snapshot: null, replace: true}];
      case "PUT /api/settings": return ["PUT", "/api/settings", {apply: {policy: "idle"}, backup: {retention: {daily: 9}}}];
      default: {
        const [method, path] = entry.split(" ");
        return [method, path];
      }
    }
  };

  test("every endpoint answers with its documented top-level shape", async () => {
    for (const entry of indexEntries()) {
      if (entry === "GET /api/storage/plan/items" || entry === "POST /api/storage/apply") {
        ctx.planId = (await api.ok("GET", "/api/storage/plan")).plan_id;
      }
      if (entry === "POST /api/backup/restore") {
        // restore starts a quick verify; let the earlier exclusive jobs end first
        for (let active; (active = (await api.ok("GET", "/api/jobs?state=queued,running")).jobs).length;) {
      for (const j of active) await api.waitJob(j.id);
    }
      }
      const [method, path, body] = request(entry);
      const shape = SHAPES[entry];
      const r = await api.call(method, path, body);
      if (shape === "image") {
        assert.equal(r.status, 200, `${entry}: ${r.status} ${JSON.stringify(r.data)}`);
        assert.match(r.type, /^image\//, entry);
        assert.ok((await r.res.arrayBuffer()).byteLength > 0, entry);
        continue;
      }
      if (shape === "frame") {
        assert.equal(r.status, 200, `${entry}: ${r.status} ${JSON.stringify(r.data)}`);
        assert.equal(r.type, "application/octet-stream", entry);
        const w = Number(r.res.headers.get("X-OKPhotos-Width"));
        const h = Number(r.res.headers.get("X-OKPhotos-Height"));
        assert.equal(r.res.headers.get("X-OKPhotos-Format"), "rgba8", entry);
        assert.equal((await r.res.arrayBuffer()).byteLength, w * h * 4, entry);
        if (entry.startsWith("POST")) {
          assert.equal(r.res.headers.get("X-OKPhotos-Seq"), "1");
          assert.match(r.res.headers.get("X-OKPhotos-Scale"), /^[1248]$/);
        }
        continue;
      }
      if (shape === "sse") {
        assert.equal(r.status, 200, entry);
        assert.equal(r.type, "text/event-stream", entry);
        const reader = r.res.body.getReader();
        const {value} = await reader.read();
        const text = new TextDecoder().decode(value);
        assert.match(text, /^id: \d+\nevent: hello\ndata: \{/, entry);
        const hello = JSON.parse(text.split("\ndata: ")[1]);
        assert.deepEqual(sorted(Object.keys(hello)), sorted(K("api,server_time,status,jobs")));
        await reader.cancel();
        continue;
      }
      if (shape === "no_content") {
        assert.equal(r.status, 204, `${entry}: ${r.status} ${JSON.stringify(r.data)}`);
        assert.equal((await r.res.arrayBuffer()).byteLength, 0, entry);
        continue;
      }
      const want = Array.isArray(shape) ? {status: 200, keys: shape} : shape;
      assert.equal(r.status, want.status, `${entry}: ${r.status} ${JSON.stringify(r.data)?.slice(0, 300)}`);
      const keys = Object.keys(r.data).filter((k) => !(entry === "GET /api/assets/ids" && k === "truncated"));
      assert.deepEqual(sorted(keys), sorted(want.keys), entry);
      // a closer look at the nested objects that the UI relies on
      if (entry === "GET /api/assets") for (const it of r.data.items) assert.deepEqual(sorted(Object.keys(it)), sorted(ASSET_SUMMARY));
      if (entry === "GET /api/assets/{id}") assert.deepEqual(sorted(Object.keys(r.data.asset)), sorted(ASSET_DETAIL));
      if (entry === "GET /api/jobs") for (const j of r.data.jobs) assert.deepEqual(sorted(Object.keys(j)), sorted(JOB_KEYS));
      if (entry === "GET /api/storage/plan") assert.deepEqual(r.data.groups.map((g) => g.kind), K("promote,demote,move,sidecar_put,trash"));
      if (entry === "GET /api/storage/cache") assert.deepEqual(r.data.kinds.map((k) => k.kind), K("thumbs,previews,embedded,originals,proxies"));
      if (entry === "GET /api/storage/roots") assert.deepEqual(r.data.roots.map((x) => x.role), K("working,picked,backup,previews"));
      if (entry === "POST /api/storage/previews/build") assert.ok(typeof r.data.job_id === "string" && r.data.job_id.length > 0);
      if (entry === "POST /api/storage/previews/warm") assert.equal(r.data.ok, true);
      if (entry === "POST /api/develop/histogram") for (const c of ["r", "g", "b", "luma"]) assert.equal(r.data[c].length, 256);
    }
  });

  test("job results have the documented shapes", async () => {
    for (let active; (active = (await api.ok("GET", "/api/jobs?state=queued,running")).jobs).length;) {
      for (const j of active) await api.waitJob(j.id);
    }
    const res = async (path, body, keys) => {
      const {job_id: id} = await api.ok("POST", path, body, 202);
      const job = await api.waitJob(id);
      assert.equal(job.state, "done", `${path}: ${JSON.stringify(job.error)}`);
      assert.deepEqual(sorted(Object.keys(job.result)), sorted(keys), path);
      return job.result;
    };
    await res("/api/backup/run", {}, K("snapshot,pruned"));
    const v = await res("/api/storage/verify", {depth: "deep"}, K("depth,checked,bytes_hashed,findings,plan_id,complete"));
    const rep = await api.ok("GET", `/api/storage/plan?plan_id=${v.plan_id}`);
    assert.equal(rep.kind, "repair");
    assert.deepEqual(rep.groups.map((g) => g.kind), K("restore,adopt,forget,remove_part,release_duplicate"));
    assert.equal(rep.groups.find((g) => g.kind === "forget").held, true);
    await res("/api/storage/apply", {plan_id: v.plan_id}, K("batch_id,ops,done,failed,blocked,skipped,retrying,bytes,by_kind"));
    await res("/api/export", {ids: [ctx.asset.id], dest: "/home/mock/x"}, K("dest,exported,skipped,failed,files"));
    await res("/api/storage/roots/probe", {role: "working"}, K("path,role,at,ok,steps,write_mbps,read_mbps,free_bytes_hint"));
    const pb = await res("/api/storage/previews/build", {}, K("total,processed,ensured,skipped,failed"));
    assert.ok(pb.total > 0);
    assert.equal(pb.processed, pb.total);
    assert.equal(pb.ensured + pb.skipped + pb.failed, pb.processed);
    // warm validation and safe no-op when previews root is offline
    assert.deepEqual(await api.ok("POST", "/api/storage/previews/warm", {ids: []}), {ok: true});
    for (const bad of [{}, {ids: null}, {ids: [0]}, {ids: [-1]}, {ids: ["1"]}, {ids: [1], extra: true},
      {ids: Array.from({length: 65}, (_, i) => i + 1)}]) {
      const r = await api.call("POST", "/api/storage/previews/warm", bad);
      assert.equal(r.status, 400, JSON.stringify(bad));
      assert.equal(r.data.error, "bad_request", JSON.stringify(bad));
    }
    mock.control.setRootState("previews", "offline");
    assert.deepEqual(await api.ok("POST", "/api/storage/previews/warm", {ids: [ctx.asset.id]}), {ok: true});
    const buildOff = await api.call("POST", "/api/storage/previews/build", {});
    assert.equal(buildOff.status, 503);
    assert.equal(buildOff.data.error, "root_offline");
    mock.control.setRootState("previews", "online");
    const scan = await api.ok("POST", "/api/import/scan", {source: "/home/mock/Pictures", dest_folder: "Home pictures"}, 202);
    await api.waitJob(scan.job_id);
    const imp = await res("/api/import", {scan_id: scan.scan_id}, K("import_id,dest_folder_id,imported,duplicates,excluded,damaged,collisions,failed"));
    assert.ok(imp.imported > 0);
    // a second scan of the same directory finds nothing new
    const again = await api.ok("POST", "/api/import/scan", {source: "/home/mock/Pictures", dest_folder: "Home pictures"}, 202);
    await api.waitJob(again.job_id);
    const s2 = await api.ok("GET", `/api/import/scan/${again.scan_id}`);
    assert.equal(s2.counts.new, 0);
    assert.equal(s2.counts.duplicate, imp.imported);
    const {items} = await api.ok("GET", `/api/import/scan/${again.scan_id}/items?status=duplicate`);
    await api.ok("POST", "/api/assets/trash", {ids: [items[0].duplicate_of], trashed: true});
    const retry = await api.ok("POST", "/api/import/scan", {source: "/home/mock/Pictures", dest_folder: "Home pictures"}, 202);
    await api.waitJob(retry.job_id);
    const s3 = await api.ok("GET", `/api/import/scan/${retry.scan_id}`);
    assert.equal(s3.counts.duplicate, imp.imported - 1);
    assert.equal(s3.counts.collision, 1);
  });
});

// ---- 2. filters ------------------------------------------------------------------------------

describe("filters (API.md section 3)", () => {
  let mock;
  let api;
  before(async () => { mock = await createMock({speed: 50}); api = client(mock); });
  after(() => mock.control.dispose());

  test("every violation is bad_filter naming the parameter", async () => {
    const long = "x".repeat(201);
    const cases = [
      ["rating=gt:3", "rating"], ["rating=eq:6", "rating"], ["rating=eq:1&rating=eq:2", "rating"], ["flag=", "flag"],
      ["flag=maybe", "flag"], ["flag=Pick", "flag"], ["label=pink", "label"], ["tier=cloud", "tier"], ["pending=2", "pending"],
      ["kind=raw,foo", "kind"], ["edited=yes", "edited"], ["damaged=", "damaged"], ["from=2026-02-30", "from"],
      ["from=2026-13-01", "from"], ["from=26-01-01", "from"], ["from=2026-03-02&to=2026-03-01", "to"], ["iso=..", "iso"],
      ["iso=5..1", "iso"], ["iso=-1..", "iso"], ["iso=1.5", "iso"], ["focal=1.2345", "focal"], ["aperture=abc", "aperture"],
      ["keyword=999", "keyword"], ["collection=999", "collection"], ["folder=99999", "folder"], ["folder=abc", "folder"],
      [`q=${long}`, "q"], ["sort=size", "sort"], ["sort=name:up", "sort"], ["camera=A\\x", "camera"], ["stacks=all", "stacks"],
      ["recursive=2", "recursive"], ["trashed=yes", "trashed"], ["sort=name&sort=rating", "sort"],
    ];
    for (const [q, param] of cases) {
      for (const ep of ["/api/assets", "/api/assets/ids", "/api/assets/facets"]) {
        const r = await api.call("GET", `${ep}?${q}`);
        assert.equal(r.status, 400, `${ep}?${q}`);
        assert.equal(r.data.error, "bad_filter", `${ep}?${q}`);
        assert.equal(r.data.param, param, `${ep}?${q}`);
        assert.ok(r.data.message.length > 10);
      }
    }
    const r = await api.call("GET", "/api/assets?nope=1");
    assert.equal(r.data.error, "bad_request");
    assert.equal(r.data.param, "nope");
    for (const [q, param] of [["limit=0", "limit"], ["limit=1001", "limit"], ["after=garbage", "after"]]) {
      const x = await api.call("GET", `/api/assets?${q}`);
      assert.equal(x.data.error, "bad_request", q);
      assert.equal(x.data.param, param, q);
    }
    const sf = await api.call("POST", "/api/filters", {name: "x", query: "?rating=ge:2"});
    assert.equal(sf.data.error, "bad_filter");
  });

  test("canonical form (3.4)", async () => {
    const canon = async (q) => (await api.ok("GET", `/api/assets/ids?${q}`)).query;
    assert.equal(await canon("sort=name&flag=none,pick&rating=ge:3"), "rating=ge:3&flag=pick,none&sort=name:asc");
    assert.equal(await canon("flag=none&flag=pick&flag=none"), "flag=pick,none");
    assert.equal(await canon("stacks=collapse&trashed=0&sort=captured_at:asc&q=+++&recursive=1"), "");
    assert.equal(await canon("folder=2&recursive=1&label=none,red"), "folder=2&recursive=1&label=red,none");
    assert.equal(await canon("camera=LEICA Q2,ILCE-7M4&kind=raw"), "camera=ILCE-7M4,LEICA+Q2&kind=raw");
    assert.equal(await canon("iso=1600..&focal=..35&aperture=2.8"), "iso=1600..&focal=..35&aperture=2.8");
    assert.equal(await canon("to=2026-01-31&from=2026-01-01"), "from=2026-01-01&to=2026-01-31");
    assert.equal(await canon("keyword=3,1"), "keyword=1,3");
    // equal canonical forms select the same assets in the same order
    const a = await api.ok("GET", "/api/assets/ids?flag=none,pick&rating=ge:3");
    const b = await api.ok("GET", "/api/assets/ids?rating=ge:3&flag=pick&flag=none");
    assert.equal(a.query, b.query);
    assert.deepEqual(a.ids, b.ids);
    // escaped comma in camera
    const c = await api.ok("GET", "/api/assets/ids?camera=" + encodeURIComponent("A\\,B,LEICA Q2"));
    assert.ok(c.query.includes("A%5C,B"));
    const back = await api.ok("GET", `/api/assets/ids?${c.query}`);
    assert.equal(back.query, c.query);
  });

  test("matching: q, camera '', ranges, dates, stacks, trashed", async () => {
    const lib = mock.control.state.lib;
    const one = await api.ok("GET", "/api/assets?limit=1&sort=name:asc");
    const name = one.items[0].name;
    const byName = await api.ok("GET", `/api/assets/ids?q=${encodeURIComponent(name.toLowerCase())}`);
    assert.ok(byName.ids.includes(one.items[0].id));
    const folder = (await api.ok("GET", "/api/folders")).folders.find((f) => f.path.includes(" "));
    const byFolder = await api.ok("GET", `/api/assets/ids?q=${encodeURIComponent(folder.path.toUpperCase())}&stacks=expand`);
    assert.equal(byFolder.matched, folder.count_recursive);
    const noModel = await api.ok("GET", "/api/assets?camera=&limit=1000");
    assert.ok(noModel.matched > 0);
    for (const it of noModel.items) assert.equal(it.model, "");
    const iso = await api.ok("GET", "/api/assets?iso=1600..3200&limit=1000");
    for (const it of iso.items) assert.ok(it.iso >= 1600 && it.iso <= 3200);
    const day = await api.ok("GET", "/api/assets?from=2024-05-01&to=2024-05-31&limit=1000");
    for (const it of day.items) assert.ok(it.captured_at >= "2024-05-01" && it.captured_at < "2024-06-01");
    const collapsed = await api.ok("GET", "/api/assets/ids?kind=jpeg");
    const expanded = await api.ok("GET", "/api/assets/ids?kind=jpeg&stacks=expand");
    assert.ok(expanded.matched > collapsed.matched, "stack members appear with stacks=expand");
    const trash = await api.ok("GET", "/api/assets?trashed=1&limit=1000");
    assert.ok(trash.items.length > 0);
    for (const it of trash.items) assert.ok(it.trashed_at);
    const asc = (await api.ok("GET", "/api/assets/ids?sort=name:asc&folder=3")).ids;
    const desc = (await api.ok("GET", "/api/assets/ids?sort=name:desc&folder=3")).ids;
    assert.deepEqual(desc, [...asc].reverse());
    const cap = await api.ok("GET", "/api/assets?sort=captured_at:asc&limit=3");
    assert.equal(cap.items[0].captured_at, null, "null capture times first in asc");
    void lib;
  });

  test("keyset pagination walks exactly the ids", async () => {
    const q = "rating=ge:2&sort=rating:desc";
    const all = await api.ok("GET", `/api/assets/ids?${q}`);
    const walked = [];
    let page = await api.ok("GET", `/api/assets?${q}&limit=1000`);
    assert.equal(page.matched, all.matched);
    for (;;) {
      walked.push(...page.items.map((x) => x.id));
      if (!page.next) break;
      page = await api.ok("GET", `/api/assets?${q}&limit=1000&after=${encodeURIComponent(page.next)}`);
      assert.equal(page.matched, null);
      assert.equal(page.total, null);
    }
    assert.deepEqual(walked, all.ids);
    const first = await api.ok("GET", `/api/assets?${q}&limit=5`);
    const bad = await api.call("GET", `/api/assets?rating=ge:3&after=${encodeURIComponent(first.next)}`);
    assert.equal(bad.data.param, "after", "a cursor is bound to its filter");
  });

  test("facets ignore their own parameter", async () => {
    const f = await api.ok("GET", "/api/assets/facets?rating=ge:3&flag=pick&camera=LEICA Q2");
    const noRating = await api.ok("GET", "/api/assets/ids?flag=pick&camera=LEICA Q2");
    const sum = (o) => Object.values(o).reduce((s, v) => s + v, 0);
    assert.equal(sum(f.facets.rating), noRating.matched);
    const noFlag = await api.ok("GET", "/api/assets/ids?rating=ge:3&camera=LEICA Q2");
    assert.equal(sum(f.facets.flag), noFlag.matched);
    const noCam = await api.ok("GET", "/api/assets/ids?rating=ge:3&flag=pick");
    assert.equal(f.facets.camera.reduce((s, x) => s + x.count, 0), noCam.matched);
    const exact = await api.ok("GET", "/api/assets/ids?rating=ge:3&flag=pick&camera=LEICA Q2");
    assert.equal(f.matched, exact.matched);
    assert.deepEqual(Object.keys(f.facets.label), K("none,red,yellow,green,blue,purple"));
    assert.deepEqual(Object.keys(f.facets.flag), K("pick,none,reject"));
    const dates = (await api.ok("GET", "/api/assets/facets?fields=date,iso")).facets;
    assert.deepEqual(Object.keys(dates), ["date", "iso"]);
    assert.equal(dates.date[0].value, null, "no capture time first");
    for (let k = 2; k < dates.date.length; k++) assert.ok(dates.date[k - 1].value < dates.date[k].value);
    const bad = await api.call("GET", "/api/assets/facets?fields=bogus");
    assert.equal(bad.data.param, "fields");
  });

  test("timing on 100,000 assets", async () => {
    let t = performance.now();
    await api.ok("GET", "/api/assets?rating=ge:2&flag=pick&sort=name:asc");
    const page = performance.now() - t;
    t = performance.now();
    await api.ok("GET", "/api/assets/facets?rating=ge:2&flag=pick");
    const fac = performance.now() - t;
    t = performance.now();
    await api.ok("GET", "/api/assets/ids?q=harbour");
    const ids = performance.now() - t;
    console.log(`# mock timing: filter page ${page.toFixed(1)} ms, facets ${fac.toFixed(1)} ms, ids ${ids.toFixed(1)} ms`);
    assert.ok(page < 500 && fac < 1000);
  });
});

// ---- 3. marks and plan -----------------------------------------------------------------------

describe("marks (API.md 4.5) and the plan", () => {
  let mock;
  let api;
  let lib;
  before(async () => { mock = await createMock({assets: 20000, speed: 50}); api = client(mock); lib = mock.control.state.lib; });
  after(() => mock.control.dispose());

  // A fresh asset in the working tier with the given marks, not stacked, not damaged.
  const used = new Set();
  const fresh = ({rating = 0, flag = "none", tier = 0} = {}) => {
    for (let i = 0; i < lib.n; i++) {
      if (used.has(i) || lib.stack[i] || lib.damaged[i] || lib.trashed[i] || lib.tier[i] !== 0 || lib.liveOps.has(i + 1) || lib.movedFrom.has(i + 1)) continue;
      used.add(i);
      lib.rating[i] = rating;
      lib.flag[i] = ["none", "pick", "reject"].indexOf(flag);
      lib.tier[i] = tier;
      lib.sidecarRev[i] = lib.metaRev[i];
      return i + 1;
    }
    throw new Error("no asset left");
  };
  const marks = (body) => api.ok("POST", "/api/assets/marks", body);
  const check = (a, rating, flag, want) => {
    assert.equal(a.rating, rating);
    assert.equal(a.flag, flag);
    assert.equal(a.want_tier, want);
  };

  test("every row of the 4.5 table", async () => {
    // Press 3, then 0, then U (after the promotion was applied)
    const id = fresh();
    let r = await marks({ids: [id], rating: 3});
    check(r.assets[0], 3, "pick", "picked");
    assert.deepEqual(r.assets[0].pending, {kind: "promote", state: "planned", op_id: null});
    assert.deepEqual(r.assets[0].prev, {rating: 0, flag: "none", label: "none"});
    r = await marks({ids: [id], rating: 0});
    check(r.assets[0], 0, "pick", "picked");
    lib.tier[id - 1] = 1; // the promotion was applied
    r = await marks({ids: [id], flag: "none"});
    check(r.assets[0], 0, "none", "working");
    assert.deepEqual(r.assets[0].pending, {kind: "demote", state: "held", op_id: null});
    // Press P with no stars
    r = await marks({ids: [fresh()], flag: "pick"});
    check(r.assets[0], 0, "pick", "picked");
    assert.equal(r.assets[0].pending.kind, "promote");
    // Press 4 on a rejected photo
    r = await marks({ids: [fresh({flag: "reject"})], rating: 4});
    check(r.assets[0], 4, "pick", "picked");
    // Press 3, then U, before any apply
    const b = fresh();
    await marks({ids: [b], rating: 3});
    r = await marks({ids: [b], flag: "none"});
    check(r.assets[0], 3, "none", "working");
    assert.ok(!["promote", "demote"].includes(r.assets[0].pending?.kind), "nothing to move between tiers");
    // Undo of the first row
    const c = fresh();
    const first = await marks({ids: [c], rating: 3});
    r = await marks({items: [{id: c, rating: first.assets[0].prev.rating, flag: first.assets[0].prev.flag}]});
    check(r.assets[0], 0, "none", "working");
    // [ on an unpicked 4-star photo
    r = await marks({ids: [fresh({rating: 4})], rating_delta: -1});
    check(r.assets[0], 3, "none", "working");
    // ] on an unpicked 3-star photo
    r = await marks({ids: [fresh({rating: 3})], rating_delta: 1});
    check(r.assets[0], 4, "pick", "picked");
    // 2 on an unpicked 4-star photo
    r = await marks({ids: [fresh({rating: 4})], rating: 2});
    check(r.assets[0], 2, "none", "working");
  });

  test("R1 on an unchanged value, labels, delta clamping, meta_rev", async () => {
    const id = fresh({rating: 3});
    const rev = lib.metaRev[id - 1];
    let r = await marks({ids: [id], rating: 3});
    check(r.assets[0], 3, "pick", "picked");
    assert.equal(r.changed, 1);
    assert.equal(r.assets[0].meta_rev, rev + 1);
    r = await marks({ids: [id], rating: 3});
    assert.equal(r.changed, 0, "same values: unchanged");
    assert.equal(r.assets[0].meta_rev, rev + 1);
    r = await marks({ids: [id], label: "green", flag: "reject"});
    assert.equal(r.assets[0].label, "green");
    assert.equal(r.assets[0].flag, "reject");
    r = await marks({ids: [id], label: "blue"});
    assert.equal(r.assets[0].flag, "reject", "label never changes the flag");
    const top = fresh({rating: 5});
    r = await marks({ids: [top], rating_delta: 1});
    check(r.assets[0], 5, "pick", "picked");
    const zero = fresh({flag: "reject"});
    r = await marks({ids: [zero], rating_delta: -1});
    check(r.assets[0], 0, "reject", "working");
    // damaged: picked but stays in the working tier
    const dmg = [...lib.live()].find((i) => lib.damaged[i] && !lib.stack[i]) + 1;
    r = await marks({ids: [dmg], rating: 3});
    assert.equal(r.assets[0].flag, "pick");
    assert.equal(r.assets[0].want_tier, "working");
    assert.equal(r.assets[0].damaged, "truncated");
  });

  test("with_stack and the items form", async () => {
    let top = -1;
    for (let i = 0; i < lib.n; i++) if (lib.stack[i] && lib.stackTop[i] && !lib.trashed[i]) { top = i + 1; break; }
    assert.ok(top > 0);
    let r = await marks({ids: [top], rating: 4});
    assert.deepEqual(r.assets.map((a) => a.id), [top, top + 1]);
    assert.equal(r.assets[1].rating, 4);
    r = await marks({ids: [top + 1, top], flag: "reject"});
    assert.deepEqual(r.assets.map((a) => a.id), [top + 1, top], "a member reached twice is changed once");
    r = await marks({ids: [top], label: "purple", with_stack: false});
    assert.deepEqual(r.assets.map((a) => a.id), [top]);
    const x = await api.call("POST", "/api/assets/marks", {items: [{id: top, rating: 1}], with_stack: true});
    assert.equal(x.status, 400);
    const y = await api.call("POST", "/api/assets/marks", {items: [{id: top, rating_delta: 1}]});
    assert.equal(y.status, 400);
  });

  test("errors apply nothing", async () => {
    const id = fresh();
    const before = lib.rating[id - 1];
    let r = await api.call("POST", "/api/assets/marks", {ids: [id, 99999999], rating: 5});
    assert.equal(r.status, 404);
    assert.equal(r.data.error, "asset_not_found");
    assert.deepEqual(r.data.ids, [99999999]);
    assert.equal(lib.rating[id - 1], before);
    r = await api.call("POST", "/api/assets/marks", {ids: [id, id], rating: 5});
    assert.equal(r.status, 400);
    assert.equal(r.data.param, "ids");
    for (const body of [{ids: [id]}, {ids: [id], rating: 6}, {ids: [id], rating: 2, rating_delta: 1}, {ids: [id], flag: "maybe"},
      {ids: [id], items: [{id, rating: 1}], rating: 1}, {ids: [], rating: 1}, {ids: [id], rating: 1, extra: 1}]) {
      const e = await api.call("POST", "/api/assets/marks", body);
      assert.equal(e.status, 400, JSON.stringify(body));
      assert.equal(e.data.error, "bad_request");
      assert.ok(e.data.param);
    }
  });

  test("the plan reacts to marks", async () => {
    const plan = async () => (await api.ok("GET", "/api/storage/plan"));
    const count = (p, kind) => p.groups.find((g) => g.kind === kind).count;
    const id = fresh();
    const p0 = await plan();
    const again = await plan();
    assert.equal(p0.plan_id, again.plan_id, "the same diff gives the same id");
    await marks({ids: [id], rating: 3});
    const p1 = await plan();
    assert.equal(count(p1, "promote"), count(p0, "promote") + 1, "star: one more promotion");
    assert.notEqual(p1.plan_id, p0.plan_id);
    await marks({ids: [id], rating: 0});
    const p2 = await plan();
    assert.equal(count(p2, "promote"), count(p1, "promote"), "unstar: still picked, plan unchanged");
    const picked = fresh({rating: 2, flag: "pick", tier: 1});
    const p3 = await plan();
    await marks({ids: [picked], flag: "none"});
    const p4 = await plan();
    assert.equal(count(p4, "demote"), count(p3, "demote") + 1, "unpick: a held demotion");
    assert.equal(p4.groups.find((g) => g.kind === "demote").held, true);
    // apply without naming demote leaves it; naming it applies it
    const job = await api.ok("POST", "/api/storage/apply", {plan_id: p4.plan_id, kinds: ["demote"]}, 202);
    const done = await api.waitJob(job.job_id);
    assert.equal(done.state, "done");
    assert.equal(lib.tier[picked - 1], 0, "demoted after approval");
    const stale = await api.call("POST", "/api/storage/apply", {plan_id: p4.plan_id});
    assert.equal(stale.status, 409);
    assert.equal(stale.data.error, "plan_stale");
    assert.ok(stale.data.current_plan_id);
    const st = await api.ok("GET", "/api/status");
    const p5 = await plan();
    assert.equal(st.library.pending_ops, p5.totals.count + p5.in_flight.store + p5.in_flight.ops);
  });

  test("an offline root blocks operations; they resume online", async () => {
    const id = fresh();
    await marks({ids: [id], rating: 5});
    mock.control.setRootState("picked", "offline");
    const p = await api.ok("GET", "/api/storage/plan");
    assert.ok(p.groups.find((g) => g.kind === "promote").blocked > 0);
    const job = await api.ok("POST", "/api/storage/apply", {plan_id: p.plan_id, kinds: ["promote"]}, 202);
    const done = await api.waitJob(job.job_id);
    assert.ok(done.result.blocked > 0);
    assert.equal((await api.ok("GET", `/api/assets/${id}`)).asset.pending.state, "blocked");
    mock.control.setRootState("picked", "online");
    for (let k = 0; k < 400 && lib.tier[id - 1] !== 1; k++) await new Promise((r) => setTimeout(r, 10));
    assert.equal(lib.tier[id - 1], 1, "promoted once the root came back");
  });
});

// ---- 4. guards, jobs, events, first run --------------------------------------------------------

describe("guards, jobs, events and first run", () => {
  test("guards and request errors", async () => {
    const mock = await createMock({assets: 2000, speed: 50});
    const api = client(mock);
    let r = await mock.fetch("/api/assets/marks", {method: "POST", headers: {"Content-Type": "application/json"}, body: "{}"});
    assert.equal(r.status, 403);
    assert.equal((await r.json()).error, "header_required");
    r = await mock.fetch("/api/assets/marks", {method: "POST", headers: {"X-OKPhotos": "1", "Content-Type": "text/plain"}, body: "{}"});
    assert.equal((await r.json()).error, "unsupported_media_type");
    r = await mock.fetch("/api/assets/marks", {method: "POST", headers: H, body: "{nope"});
    assert.equal((await r.json()).error, "invalid_json");
    r = await mock.fetch("/api/assets/marks", {method: "POST", headers: H, body: "[1]"});
    assert.equal((await r.json()).error, "invalid_json");
    assert.equal((await api.call("GET", "/api/nope")).data.error, "not_found");
    assert.equal((await api.call("DELETE", "/api/status")).data.error, "method_not_allowed");
    assert.equal((await api.call("GET", "/api/folders?x=1")).data.param, "x");
    const head = await mock.fetch("/api/status", {method: "HEAD"});
    assert.equal(head.status, 200);
    const ctrl = new AbortController();
    ctrl.abort();
    await assert.rejects(mock.fetch("/api/status", {signal: ctrl.signal}), {name: "AbortError"});
    mock.control.dispose();
  });

  test("exclusive jobs, cancel, superseded renders", async () => {
    const mock = await createMock({assets: 2000, speed: 5});
    const api = client(mock);
    const a = await api.ok("POST", "/api/backup/run", {}, 202);
    const b = await api.call("POST", "/api/backup/run", {});
    assert.equal(b.status, 409);
    assert.equal(b.data.error, "job_running");
    assert.equal(b.data.job_id, a.job_id);
    const c = await api.ok("POST", `/api/jobs/${a.job_id}/cancel`, {});
    assert.equal(c.job.id, a.job_id);
    const end = await api.waitJob(a.job_id);
    assert.equal(end.state, "cancelled");
    assert.equal((await api.call("POST", `/api/jobs/${a.job_id}/cancel`)).data.error, "job_finished");
    assert.equal((await api.call("GET", "/api/jobs/j_99999")).data.error, "job_not_found");
    const detail = await api.ok("GET", `/api/jobs/${a.job_id}?log_after=1`);
    assert.ok(detail.log_next >= detail.log.length);
    // latest wins
    const lib = mock.control.state.lib;
    const id = [...lib.live()].find((i) => lib.developOf(i).ok) + 1;
    const {session} = await api.ok("POST", "/api/develop/open", {id});
    const view = {x: 0, y: 0, w: 1, h: 1, out_w: 32, out_h: 20};
    const first = api.call("POST", "/api/develop/render", {session, seq: 5, params: null, view});
    const second = api.call("POST", "/api/develop/render", {session, seq: 6, params: {v: 1, exposure: 1}, view});
    const [r1, r2] = await Promise.all([first, second]);
    assert.equal(r1.status, 409);
    assert.equal(r1.data.error, "superseded");
    assert.equal(r2.status, 200);
    assert.equal((await api.call("POST", "/api/develop/render", {session, seq: 4, params: null, view})).data.error, "superseded");
    const bp = await api.call("POST", "/api/develop/render", {session, seq: 7, params: {v: 1, exposure: 9}, view});
    assert.equal(bp.data.error, "bad_params");
    assert.equal(bp.data.field, "exposure");
    const bp2 = await api.call("PUT", `/api/assets/${id}/edit`, {params: {v: 1, wb: {kelvin: 3}}});
    assert.equal(bp2.data.field, "wb.kelvin");
    const bv = await api.call("POST", "/api/develop/render", {session, seq: 8, params: null, view: {...view, out_w: 0}});
    assert.equal(bv.data.param, "view.out_w");
    assert.equal((await api.call("POST", "/api/develop/render", {session: "s_gone", seq: 1, params: null, view})).data.error, "session_gone");
    // stored edits are canonical; base_rev conflicts
    const put = await api.ok("PUT", `/api/assets/${id}/edit`, {params: {v: 1, exposure: 0.1, wb: {mode: "daylight", temp: 7000}, contrast: 0}});
    assert.deepEqual(put.params, {v: 1, wb: {mode: "daylight", temp: 5500, tint: 0}, exposure: 0.1});
    const conflict = await api.call("PUT", `/api/assets/${id}/edit`, {params: null, base_rev: put.edit_rev - 1});
    assert.equal(conflict.data.error, "edit_conflict");
    assert.equal(conflict.data.edit_rev, put.edit_rev);
    const reset = await api.ok("PUT", `/api/assets/${id}/edit`, {params: null, base_rev: put.edit_rev});
    assert.equal(reset.params, null);
    mock.control.dispose();
  });

  test("events: hello first, then marks and plan", async () => {
    const mock = await createMock({assets: 2000, speed: 50});
    const api = client(mock);
    const seen = [];
    const es = new mock.EventSource("/api/events");
    for (const t of ["hello", "assets", "plan", "job"]) es.addEventListener(t, (e) => seen.push([t, JSON.parse(e.data), Number(e.lastEventId)]));
    await new Promise((r) => setTimeout(r, 20));
    assert.equal(es.readyState, 1);
    assert.equal(seen[0][0], "hello");
    assert.equal(seen[0][1].api, 1);
    const lib = mock.control.state.lib;
    const id = [...lib.live()].find((i) => lib.tier[i] === 0 && lib.flag[i] === 0 && !lib.stack[i] && !lib.damaged[i]) + 1;
    await api.ok("POST", "/api/assets/marks", {ids: [id], rating: 2});
    await new Promise((r) => setTimeout(r, 150));
    const assets = seen.find(([t]) => t === "assets");
    assert.deepEqual(assets[1].ids, [id]);
    assert.equal(assets[1].reason, "marks");
    assert.ok(seen.some(([t]) => t === "plan"), "a plan event follows");
    for (let k = 1; k < seen.length; k++) assert.ok(seen[k][2] > seen[k - 1][2], "ids increase");
    // a dropped stream reconnects with a new hello
    let errors = 0;
    es.onerror = () => errors++;
    mock.control.disconnectEvents(10);
    await new Promise((r) => setTimeout(r, 60));
    assert.equal(errors, 1);
    assert.equal(seen.filter(([t]) => t === "hello").length, 2);
    es.close();
    // thumbnails are blob: URLs
    const a = (await api.ok("GET", "/api/assets?kind=raw&limit=1")).items[0];
    assert.match(mock.imageURL(`/img/thumb/${a.sha}/${a.edit_rev}`), /^blob:/);
    assert.equal(mock.imageURL("/img/thumb/nothex/0"), null);
    mock.control.dispose();
  });

  test("first run: no library until the roots are set; restore on a new install", async () => {
    const mock = await createMock({library: false, speed: 50, restoreAssets: 300});
    const api = client(mock);
    const st = await api.ok("GET", "/api/status");
    assert.equal(st.library, null);
    assert.equal((await api.call("GET", "/api/assets")).data.error, "no_library");
    assert.equal((await api.call("GET", "/api/storage/plan")).data.error, "no_library");
    for (const p of ["/api/settings", "/api/storage/roots", "/api/storage/cache", "/api/import/sources", "/api/fs/list", "/api/jobs"]) {
      await api.ok("GET", p);
    }
    const cache = await api.ok("GET", "/api/storage/cache");
    assert.ok(cache.kinds.every((k) => k.bytes === 0));
    const roots = {working: "/mnt/mock/photos", picked: "/mnt/mock/photos-picked", backup: "/mnt/mock/okphotos-backup"};
    const bad = await api.call("PUT", "/api/storage/roots", {...roots, picked: "relative/path"});
    assert.equal(bad.data.error, "root_invalid");
    assert.equal(bad.data.reason, "not_absolute");
    const overlap = await api.call("PUT", "/api/storage/roots", {...roots, picked: "/mnt/mock/photos/inner"});
    assert.ok(["root_invalid"].includes(overlap.data.error));
    const missing = await api.call("PUT", "/api/storage/roots", roots);
    assert.equal(missing.data.error, "marker_missing");
    assert.deepEqual(missing.data.roles, ["working", "picked", "backup"]);
    const snaps = await api.ok("GET", "/api/backup/snapshots?root=/mnt/nas/backup");
    assert.ok(snaps.snapshots.length > 0);
    assert.ok(snaps.snapshots.every((s) => s.state === "unverified"));
    const set = await api.ok("PUT", "/api/storage/roots", {...roots, create_markers: true});
    assert.equal(set.probe_jobs.length, 3);
    assert.match(set.library_id, /^[0-9a-f]{32}$/);
    const st2 = await api.ok("GET", "/api/status");
    assert.equal(st2.library.assets, 0);
    await api.ok("GET", "/api/folders");
    const exists = await api.call("POST", "/api/backup/restore", {root: "/mnt/nas/backup", snapshot: null});
    assert.equal(exists.data.error, "library_exists");
    mock.control.dispose();

    const fresh = await createMock({library: false, speed: 50, restoreAssets: 300});
    const api2 = client(fresh);
    const r = await api2.ok("POST", "/api/backup/restore", {root: "/mnt/nas/backup", snapshot: null}, 202);
    const job = await api2.waitJob(r.job_id);
    assert.equal(job.state, "done", JSON.stringify(job.error));
    assert.equal(job.result.assets, 300);
    const st3 = await api2.ok("GET", "/api/status");
    assert.equal(st3.library.library_id, job.result.library_id);
    fresh.control.dispose();
  });
});
