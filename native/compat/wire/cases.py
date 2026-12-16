"""The request sequence of the wire suite (README.md). Each case runs on the Go daemon, then on
the native one; the comparison happens after the whole sequence.

Case keys: id, fam (family), m (method), p (path; {T} is the side's tree, {name} a captured
value), body (JSON value; a string "$name" is a captured value with its type), h (extra headers;
None removes a default one), host (Host header), raw (bytes sent as is; {PORT}), cap
({name: dotted.path} from the response), wait (poll the 202's job to its end), cap_job,
library_id_from, derived ({class: path}: values of a random
derived identifier, normalised once an evidence case shows a new value), idle (wait until no
job is queued or running on either daemon), poll/until (repeat m/p/body, uncompared, until
the value at the poll path is reached), route (only when the router cannot tell), evidence (the id of an earlier
case this one repeats: token classes whose value changed are shown nondeterministic). sse_start/sse_stop bracket event
streams; sleep pauses. Both trees have the same layout: state/ cache/ temp/ originals/{working,
picked}/ backup/ export/ inbox/shoot/ (the generated fixture).
"""

CASES = []


def c(id, fam, m, p, body=None, **kw):
    d = {"id": id, "fam": fam, "m": m, "p": p}
    if body is not None:
        d["body"] = body
    d.update(kw)
    CASES.append(d)


def G(id, fam, p, **kw):
    c(id, fam, "GET", p, **kw)


def P(id, fam, p, body=None, **kw):
    c(id, fam, "POST", p, body if body is not None else {}, **kw)


def U(id, fam, p, body=None, **kw):
    c(id, fam, "PUT", p, body if body is not None else {}, **kw)


def D(id, fam, p, **kw):
    c(id, fam, "DELETE", p, **kw)


ROOTS = {"working": "{T}/originals/working", "picked": "{T}/originals/picked", "backup": "{T}/backup"}

# ---- 0. a fresh tree, before any library -----------------------------------------------------
CASES.append({"id": "sse.hello", "sse_start": "hello"})
CASES.append({"id": "sse.hello", "sse_stop": "hello", "settle": 1.0})

G("status.fresh", "status", "/api/status")
c("status.head", "status", "HEAD", "/api/status")
G("status.query", "status", "/api/status?x=1")
c("status.post", "status", "POST", "/api/status", {})
c("status.delete", "status", "DELETE", "/api/status")
c("status.options", "guards", "OPTIONS", "/api/status")
G("guard.host.name", "guards", "/api/status", host="example.com:{PORT}")
G("guard.host.port", "guards", "/api/status", host="127.0.0.1:1")
G("guard.host.localhost", "guards", "/api/status", host="localhost:{PORT}")
G("guard.origin.foreign", "guards", "/api/status", h={"Origin": "http://evil.example"})
G("guard.origin.same", "guards", "/api/status", h={"Origin": "http://127.0.0.1:{PORT}"})
G("guard.sfs.cross", "guards", "/api/status", h={"Sec-Fetch-Site": "cross-site"})
G("guard.sfs.same", "guards", "/api/status", h={"Sec-Fetch-Site": "same-origin"})
P("guard.header.missing", "guards", "/api/filters", {"name": "x", "query": ""}, h={"X-OKPhotos": None})
P("guard.header.wrong", "guards", "/api/filters", {"name": "x", "query": ""}, h={"X-OKPhotos": "2"})
G("guard.notfound", "guards", "/api/nope")
G("guard.notfound.root", "guards", "/nope")
G("guard.405.literal", "guards", "/api/assets/keywords")
P("guard.toolarge", "guards", "/api/filters", b'{"name":"' + b"x" * (1 << 20) + b'"}')
c("guard.raw.traversal", "guards", "GET", "/static/../go.mod",
  raw="GET /static/../go.mod HTTP/1.1\r\nHost: 127.0.0.1:{PORT}\r\nConnection: close\r\n\r\n",
  route="GET /static/{file...}")
