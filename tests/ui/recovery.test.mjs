// tests/ui/recovery.test.mjs - focused unit tests for lost-var recovery in Settings,
// config-only root initialization, valid backup listing newest-first, keep-settings restore,
// and temp var storage API precedence/validation against the in-browser mock.
import {test, describe} from "node:test";
import assert from "node:assert/strict";
import {createMock} from "../../internal/server/static/mock/index.js";

const H = {"X-OKPhotos": "1", "Content-Type": "application/json"};

function client(mock) {
  const call = async (method, path, body) => {
    const init = {method, headers: {...H}};
    if (body !== undefined) init.body = JSON.stringify(body);
    const res = await mock.fetch(path, init);
    const data = await res.json();
    return {status: res.status, data};
  };
  const ok = async (method, path, body, status = 200) => {
    const r = await call(method, path, body);
    assert.equal(r.status, status, `${method} ${path}: ${r.status} ${JSON.stringify(r.data)}`);
    return r.data;
  };
  const waitJob = async (id) => {
    for (let i = 0; i < 400; i++) {
      const {job} = await ok("GET", `/api/jobs/${id}`);
      if (["done", "failed", "cancelled"].includes(job.state)) return job;
      await new Promise((r) => setTimeout(r, 10));
    }
    throw new Error(`job ${id} timed out`);
  };
  return {call, ok, waitJob};
}

describe("Settings storage recovery & temp var storage (mock)", () => {
  test("lost var: config_only saves 3 roots without creating library, lists valid backups newest-first, restores keeping settings", async () => {
    const mock = await createMock({library: false, speed: 50});
    const api = client(mock);
    try {
      // Seed an invalid newest snapshot on /mnt/nas/backup to verify validation skips it.
      const onRoot = mock.control.state.backup.onRoot.get("/mnt/nas/backup");
      onRoot.unshift({
        name: "okphotos-20990101T000000Z.db.gz",
        at: "2099-01-01T00:00:00Z",
        size: 12,
        sha256: null,
        schema: null,
        assets: null,
        state: "unverified",
        latest: false,
        invalid: true,
        error: "the gzip stream is damaged",
      });

      // Configure custom settings and temp var folder before restore.
      await api.ok("PUT", "/api/settings", {watchdog_seconds: 88, apply: {policy: "scheduled"}});
      const t = await api.ok("PUT", "/api/storage/temp", {path: "/tmp"});
      assert.equal(t.effective_path, "/tmp");
      assert.equal(t.source, "config");

      // Save ONLY the three storage folders (no catalog created, no markers written).
      const saved = await api.ok("PUT", "/api/storage/roots", {
        working: "/mnt/nas/photos",
        picked: "/mnt/nas/photos-picked",
        backup: "/mnt/nas/backup",
        config_only: true,
      });
      assert.equal(saved.library_id, null);
      assert.deepEqual(saved.probe_jobs, []);
      assert.equal((await api.ok("GET", "/api/status")).library, null);

      // List valid backups from configured backup root without passing ?root=.
      const listed = await api.ok("GET", "/api/backup/snapshots?validate=1");
      assert.equal(listed.root, "/mnt/nas/backup");
      assert.equal(listed.snapshots[0].valid, false);
      assert.equal(listed.snapshots[0].latest, false);
      assert.equal(listed.snapshots[1].valid, true);
      assert.equal(listed.snapshots[1].latest, true);

      // Corrupt snapshot fails safely.
      const bad = await api.call("POST", "/api/backup/restore", {snapshot: listed.snapshots[0].name, replace: false, keep_settings: true});
      assert.equal(bad.status, 422);
      assert.equal(bad.data.error, "snapshot_invalid");

      // Restore latest valid snapshot keeping settings and configured roots.
      const start = await api.ok("POST", "/api/backup/restore", {
        snapshot: listed.snapshots[1].name,
        replace: false,
        keep_settings: true,
      }, 202);
      const done = await api.waitJob(start.job_id);
      assert.equal(done.state, "done");
      assert.equal(done.result.snapshot.name, listed.snapshots[1].name);

      const roots = await api.ok("GET", "/api/storage/roots");
      assert.equal(roots.roots[0].path, "/mnt/nas/photos");
      assert.equal(roots.roots[1].path, "/mnt/nas/photos-picked");
      assert.equal(roots.roots[2].path, "/mnt/nas/backup");

      const settings = await api.ok("GET", "/api/settings");
      assert.equal(settings.watchdog_seconds, 88);
      assert.equal(settings.apply.policy, "scheduled");
      const tempAfter = await api.ok("GET", "/api/storage/temp");
      assert.equal(tempAfter.effective_path, "/tmp");
    } finally {
      mock.control.dispose();
    }
  });

  test("temp var storage rejects bad/overlapping paths and respects CLI/env override", async () => {
    const mock = await createMock({library: true, assets: 200, speed: 50});
    const api = client(mock);
    try {
      for (const bad of ["rel", "/no/such/dir", "/mnt/mock/photos", "/home/mock/.local/share/okphotos/state"]) {
        const r = await api.call("PUT", "/api/storage/temp", {path: bad});
        assert.equal(r.status, 400, `${bad}: ${JSON.stringify(r.data)}`);
        assert.equal(r.data.param, "path");
      }
      // Simulate CLI override.
      mock.control.state.tempOverride = "/home/mock/Downloads";
      mock.control.state.tempOverrideSource = "cli";
      const saved = await api.ok("PUT", "/api/storage/temp", {path: "/tmp"});
      assert.equal(saved.effective_path, "/home/mock/Downloads");
      assert.equal(saved.configured_path, "/tmp");
      assert.equal(saved.source, "cli");
      assert.equal(saved.overridden, true);
      assert.equal(saved.restart_required, true);
    } finally {
      mock.control.dispose();
    }
  });
});
