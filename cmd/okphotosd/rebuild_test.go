package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/server/storageapi"
)

// The catalog rebuild from the outside (PLAN row B7's "done when", docs/API.md 8.8): a library
// built through the daemon (import, stars, a starred photo unpicked on purpose, labels, a
// reject, edits, an apply so the sidecars exist) loses its catalog; the rebuild, through the
// command line and through HTTP, brings back every photo with its marks, edit and placement,
// adds a file dropped into a root by hand, and never writes to a root. A rebuild killed with
// SIGKILL leaves the roots untouched and no catalog half-installed.

// assetState is what a rebuild must bring back of one photo, keyed by its hash.
type assetState struct {
	Folder, Name, Rating, Flag, Label, Tier, WantTier, Edit string
}

// libraryState reads every asset through the API.
func (d *testDaemon) libraryState() map[string]assetState {
	d.t.Helper()
	out := map[string]assetState{}
	for _, x := range d.ok(200, "GET", "/api/assets/ids?recursive=1", nil)["ids"].([]any) {
		id := int64(x.(float64))
		a := d.ok(200, "GET", fmt.Sprintf("/api/assets/%d", id), nil)
		if a["asset"] != nil {
			a = a["asset"].(map[string]any)
		}
		e := d.ok(200, "GET", fmt.Sprintf("/api/assets/%d/edit", id), nil)
		edit, _ := json.Marshal(e["params"])
		out[a["sha"].(string)] = assetState{Folder: fmt.Sprint(a["folder"]), Name: fmt.Sprint(a["name"]),
			Rating: fmt.Sprint(a["rating"]), Flag: fmt.Sprint(a["flag"]), Label: fmt.Sprint(a["label"]),
			Tier: fmt.Sprint(a["tier"]), WantTier: fmt.Sprint(a["want_tier"]), Edit: string(edit)}
	}
	return out
}

// rootsDigest lists every file of the roots with its hash (the markers included).
func rootsDigest(t *testing.T, roots map[string]string) string {
	t.Helper()
	var lines []string
	for _, role := range []string{"working", "picked", "backup"} {
		filepath.Walk(roots[role], func(p string, fi os.FileInfo, err error) error {
			if err != nil || !fi.Mode().IsRegular() {
				return nil
			}
			b, err := os.ReadFile(p)
			if err != nil {
				t.Fatal(err)
			}
			sum := sha256.Sum256(b)
			rel, _ := filepath.Rel(roots[role], p)
			lines = append(lines, role+":"+rel+" "+hex.EncodeToString(sum[:8])+" "+fi.ModTime().String())
			return nil
		})
	}
	sort.Strings(lines)
	return strings.Join(lines, "\n")
}