c("guard.raw.http10", "guards", "GET", "/api/status",
  raw="GET /api/status HTTP/1.0\r\nHost: 127.0.0.1:{PORT}\r\n\r\n")

G("static.root", "static", "/")
c("static.root.head", "static", "HEAD", "/")
G("static.index", "static", "/index.html")
G("static.app", "static", "/static/app.js")
G("static.api", "static", "/static/api.js")
G("static.css", "static", "/static/components.css")
G("static.font", "static", "/static/jetbrains-mono.woff2")
G("static.txt", "static", "/static/jetbrains-mono-OFL.txt")
G("static.missing", "static", "/static/nope.js")
G("static.dir", "static", "/static/")
c("static.post", "static", "POST", "/static/app.js", {})

G("chart.small", "status", "/api/dev/chart?w=64&h=48")
G("chart.exposure", "status", "/api/dev/chart?w=32&h=16&exposure=1.5")
G("chart.bad.w", "status", "/api/dev/chart?w=5")
G("chart.bad.exposure", "status", "/api/dev/chart?exposure=abc")

G("jobs.fresh", "jobs", "/api/jobs")
G("jobs.bad.state", "jobs", "/api/jobs?state=bogus")
G("jobs.bad.limit", "jobs", "/api/jobs?limit=0")
G("jobs.unknown", "jobs", "/api/jobs/j_99999")
G("jobs.malformed", "jobs", "/api/jobs/nope")
P("jobs.cancel.unknown", "jobs", "/api/jobs/j_99999/cancel")

G("nolib.folders", "library", "/api/folders")
G("nolib.assets", "library", "/api/assets")
G("nolib.backup", "storage", "/api/backup")
G("nolib.snapshots", "storage", "/api/backup/snapshots")
G("nolib.settings", "settings", "/api/settings")
G("nolib.roots", "storage", "/api/storage/roots")
G("nolib.cache", "storage", "/api/storage/cache")
G("nolib.temp", "storage", "/api/storage/temp")
G("nolib.sources", "import", "/api/import/sources")
G("nolib.plan", "storage", "/api/storage/plan")
P("nolib.probe", "storage", "/api/storage/roots/probe", {"role": "working"})
G("fs.list.tree", "import", "/api/fs/list?path={T}")
G("fs.list.files", "import", "/api/fs/list?path={T}/inbox/shoot&files=1")
G("fs.list.relative", "import", "/api/fs/list?path=inbox")
G("fs.list.missing", "import", "/api/fs/list?path={T}/nope")
G("fs.list.file", "import", "/api/fs/list?path={T}/inbox/shoot/L1000001.DNG")
G("fs.list.bad.files", "import", "/api/fs/list?path={T}&files=2")

U("roots.bad.json", "storage", "/api/storage/roots", b'{"working":')
U("roots.bad.array", "storage", "/api/storage/roots", b'[]')
U("roots.missing.field", "storage", "/api/storage/roots", {"working": "{T}/originals/working"})
U("roots.unknown.field", "storage", "/api/storage/roots", dict(ROOTS, bogus=1))
U("roots.not.absolute", "storage", "/api/storage/roots", dict(ROOTS, working="originals/working"))
U("roots.not.found", "storage", "/api/storage/roots", dict(ROOTS, working="{T}/originals/none"))
U("roots.overlap", "storage", "/api/storage/roots", dict(ROOTS, picked="{T}/originals/working"))
U("roots.inside.state", "storage", "/api/storage/roots", dict(ROOTS, picked="{T}/state/x"))
U("roots.marker.missing", "storage", "/api/storage/roots", dict(ROOTS))
U("roots.set", "storage", "/api/storage/roots", dict(ROOTS, create_markers=True), library_id_from="library_id")
CASES.append({"id": "idle.after.roots", "idle": True})  # the probe jobs PUT started
U("roots.set.again", "storage", "/api/storage/roots", dict(ROOTS))

# ---- 1. a library, no assets ------------------------------------------------------------------
G("status.library", "status", "/api/status")
CASES.append({"id": "idle.library", "idle": True})
G("roots.get", "storage", "/api/storage/roots")
P("roots.probe", "storage", "/api/storage/roots/probe", {"role": "working"}, wait=True)
G("roots.after.probe", "storage", "/api/storage/roots", derived={"duration_ms": "roots.0.probe.steps.*.ms"})
P("roots.probe.repeat", "storage", "/api/storage/roots/probe", {"role": "working"}, wait=True,
  evidence="roots.probe")
G("roots.after.probe.repeat", "storage", "/api/storage/roots", derived={"duration_ms": "roots.0.probe.steps.*.ms"},
  evidence="roots.after.probe")  # the same probe's step timings change (derived:duration_ms, keys "ms")  # the same request again: a new job id (evidence for token:job)
P("roots.probe.bad", "storage", "/api/storage/roots/probe", {"role": "bogus"})
P("roots.probe.backup", "storage", "/api/storage/roots/probe", {"role": "backup"})

CASES.append({"id": "sse.mutations", "sse_start": "mutations"})
G("folders.empty", "library", "/api/folders")
P("folders.create", "library", "/api/folders", {"op": "create", "parent_id": None, "name": "Albums"}, cap={"fid": "folder.id"})
P("folders.create.dup", "library", "/api/folders", {"op": "create", "parent_id": None, "name": "albums"})
P("folders.create.sub", "library", "/api/folders", {"op": "create", "parent_id": "$fid", "name": "Sub"}, cap={"fsub": "folder.id"})
P("folders.rename", "library", "/api/folders", {"op": "rename", "id": "$fsub", "name": "Sub2"})
P("folders.bad.name", "library", "/api/folders", {"op": "create", "parent_id": None, "name": "."})
P("folders.bad.op", "library", "/api/folders", {"op": "bogus"})
P("folders.extra.field", "library", "/api/folders", {"op": "delete", "id": "$fsub", "name": "x"})
P("folders.move.self", "library", "/api/folders", {"op": "move", "id": "$fid", "parent_id": "$fsub"})
P("folders.delete.parent", "library", "/api/folders", {"op": "delete", "id": "$fid"})
P("folders.delete", "library", "/api/folders", {"op": "delete", "id": "$fsub"})
P("folders.delete.unknown", "library", "/api/folders", {"op": "delete", "id": 99999})
G("filters.empty", "library", "/api/filters")
P("filters.create", "library", "/api/filters", {"name": "Keepers", "query": "rating=ge:3&sort=name:asc"}, cap={"flt": "filter.id"})
P("filters.bad.query", "library", "/api/filters", {"name": "Bad", "query": "rating=zz"})
P("filters.bad.name", "library", "/api/filters", {"name": "", "query": ""})
G("filters.list", "library", "/api/filters")
D("filters.delete", "library", "/api/filters/{flt}")
D("filters.delete.unknown", "library", "/api/filters/99999")
D("filters.delete.malformed", "library", "/api/filters/abc")
G("collections.empty", "library", "/api/collections")
P("collections.create", "library", "/api/collections", {"name": "Portfolio"}, cap={"col": "collection.id"})
P("collections.dup", "library", "/api/collections", {"name": "portfolio"})
P("collections.rename", "library", "/api/collections", {"id": "$col", "name": "Portfolio 2"})
P("collections.rename.unknown", "library", "/api/collections", {"id": 99999, "name": "X"})
D("collections.delete.unknown", "library", "/api/collections/99999")
G("keywords.empty", "library", "/api/keywords")
U("settings.put", "settings", "/api/settings", {"transfers_per_root": 3})
CASES.append({"id": "sse.mutations", "sse_stop": "mutations"})

G("settings.get", "settings", "/api/settings")
U("settings.put.nested", "settings", "/api/settings", {"apply": {"policy": "manual"}, "cache": {"previews_cap_bytes": 500000000}})
U("settings.bad.key", "settings", "/api/settings", {"bogus": 1})
U("settings.bad.value", "settings", "/api/settings", {"apply": {"policy": "sometimes"}})
U("settings.bad.type", "settings", "/api/settings", {"transfers_per_root": "3"})
U("settings.bad.json", "settings", "/api/settings", b"{")