// buildLibrary makes the library the rebuild tests start from and returns its state.
func buildLibrary(t *testing.T, d *testDaemon) map[string]assetState {
	t.Helper()
	d.setRoots()
	writeJPEGs(t, filepath.Join(d.dir, "src", "a"), 4)
	for i := 0; i < 3; i++ {
		writeJPEG(t, filepath.Join(d.dir, "src", "b", "deep", fmt.Sprintf("P%d.JPG", i)), 20+i)
	}
	d.importStored(filepath.Join(d.dir, "src"), "Lib")
	var ids []int64
	for _, x := range d.ok(200, "GET", "/api/assets/ids?recursive=1", nil)["ids"].([]any) {
		ids = append(ids, int64(x.(float64)))
	}
	if len(ids) != 7 {
		t.Fatalf("%d assets imported, want 7", len(ids))
	}
	// Generated JPEGs are not developable; clearing the reason (a second connection to the
	// daemon's WAL catalog) lets the edit path run, as in TestDevelopEditsBecomeSidecars.
	c, err := catalog.Open(libraryapi.CatalogPath(filepath.Join(d.dir, "state")), nil)
	if err != nil {
		t.Fatal(err)
	}
	err = c.Update(context.Background(), func(tx *catalog.Tx) error {
		return tx.Conn().Exec("UPDATE assets SET develop_reason = NULL")
	})
	c.Close()
	if err != nil {
		t.Fatal(err)
	}
	marks := func(body map[string]any) { d.ok(200, "POST", "/api/assets/marks", body) }
	marks(map[string]any{"ids": []int64{ids[0]}, "rating": 3})    // starred: picked (R1)
	marks(map[string]any{"ids": []int64{ids[1]}, "rating": 4})    // starred …
	marks(map[string]any{"ids": []int64{ids[1]}, "flag": "none"}) // … then unpicked on purpose
	marks(map[string]any{"ids": []int64{ids[2]}, "flag": "pick", "label": "red"})
	marks(map[string]any{"ids": []int64{ids[3]}, "flag": "reject", "rating": 1})
	marks(map[string]any{"ids": []int64{ids[4]}, "label": "blue"})
	d.ok(200, "PUT", fmt.Sprintf("/api/assets/%d/edit", ids[0]), map[string]any{"params": map[string]any{"v": 1, "exposure": 0.5}})
	d.ok(200, "PUT", fmt.Sprintf("/api/assets/%d/edit", ids[1]), map[string]any{"params": map[string]any{"v": 1, "exposure": -0.25, "contrast": 10}})
	d.ok(200, "PUT", fmt.Sprintf("/api/assets/%d/edit", ids[5]), map[string]any{"params": map[string]any{"v": 1, "saturation": -100}})
	planID, counts := d.planCounts()
	if counts["promote"] != 2 || counts["sidecar_put"] == 0 {
		t.Fatalf("plan: %v", counts)
	}
	ap := d.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": planID})
	if j := d.waitJob(ap["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("apply: %v", j)
	}
	d.waitStored()
	if _, counts := d.planCounts(); sum(counts) != 0 {
		t.Fatalf("plan after the apply: %v", counts)
	}
	st := d.libraryState()
	picked := 0
	for _, a := range st {
		if a.Tier == "picked" {
			picked++
		}
	}
	if picked != 2 {
		t.Fatalf("%d photos in the picked root after the apply: %v", picked, st)
	}
	return st
}

// removeCatalog deletes the catalog file with its WAL and shared memory.
func removeCatalog(t *testing.T, dir string) {
	t.Helper()
	p := libraryapi.CatalogPath(filepath.Join(dir, "state"))
	for _, suf := range []string{"", "-wal", "-shm"} {
		if err := os.Remove(p + suf); err != nil && !os.IsNotExist(err) {
			t.Fatal(err)
		}
	}
}

// compareRebuilt checks the rebuilt library against the one before, plus the hand-dropped file.
func compareRebuilt(t *testing.T, before, after map[string]assetState, handSHA string) {
	t.Helper()
	for sha, b := range before {
		a, ok := after[sha]
		if !ok {
			t.Errorf("%s/%s: missing after the rebuild", b.Folder, b.Name)
			continue
		}
		if a != b {
			t.Errorf("%s/%s:\n  before  %+v\n  rebuilt %+v", b.Folder, b.Name, b, a)
		}
	}
	h, ok := after[handSHA]
	if !ok || h.Tier != "working" || h.Folder != "Hand" || h.Flag != "none" || h.Rating != "0" {
		t.Errorf("the file dropped by hand: %+v (found %v)", h, ok)
	}
	if len(after) != len(before)+1 {
		t.Errorf("%d assets after the rebuild, want %d", len(after), len(before)+1)
	}
}

func fileSHA(t *testing.T, p string) string {
	b, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}

func TestRebuildCatalogCommandLine(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startInProcess(t, dir, roots)
	before := buildLibrary(t, d)
	if code := d.in.stop(t); code != 0 {
		t.Fatalf("daemon exit %d", code)
	}
	removeCatalog(t, dir)
	hand := filepath.Join(roots["working"], "Hand", "BYHAND.JPG")
	writeJPEG(t, hand, 50)
	handSHA := fileSHA(t, hand)
	digest := rootsDigest(t, roots)
	state, cacheDir := filepath.Join(dir, "state"), filepath.Join(dir, "cache")
	cli := func(args ...string) (int, string, string) {
		var out, errb syncBuffer
		code := run(append([]string{"rebuild-catalog", "--state", state, "--cache", cacheDir}, args...), &out, &errb, make(chan os.Signal))
		return code, out.String(), errb.String()
	}

	// A dry run reports and changes nothing.
	code, out, errs := cli("--dry-run", "--json")
	if code != 0 {
		t.Fatalf("dry run: %d %s", code, errs)
	}
	var rep map[string]any
	if err := json.Unmarshal([]byte(out), &rep); err != nil {
		t.Fatalf("dry run output: %v\n%s", err, out)
	}
	if rep["assets"] != 8.0 || rep["sidecars_used"].(float64) < 5 || rep["installed"] != false || len(rep["not_recovered"].([]any)) == 0 {
		t.Fatalf("dry run report: %s", out)
	}
	if _, err := os.Stat(libraryapi.CatalogPath(state)); !os.IsNotExist(err) {
		t.Fatalf("a dry run made a catalog: %v", err)
	}
	if _, err := os.Stat(storageapi.RebuildDir(state)); !os.IsNotExist(err) {
		t.Fatalf("a dry run left its candidate: %v", err)
	}

	// The rebuild.
	code, out, errs = cli()
	if code != 0 || !strings.Contains(out, "photos 8 (working 6, picked 2)") {
		t.Fatalf("rebuild: %d\n%s\n%s", code, out, errs)
	}
	if got := rootsDigest(t, roots); got != digest {
		t.Fatalf("the rebuild changed a root:\n%s\n---\n%s", digest, got)
	}
	// A catalog is there now: without --replace nothing is read or changed.
	if code, _, errs := cli(); code != exitRefused || !strings.Contains(errs, "--replace") {
		t.Fatalf("second rebuild without --replace: %d %s", code, errs)
	}

	d = startInProcess(t, dir, roots)
	compareRebuilt(t, before, d.libraryState(), handSHA)
	// Nothing to move: the roots already are what the catalog wants (sidecars as stored).
	if _, counts := d.planCounts(); counts["promote"]+counts["demote"]+counts["move"] != 0 {
		t.Errorf("plan after the rebuild: %v", counts)
	}
	if code := d.in.stop(t); code != 0 {
		t.Fatalf("daemon exit %d", code)
	}

	// --replace keeps the previous catalog beside the new one.
	code, _, errs = cli("--replace")
	if code != 0 {
		t.Fatalf("rebuild --replace: %d %s", code, errs)
	}
	kept, _ := filepath.Glob(libraryapi.CatalogPath(state) + ".replaced-*")
	if len(kept) != 1 {
		t.Fatalf("replaced catalogs: %v", kept)
	}
}

func TestRebuildCatalogHTTP(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startInProcess(t, dir, roots)
	before := buildLibrary(t, d)
	hand := filepath.Join(roots["working"], "Hand", "BYHAND.JPG")
	writeJPEG(t, hand, 51)
	handSHA := fileSHA(t, hand)

	// With the library open: build a candidate (the library keeps working), then install it.
	if code, m := d.do("POST", "/api/storage/rebuild", map[string]any{"working": "relative"}); code != 400 || m["error"] != "root_invalid" {
		t.Fatalf("bad path: %d %v", code, m)
	}
	if code, m := d.do("POST", "/api/storage/rebuild", map[string]any{"picked": roots["backup"]}); code != 409 || m["error"] != "root_foreign" {
		t.Fatalf("backup root as picked: %d %v", code, m)
	}
	r := d.ok(202, "POST", "/api/storage/rebuild", nil)
	j := d.waitJob(r["job_id"].(string))
	res, _ := j["result"].(map[string]any)
	if j["state"] != "done" || j["kind"] != "catalog_rebuild" || res["assets"] != 8.0 || res["working"] != roots["working"] {
		t.Fatalf("rebuild job: %v", j)
	}
	id := res["rebuild_id"].(string)
	if code, m := d.do("POST", "/api/storage/rebuild/install", map[string]any{"rebuild_id": id}); code != 409 || m["error"] != "library_exists" {
		t.Fatalf("install without replace: %d %v", code, m)
	}
	if code, m := d.do("POST", "/api/storage/rebuild/install", map[string]any{"rebuild_id": "rb_x", "replace": true}); code != 404 || m["error"] != "rebuild_not_found" {
		t.Fatalf("unknown rebuild: %d %v", code, m)
	}
	digest := rootsDigest(t, roots)
	in := d.ok(202, "POST", "/api/storage/rebuild/install", map[string]any{"rebuild_id": id, "replace": true})
	j = d.waitJob(in["job_id"].(string))
	res, _ = j["result"].(map[string]any)
	if j["state"] != "done" || res["assets"] != 8.0 || res["replaced"] == nil {
		t.Fatalf("install: %v", j)
	}
	compareRebuilt(t, before, d.libraryState(), handSHA)
	if got := rootsDigest(t, roots); got != digest {
		t.Fatalf("the rebuild changed a root:\n%s\n---\n%s", digest, got)
	}
	// Installed: the id is gone.
	if code, m := d.do("POST", "/api/storage/rebuild/install", map[string]any{"rebuild_id": id, "replace": true}); code != 404 || m["error"] != "rebuild_not_found" {
		t.Fatalf("second install: %d %v", code, m)
	}
	if code := d.in.stop(t); code != 0 {
		t.Fatalf("daemon exit %d", code)
	}

	// The catalog is lost: the daemon starts with no library, and the rebuild brings it back.
	removeCatalog(t, dir)
	d = startInProcess(t, dir, roots)
	if d.status() != nil {
		t.Fatal("a library without a catalog")
	}
	r = d.ok(202, "POST", "/api/storage/rebuild", map[string]any{"working": roots["working"], "picked": roots["picked"]})
	j = d.waitJob(r["job_id"].(string))
	if j["state"] != "done" {
		t.Fatalf("rebuild without a library: %v", j)
	}
	in = d.ok(202, "POST", "/api/storage/rebuild/install", map[string]any{"rebuild_id": j["result"].(map[string]any)["rebuild_id"]})
	if j := d.waitJob(in["job_id"].(string)); j["state"] != "done" || j["result"].(map[string]any)["replaced"] != nil {
		t.Fatalf("install without a library: %v", j)
	}
	compareRebuilt(t, before, d.libraryState(), handSHA)
	if lib := d.status(); lib == nil || lib["roots"] == nil {
		t.Fatalf("status after the install: %v", lib)
	}
}

// A rebuild killed in the middle (SIGKILL inside the read of the third original), by the
// command line and inside the daemon: the roots are untouched, there is no catalog, the
// unfinished candidate cannot be installed, and the next rebuild succeeds.
func TestRebuildCatalogKilled(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startInProcess(t, dir, roots)
	before := buildLibrary(t, d)
	if code := d.in.stop(t); code != 0 {
		t.Fatalf("daemon exit %d", code)
	}
	removeCatalog(t, dir)
	hand := filepath.Join(roots["working"], "Hand", "BYHAND.JPG")
	writeJPEG(t, hand, 52)
	handSHA := fileSHA(t, hand)
	digest := rootsDigest(t, roots)
	state, cacheDir := filepath.Join(dir, "state"), filepath.Join(dir, "cache")
	kill := `OKPHOTOS_FSX_FAULTS={"faults":[{"kind":"kill","method":"fetch","step":"fetch.read","nth":3}]}`
	checkUntouched := func(what string) {
		t.Helper()
		if got := rootsDigest(t, roots); got != digest {
			t.Fatalf("%s changed a root", what)
		}
		if _, err := os.Stat(libraryapi.CatalogPath(state)); !os.IsNotExist(err) {
			t.Fatalf("%s: a catalog is installed: %v", what, err)
		}
		if _, err := storageapi.ReadRebuildMeta(state); !os.IsNotExist(err) {
			t.Fatalf("%s: the unfinished candidate is recorded as complete: %v", what, err)
		}
	}

	// The command line.
	cmd := childCommand(t, []string{"rebuild-catalog", "--state", state, "--cache", cacheDir}, kill)
	out, err := cmd.CombinedOutput()
	if ws, ok := cmd.ProcessState.Sys().(interface{ Signaled() bool }); err == nil || !ok || !ws.Signaled() {
		t.Fatalf("the rebuild was not killed: %v\n%s", err, out)
	}
	checkUntouched("the killed rebuild-catalog")
	if ents, _ := os.ReadDir(storageapi.RebuildDir(state)); len(ents) == 0 {
		t.Fatalf("the kill did not interrupt a build (no candidate): %s", out)
	}

	// The daemon: no library, a rebuild job killed the same way.
	c := startChild(t, dir, roots, kill)
	r := c.ok(202, "POST", "/api/storage/rebuild", map[string]any{"working": roots["working"], "picked": roots["picked"]})
	c.waitExit(30e9)
	checkUntouched("the killed rebuild job")
	c = startChild(t, dir, roots)
	if j := c.ok(200, "GET", "/api/jobs/"+r["job_id"].(string), nil)["job"].(map[string]any); j["state"] != "failed" {
		t.Fatalf("the killed rebuild job after the restart: %v", j)
	}
	if code, m := c.do("POST", "/api/storage/rebuild/install", map[string]any{"rebuild_id": "rb_any"}); code != 404 || m["error"] != "rebuild_not_found" {
		t.Fatalf("install after the kill: %d %v", code, m)
	}
	c.kill()

	// Running it again works.
	var o, e syncBuffer
	if code := run([]string{"rebuild-catalog", "--state", state, "--cache", cacheDir}, &o, &e, make(chan os.Signal)); code != 0 {
		t.Fatalf("rebuild after the kills: %d %s", code, e.String())
	}
	d = startInProcess(t, dir, roots)
	compareRebuilt(t, before, d.libraryState(), handSHA)
}

// childCommand is the test binary run as a child okphotosd (TestMain) with args and extra
// environment.
func childCommand(t *testing.T, args []string, env ...string) *exec.Cmd {
	t.Helper()
	b, _ := json.Marshal(args)
	cmd := exec.Command(os.Args[0], "-test.run=^$")
	cmd.Env = append(os.Environ(), append([]string{"OKPHOTOSD_CHILD=1", "OKPHOTOSD_ARGS=" + string(b)}, env...)...)
	return cmd
}

func sum(m map[string]float64) (n float64) {
	for _, v := range m {
		n += v
	}
	return n
}