G("assets.empty", "library", "/api/assets")
G("assets.bad.limit", "library", "/api/assets?limit=0")
G("assets.bad.sort", "library", "/api/assets?sort=bogus")
G("assets.bad.param", "library", "/api/assets?bogus=1")
G("assets.ids.empty", "library", "/api/assets/ids")
G("assets.facets.empty", "library", "/api/assets/facets")
G("assets.unknown", "library", "/api/assets/99999")
G("assets.malformed", "library", "/api/assets/abc")
P("assets.batch.empty", "library", "/api/assets/batch", {"ids": []})
P("assets.batch.unknown", "library", "/api/assets/batch", {"ids": [99999]})
P("assets.batch.type", "library", "/api/assets/batch", {"ids": ["x"]})
G("presets.empty", "develop", "/api/presets")
P("presets.create", "develop", "/api/presets", {"name": "Bright", "groups": ["tone"], "params": {"v": 1, "exposure": 0.5}}, cap={"pre": "preset.id"})
P("presets.bad", "develop", "/api/presets", {"name": "", "groups": [], "params": {}})
G("presets.list", "develop", "/api/presets")
D("presets.delete", "develop", "/api/presets/{pre}")
D("presets.delete.unknown", "develop", "/api/presets/99999")
G("export.presets.empty", "develop", "/api/export/presets")
P("export.presets.create", "develop", "/api/export/presets", {"name": "Web", "ask_dest": True, "format": "jpeg", "quality": 85}, cap={"epre": "preset.id"})
P("export.presets.bad", "develop", "/api/export/presets", {"name": "Bad", "format": "gif"})
G("export.presets.list", "develop", "/api/export/presets")
D("export.presets.delete", "develop", "/api/export/presets/{epre}")
D("export.presets.delete.unknown", "develop", "/api/export/presets/99999")
G("export.gpu", "develop", "/api/export/gpu")
P("export.bad.empty", "develop", "/api/export", {})
P("develop.open.unknown", "develop", "/api/develop/open", {"id": 99999})
P("develop.open.bad", "develop", "/api/develop/open", {"id": "x"})
P("develop.render.nosession", "develop", "/api/develop/render", {"session": "s_0000", "seq": 1, "params": None,
  "view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 8, "out_h": 8}})
P("develop.close.unknown", "develop", "/api/develop/close", {"session": "s_0000"})
P("develop.prefetch.empty", "develop", "/api/develop/prefetch", {"asset_ids": []})
G("edit.unknown", "develop", "/api/assets/99999/edit")
U("edit.put.unknown", "develop", "/api/assets/99999/edit", {"params": {"v": 1}})
G("edit.history.unknown", "develop", "/api/assets/99999/edit/history")
P("paste.unknown", "develop", "/api/edits/paste", {"from": 99999, "to": [99998], "groups": ["all"]})

G("storage.plan.empty", "storage", "/api/storage/plan", cap={"plan0": "plan_id"})
G("storage.plan.items.bad", "storage", "/api/storage/plan/items?plan_id=p_0000000000000000&kind=promote")
G("storage.plan.items.noplan", "storage", "/api/storage/plan/items")
P("storage.apply.bad", "storage", "/api/storage/apply", {})
P("storage.apply.stale", "storage", "/api/storage/apply", {"plan_id": "p_0000000000000000"})
P("storage.apply.empty", "storage", "/api/storage/apply", {"plan_id": "$plan0"})
G("storage.ops.empty", "storage", "/api/storage/ops")
G("storage.ops.bad", "storage", "/api/storage/ops?state=bogus")
P("storage.ops.retry", "storage", "/api/storage/ops/retry", {"all_failed": True})
P("storage.ops.retry.bad", "storage", "/api/storage/ops/retry", {})
G("storage.cache", "storage", "/api/storage/cache")
P("storage.cache.evict", "storage", "/api/storage/cache/evict", {"kinds": ["previews"], "target_bytes": 0})
P("storage.cache.evict.bad", "storage", "/api/storage/cache/evict", {"kinds": ["bogus"]})
G("storage.temp", "storage", "/api/storage/temp")
U("storage.temp.bad", "storage", "/api/storage/temp", {"path": "relative/tmp"})
U("storage.temp.inside", "storage", "/api/storage/temp", {"path": "{T}/originals/working/tmp"})
P("storage.verify.bad", "storage", "/api/storage/verify", {"depth": "bogus"})
P("storage.verify.quick", "storage", "/api/storage/verify", {"depth": "quick", "roles": ["working", "picked"]}, wait=True)
P("storage.trash.noconfirm", "storage", "/api/storage/trash/empty", {})
P("storage.rebuild.bad", "storage", "/api/storage/rebuild", {})
P("storage.rebuild.install.bad", "storage", "/api/storage/rebuild/install", {})
P("storage.previews.warm.bad", "storage", "/api/storage/previews/warm", {"ids": []})
P("storage.previews.build.bad", "storage", "/api/storage/previews/build", {"bogus": 1})

CASES.append({"id": "idle", "idle": True})
G("backup.get", "storage", "/api/backup")
G("backup.snapshots", "storage", "/api/backup/snapshots")
G("backup.snapshots.bad", "storage", "/api/backup/snapshots?root=relative")
P("backup.run", "storage", "/api/backup/run", {}, wait=True, cap={"bjob": "job_id"})
P("backup.run.bad", "storage", "/api/backup/run", {"bogus": 1})
G("backup.snapshots.after", "storage", "/api/backup/snapshots")
P("backup.restore.bad", "storage", "/api/backup/restore", {"bogus": 1})
P("backup.restore.exists", "storage", "/api/backup/restore", {"snapshot": None})
G("jobs.after.backup", "jobs", "/api/jobs?kind=backup")
G("jobs.one", "jobs", "/api/jobs/{bjob}")
P("jobs.cancel.done", "jobs", "/api/jobs/{bjob}/cancel")

# ---- 2. import the generated fixture ---------------------------------------------------------
CASES.append({"id": "idle", "idle": True})
G("import.sources", "import", "/api/import/sources")
P("import.scan.relative", "import", "/api/import/scan", {"source": "inbox/shoot", "dest_folder": "Trip"})
P("import.scan.missing", "import", "/api/import/scan", {"source": "{T}/inbox/none", "dest_folder": "Trip"})
P("import.scan.file", "import", "/api/import/scan", {"source": "{T}/inbox/shoot/L1000001.DNG", "dest_folder": "Trip"})
P("import.scan.state", "import", "/api/import/scan", {"source": "{T}/state", "dest_folder": "Trip"})
P("import.scan", "import", "/api/import/scan", {"source": "{T}/inbox/shoot", "dest_folder": "Trip"}, wait=True, cap={"scan": "scan_id"})
P("import.scan.repeat", "import", "/api/import/scan", {"source": "{T}/inbox/shoot", "dest_folder": "Trip"}, wait=True, cap={"scan": "scan_id"},
  evidence="import.scan")  # again: a new scan id (token:scan); the newest is imported
G("import.scan.get", "import", "/api/import/scan/{scan}")
G("import.scan.items", "import", "/api/import/scan/{scan}/items")
G("import.scan.items.bad", "import", "/api/import/scan/{scan}/items?limit=0")
G("import.scan.unknown", "import", "/api/import/scan/sc_9999")
G("import.scan.thumb", "import", "/img/scan/{scan}/0")
G("import.scan.thumb.jpeg", "import", "/img/scan/{scan}/3")
G("import.scan.thumb.range", "import", "/img/scan/{scan}/99")
P("import.unknown.scan", "import", "/api/import", {"scan_id": "sc_9999"})
P("import.bad.exclude", "import", "/api/import", {"scan_id": "$scan", "exclude": ["nope.dng"]})
P("import.inplace.bad", "import", "/api/import/in-place", {"scan_id": "$scan"})
P("import.run", "import", "/api/import", {"scan_id": "$scan"}, wait=True)
P("import.run.again", "import", "/api/import", {"scan_id": "$scan"})

CASES.append({"id": "idle", "idle": True})
G("assets.list", "library", "/api/assets?limit=100&sort=name:asc",
  # by name: DSCF0004.JPG, L1000001.DNG, L1000002.DNG, L1000003.DNG; a1-a3 are the DNGs, a4 the JPEG
  cap={"a1": "items.1.id", "a2": "items.2.id", "a3": "items.3.id", "a4": "items.0.id",
       "sha1": "items.1.sha", "sha4": "items.0.sha"})
G("assets.list.page", "library", "/api/assets?limit=2&sort=name:asc")
G("assets.ids", "library", "/api/assets/ids?sort=name:asc")
G("assets.filter.rating", "library", "/api/assets?rating=ge:1")
G("assets.facets", "library", "/api/assets/facets")
G("assets.detail", "library", "/api/assets/{a1}")
G("assets.detail.jpeg", "library", "/api/assets/{a4}")
P("assets.batch", "library", "/api/assets/batch", {"ids": ["$a2", "$a1"]})
G("folders.after.import", "library", "/api/folders")
G("img.thumb", "images", "/img/thumb/{sha1}/0")
c("img.thumb.head", "images", "HEAD", "/img/thumb/{sha1}/0")
G("img.thumb.otherrev", "images", "/img/thumb/{sha1}/7")
G("img.thumb.jpeg", "images", "/img/thumb/{sha4}/0")
G("img.thumb.badsha", "images", "/img/thumb/abc/0")
G("img.thumb.unknown", "images", "/img/thumb/" + "0" * 64 + "/0")
G("img.thumb.badrev", "images", "/img/thumb/{sha1}/-1")
G("img.preview", "images", "/img/preview/{sha1}/0")
G("img.preview.unknown", "images", "/img/preview/" + "0" * 64 + "/0")
G("img.embedded", "images", "/img/embedded/{sha1}")
G("img.embedded.jpeg", "images", "/img/embedded/{sha4}")
G("img.embedded.badsha", "images", "/img/embedded/xyz")

CASES.append({"id": "sse.marks", "sse_start": "marks"})
P("marks.rating", "library", "/api/assets/marks", {"ids": ["$a1"], "rating": 3})
P("marks.flag", "library", "/api/assets/marks", {"ids": ["$a1", "$a2"], "flag": "pick", "with_stack": False})
P("marks.items", "library", "/api/assets/marks", {"items": [{"id": "$a2", "rating": 2, "label": "red"}]})
P("marks.bad.rating", "library", "/api/assets/marks", {"ids": ["$a1"], "rating": 9})
P("marks.bad.both", "library", "/api/assets/marks", {"ids": ["$a1"], "rating": 1, "rating_delta": 1})
P("marks.bad.none", "library", "/api/assets/marks", {"ids": ["$a1"]})
P("marks.dup", "library", "/api/assets/marks", {"ids": ["$a1", "$a1"], "rating": 1})
P("marks.unknown", "library", "/api/assets/marks", {"ids": [99999], "rating": 1})
P("keywords.add", "library", "/api/assets/keywords", {"ids": ["$a1", "$a2"], "add": ["temple", "Night"]}, cap={"kw": "keywords.0.id"})
P("keywords.bad", "library", "/api/assets/keywords", {"ids": [], "add": ["x"]})
G("keywords.list", "library", "/api/keywords")
P("keywords.remove", "library", "/api/assets/keywords", {"ids": ["$a2"], "remove": ["$kw"]})
P("collections.add", "library", "/api/collections/{col}/assets", {"add": ["$a1", "$a3"]})
P("collections.add.unknown", "library", "/api/collections/99999/assets", {"add": ["$a1"]})
P("collections.add.asset.unknown", "library", "/api/collections/{col}/assets", {"add": [99999]})
G("collections.list", "library", "/api/collections")
P("trash.set", "library", "/api/assets/trash", {"ids": ["$a3"], "trashed": True})
P("trash.clear", "library", "/api/assets/trash", {"ids": ["$a3"], "trashed": False})
P("trash.bad", "library", "/api/assets/trash", {"ids": ["$a3"]})
P("move.bad.folder", "library", "/api/assets/move", {"ids": ["$a3"], "folder_id": 99999})
P("move", "library", "/api/assets/move", {"ids": ["$a3"], "folder_id": "$fid"})
P("vcopy", "library", "/api/assets/virtual-copy", {"ids": ["$a1"]}, derived={"vcopy_sha": "assets.*.sha"})
P("vcopy.repeat", "library", "/api/assets/virtual-copy", {"ids": ["$a1"]}, derived={"vcopy_sha": "assets.*.sha"},
  evidence="vcopy")  # a second copy of the same master: a new sha (derived:vcopy_sha)
P("vcopy.bad", "library", "/api/assets/virtual-copy", {"ids": []})
P("duplicate", "library", "/api/assets/duplicate", {"ids": ["$a4"]})
P("duplicate.unknown", "library", "/api/assets/duplicate", {"ids": [99999]})
CASES.append({"id": "sse.marks", "sse_stop": "marks"})
G("assets.filter.after.marks", "library", "/api/assets?rating=ge:1&sort=name:asc")
G("assets.facets.after", "library", "/api/assets/facets")
D("collections.delete", "library", "/api/collections/{col}")

G("edit.get", "develop", "/api/assets/{a1}/edit")
U("edit.put", "develop", "/api/assets/{a1}/edit", {"params": {"v": 1, "exposure": 0.5}, "base_rev": 0, "label": "Exposure"})
U("edit.put.same", "develop", "/api/assets/{a1}/edit", {"params": {"v": 1, "exposure": 0.5}})
U("edit.conflict", "develop", "/api/assets/{a1}/edit", {"params": {"v": 1, "exposure": 1.0}, "base_rev": 0})
U("edit.bad.params", "develop", "/api/assets/{a1}/edit", {"params": {"v": 1, "exposure": 99}})
U("edit.bad.label", "develop", "/api/assets/{a1}/edit", {"params": {"v": 1}, "label": "x" * 61})
U("edit.unsupported", "develop", "/api/assets/{a4}/edit", {"params": {"v": 1, "exposure": 0.2}})
G("edit.history", "develop", "/api/assets/{a1}/edit/history")
G("edit.history.bad", "develop", "/api/assets/{a1}/edit/history?limit=0")
G("img.thumb.edited.stale", "images", "/img/thumb/{sha1}/0")
G("img.thumb.edited", "images", "/img/thumb/{sha1}/1")
P("paste", "develop", "/api/edits/paste", {"from": "$a1", "to": ["$a2", "$a4"], "groups": ["all"]})
P("paste.bad.groups", "develop", "/api/edits/paste", {"from": "$a1", "to": ["$a2"], "groups": []})
P("presets.create2", "develop", "/api/presets", {"name": "Warm", "groups": ["wb"], "params": {"v": 1}})
CASES.append({"id": "develop.wait.base", "m": "POST", "p": "/api/develop/open", "body": {"id": "$a1"},
              "poll": "base.state", "until": "ready"})  # base.state depends on decode timing: wait for it
P("develop.open", "develop", "/api/develop/open", {"id": "$a1"}, cap={"sess": "session"})
P("develop.open.again", "develop", "/api/develop/open", {"id": "$a1"})
P("develop.render.rgba", "develop", "/api/develop/render", {"session": "$sess", "seq": 1, "params": None,
  "view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 48, "out_h": 32}})
P("develop.render.jpeg", "develop", "/api/develop/render", {"session": "$sess", "seq": 2, "params": {"v": 1, "exposure": 1},
  "view": {"x": 0, "y": 0, "w": 0.5, "h": 0.5, "out_w": 40, "out_h": 30}, "fmt": "jpeg", "quality": 80})
P("develop.render.bad.view", "develop", "/api/develop/render", {"session": "$sess", "seq": 3, "params": None,
  "view": {"x": 0.8, "y": 0, "w": 0.5, "h": 1, "out_w": 8, "out_h": 8}})
P("develop.render.bad.seq", "develop", "/api/develop/render", {"session": "$sess", "seq": -1, "params": None,
  "view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 8, "out_h": 8}})
P("develop.histogram", "develop", "/api/develop/histogram", {"session": "$sess", "seq": 4, "params": None})
P("develop.wbpick", "develop", "/api/develop/wb-pick", {"session": "$sess", "params": None, "x": 0.5, "y": 0.5, "flags": []})
P("develop.wbpick.bad", "develop", "/api/develop/wb-pick", {"session": "$sess", "params": None, "x": 2, "y": 0.5})
P("develop.prefetch", "develop", "/api/develop/prefetch", {"asset_ids": ["$a2", "$a3"]})
P("develop.close", "develop", "/api/develop/close", {"session": "$sess"})
P("develop.close.again", "develop", "/api/develop/close", {"session": "$sess"})
P("develop.render.closed", "develop", "/api/develop/render", {"session": "$sess", "seq": 5, "params": None,
  "view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 8, "out_h": 8}})
CASES.append({"id": "develop.wait.base.reopen", "m": "POST", "p": "/api/develop/open", "body": {"id": "$a1"},
              "poll": "base.state", "until": "ready"})  # base.state depends on decode timing: wait for it
P("develop.reopen", "develop", "/api/develop/open", {"id": "$a1"}, evidence="develop.open")  # after close (token:session)
P("develop.close.reopened", "develop", "/api/develop/close", {"session": "$sess"})
P("develop.open.jpeg", "develop", "/api/develop/open", {"id": "$a4"})
P("export.bad.dest", "develop", "/api/export", {"ids": ["$a1"], "dest": "{T}/originals/working/out"})
P("export.bad.format", "develop", "/api/export", {"ids": ["$a1"], "dest": "{T}/export/x", "format": "gif"})
P("export.run", "develop", "/api/export", {"ids": ["$a1", "$a2"], "dest": "{T}/export/web", "format": "jpeg",
  "quality": 80, "long_edge": 200, "metadata": "none", "on_conflict": "suffix", "gpu": False}, wait=True)
G("fs.list.export", "import", "/api/fs/list?path={T}/export/web&files=1")

CASES.append({"id": "idle", "idle": True})
G("storage.plan", "storage", "/api/storage/plan", cap={"plan": "plan_id", "kind0": "groups.0.kind"})
G("storage.plan.items", "storage", "/api/storage/plan/items?plan_id={plan}&kind={kind0}")
P("storage.apply", "storage", "/api/storage/apply", {"plan_id": "$plan"}, wait=True)
G("storage.ops", "storage", "/api/storage/ops")
G("storage.roots.after", "storage", "/api/storage/roots")
P("storage.verify.after", "storage", "/api/storage/verify", {"depth": "quick"}, wait=True)
P("storage.previews.warm", "storage", "/api/storage/previews/warm", {"ids": ["$a1"]})
P("storage.previews.build", "storage", "/api/storage/previews/build", {}, wait=True)
P("trash.again", "library", "/api/assets/trash", {"ids": ["$a2"], "trashed": True})
P("storage.trash.empty", "storage", "/api/storage/trash/empty", {"confirm": True}, wait=True)
CASES.append({"id": "idle", "idle": True})
G("storage.cache.after", "storage", "/api/storage/cache")
G("status.after", "status", "/api/status")
G("backup.get.after", "storage", "/api/backup")
G("jobs.list.after", "jobs", "/api/jobs?limit=50")
G("jobs.list.kind", "jobs", "/api/jobs?kind=import")
