package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"syscall"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/server/storageapi"
)

// The child daemon: TestMain re-executes the test binary with OKPHOTOSD_CHILD set, and that
// process is a daemon (killed with SIGKILL by the restart tests). OKPHOTOSD_ARGS holds its
// arguments as JSON, OKPHOTOSD_UMASK (octal) the umask it starts with. Its roots are opened with fsx.OpenFromEnv, so OKPHOTOS_FSX_FAULTS can
// make it kill itself at a chosen step; OKPHOTOSD_INBOX_ROOM paces an import at the inbox
// high-water mark (free space = the default mark + ROOM - bytes in the inbox).
func TestMain(m *testing.M) {
	if os.Getenv("OKPHOTOSD_CHILD") == "" {
		os.Exit(m.Run())
	}
	var args []string
	if err := json.Unmarshal([]byte(os.Getenv("OKPHOTOSD_ARGS")), &args); err != nil {
		fmt.Fprintln(os.Stderr, "OKPHOTOSD_ARGS:", err)
		os.Exit(2)
	}
	if v := os.Getenv("OKPHOTOSD_UMASK"); v != "" { // the umask the child daemon starts with
		var u int
		fmt.Sscanf(v, "%o", &u)
		syscall.Umask(u)
	}
	openVolume = fsx.OpenFromEnv
	storageOpts = childOptions
	os.Exit(run(args, os.Stdout, os.Stderr, nil))
}

// childOptions are the storage options of every test daemon: small probes, and free space that
// does not depend on the machine (an import is paced only where a test asks for it).
func childOptions(o *storageapi.Options) {
	o.Probe = fsx.ProbeOptions{SmallSize: 1 << 10, LargeSize: 1 << 20}
	o.RootPoll = 200 * time.Millisecond
	room := int64(-1)
	if v := os.Getenv("OKPHOTOSD_INBOX_ROOM"); v != "" {
		fmt.Sscan(v, &room)
	}
	o.FreeBytes = func(p string) (int64, error) {
		if room < 0 {
			return 1 << 40, nil
		}
		var used int64
		filepath.Walk(filepath.Join(p, "inbox"), func(_ string, fi os.FileInfo, err error) error {
			if err == nil && fi.Mode().IsRegular() {
				used += fi.Size()
			}
			return nil
		})
		return 20_000_000_000 + room - used, nil
	}
}

// testDaemon is a daemon for the storage tests: in this process (run, like start) or a child.
type testDaemon struct {
	t     *testing.T
	url   string
	cmd   *exec.Cmd
	in    *daemon
	dir   string
	roots map[string]string
}

func scratch(t *testing.T) (dir string, roots map[string]string) {
	t.Helper()
	dir = t.TempDir()
	roots = map[string]string{}
	for _, r := range []string{"working", "picked", "backup"} {
		roots[r] = filepath.Join(dir, "roots", r)
		os.MkdirAll(roots[r], 0o700)
	}
	return dir, roots
}

func daemonArgs(dir string) []string {
	return []string{"--state", filepath.Join(dir, "state"), "--cache", filepath.Join(dir, "cache"), "--port", "0"}
}

// startInProcess runs the daemon in this process with the child's storage options.
func startInProcess(t *testing.T, dir string, roots map[string]string) *testDaemon {
	t.Helper()
	storageOpts = childOptions
	t.Cleanup(func() { storageOpts = nil })
	d := start(t, daemonArgs(dir)...)
	return &testDaemon{t: t, url: strings.TrimSuffix(d.url, "/"), in: d, dir: dir, roots: roots}
}

// startChild runs the daemon as a child process with extra environment.
func startChild(t *testing.T, dir string, roots map[string]string, env ...string) *testDaemon {
	t.Helper()
	args, _ := json.Marshal(daemonArgs(dir))
	cmd := exec.Command(os.Args[0], "-test.run=^$")
	cmd.Env = append(os.Environ(), append([]string{"OKPHOTOSD_CHILD=1", "OKPHOTOSD_ARGS=" + string(args)}, env...)...)
	var stderr syncBuffer
	cmd.Stderr = &stderr
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	d := &testDaemon{t: t, cmd: cmd, dir: dir, roots: roots}
	t.Cleanup(func() {
		if cmd.ProcessState == nil {
			cmd.Process.Kill()
			cmd.Wait()
		}
		if t.Failed() {
			t.Logf("child daemon log:\n%s", stderr.String())
		}
	})
	re := regexp.MustCompile(`listening on (http://127\.0\.0\.1:\d+)/`)
	line := make(chan string, 1)
	go func() {
		sc := bufio.NewScanner(out)
		for sc.Scan() {
			if m := re.FindStringSubmatch(sc.Text()); m != nil {
				line <- m[1]
			}
		}
	}()
	select {
	case u := <-line:
		d.url = u
	case <-time.After(20 * time.Second):
		t.Fatalf("child daemon did not start: %s", stderr.String())
	}
	return d
}

// kill ends a child daemon with SIGKILL (no shutdown at all).
func (d *testDaemon) kill() {
	d.t.Helper()
	d.cmd.Process.Signal(syscall.SIGKILL)
	d.cmd.Wait()
}

// waitExit waits for a child daemon that is to kill itself (a kill fault).
func (d *testDaemon) waitExit(timeout time.Duration) {
	d.t.Helper()
	done := make(chan struct{})
	go func() { d.cmd.Wait(); close(done) }()
	select {
	case <-done:
	case <-time.After(timeout):
		d.t.Fatal("the daemon did not die at its kill point")
	}
}

func (d *testDaemon) do(method, path string, body any) (int, map[string]any) {
	d.t.Helper()
	var rd io.Reader
	if body != nil {
		b, _ := json.Marshal(body)
		rd = bytes.NewReader(b)
	}
	req, _ := http.NewRequest(method, d.url+path, rd)
	req.Header.Set("X-OKPhotos", "1")
	if rd != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		d.t.Fatal(err)
	}
	defer res.Body.Close()
	raw, _ := io.ReadAll(res.Body)
	var m map[string]any
	json.Unmarshal(raw, &m)
	return res.StatusCode, m
}

func (d *testDaemon) ok(status int, method, path string, body any) map[string]any {
	d.t.Helper()
	code, m := d.do(method, path, body)
	if code != status {
		d.t.Fatalf("%s %s: %d %v (want %d)", method, path, code, m, status)
	}
	return m
}

func (d *testDaemon) eventually(what string, timeout time.Duration, cond func() bool) {
	d.t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(25 * time.Millisecond)
	}
	d.t.Fatalf("timed out waiting for %s", what)
}

func (d *testDaemon) waitJob(id string) map[string]any {
	d.t.Helper()
	var j map[string]any
	d.eventually("job "+id, 60*time.Second, func() bool {
		j = d.ok(200, "GET", "/api/jobs/"+id, nil)["job"].(map[string]any)
		s := j["state"]
		return s == "done" || s == "failed" || s == "cancelled"
	})
	return j
}

func (d *testDaemon) setRoots() {
	d.t.Helper()
	body := d.ok(200, "PUT", "/api/storage/roots", map[string]any{"working": d.roots["working"], "picked": d.roots["picked"],
		"backup": d.roots["backup"], "create_markers": true})
	for _, pj := range body["probe_jobs"].([]any) {
		d.waitJob(pj.(map[string]any)["job_id"].(string))
	}
}

func (d *testDaemon) scan(src, dest string) string {
	d.t.Helper()
	r := d.ok(202, "POST", "/api/import/scan", map[string]any{"source": src, "dest_folder": dest})
	if j := d.waitJob(r["job_id"].(string)); j["state"] != "done" {
		d.t.Fatalf("scan: %v", j)
	}
	return r["scan_id"].(string)
}

func (d *testDaemon) status() map[string]any {
	d.t.Helper()
	lib, _ := d.ok(200, "GET", "/api/status", nil)["library"].(map[string]any)
	return lib
}

func (d *testDaemon) planCounts() (string, map[string]float64) {
	d.t.Helper()
	p := d.ok(200, "GET", "/api/storage/plan", nil)
	counts := map[string]float64{}
	for _, g := range p["groups"].([]any) {
		gm := g.(map[string]any)
		counts[gm["kind"].(string)] = gm["count"].(float64)
	}
	return p["plan_id"].(string), counts
}

func writeJPEGs(t *testing.T, dir string, n int) {
	t.Helper()
	os.MkdirAll(dir, 0o755)
	for i := 0; i < n; i++ {
		img := image.NewRGBA(image.Rect(0, 0, 96, 64))
		for y := 0; y < 64; y++ {
			for x := 0; x < 96; x++ {
				img.Set(x, y, color.RGBA{uint8(x * i), uint8(y + i), uint8(i * 7), 255})
			}
		}
		f, err := os.Create(filepath.Join(dir, fmt.Sprintf("IMG_%04d.JPG", i)))
		if err != nil {
			t.Fatal(err)
		}
		jpeg.Encode(f, img, &jpeg.Options{Quality: 92})
		f.Close()
	}
}

func files(dir string) []string {
	var out []string
	filepath.Walk(dir, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return nil
		}
		rel, _ := filepath.Rel(dir, p)
		if fi.IsDir() && rel == ".okphotos" {
			return filepath.SkipDir
		}
		if fi.Mode().IsRegular() {
			out = append(out, filepath.ToSlash(rel))
		}
		return nil
	})
	return out
}

// Through the whole daemon: edits made in Develop reach the storage plan as one sidecar write
// (however many edits), and the apply writes the sidecar with the edit to the root.
func TestDevelopEditsBecomeSidecars(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startInProcess(t, dir, roots)
	d.setRoots()
	writeJPEGs(t, filepath.Join(dir, "src", "a"), 2)
	sc := d.scan(filepath.Join(dir, "src"), "Dev")
	imp := d.ok(202, "POST", "/api/import", map[string]any{"scan_id": sc})
	d.waitJob(imp["job_id"].(string))
	d.eventually("stored", 30*time.Second, func() bool { return d.status()["inbox"].(map[string]any)["count"].(float64) == 0 })
	ids := d.ok(200, "GET", "/api/assets/ids?recursive=1", nil)["ids"].([]any)
	id := ids[0].(float64)
	// A generated JPEG is not developable (develop_reason "jpeg"); a RAW fixture would need the
	// DNG builder of internal/ingest. Clearing the reason in the catalog (a second connection
	// to the daemon's WAL database) makes it developable; the edit path is what is tested.
	c, err := catalog.Open(libraryapi.CatalogPath(filepath.Join(dir, "state")), nil)
	if err != nil {
		t.Fatal(err)
	}
	err = c.Update(context.Background(), func(tx *catalog.Tx) error {
		return tx.Conn().Exec("UPDATE assets SET develop_reason = NULL WHERE id = ?", int64(id))
	})
	c.Close()
	if err != nil {
		t.Fatal(err)
	}
	_, before := d.planCounts()
	for i := 1; i <= 10; i++ {
		d.ok(200, "PUT", fmt.Sprintf("/api/assets/%v/edit", id), map[string]any{"params": map[string]any{"v": 1, "exposure": float64(i) / 10}})
	}
	planID, counts := d.planCounts()
	if counts["sidecar_put"] != before["sidecar_put"]+1 || counts["promote"] != 0 {
		t.Fatalf("plan after 10 edits: %v (before %v)", counts, before)
	}
	ap := d.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": planID})
	if j := d.waitJob(ap["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("apply: %v", j)
	}
	var sidecar string
	for _, f := range files(roots["working"]) {
		if strings.HasSuffix(f, ".okp") {
			sidecar = f
		}
	}
	if sidecar == "" {
		t.Fatalf("no sidecar on the working root: %v", files(roots["working"]))
	}
	raw, _ := os.ReadFile(filepath.Join(roots["working"], sidecar))
	var car struct {
		EditRev int `json:"edit_rev"`
		Edit    struct {
			Exposure float64 `json:"exposure"`
		} `json:"edit"`
	}
	if json.Unmarshal(raw, &car) != nil || car.EditRev != 10 || car.Edit.Exposure != 1 {
		t.Fatalf("sidecar does not carry the last edit: %s", raw)
	}
	if _, counts = d.planCounts(); counts["sidecar_put"] != 0 {
		t.Fatalf("plan after apply: %v", counts)
	}
	// Develop's source follows the core's capabilities.
	st := d.ok(200, "GET", "/api/status", nil)["core"].(map[string]any)
	has := map[string]bool{}
	for _, c := range st["caps"].([]any) {
		has[c.(string)] = true
	}
	if want := has["decode"] && has["base"]; realBases() != want {
		t.Fatalf("caps %v, realBases %v", st["caps"], realBases())
	}
}

// A daemon killed (SIGKILL) in the middle of an import resumes it at the next start, as a new
// import job with the same import_id, and every file ends up stored once.
func TestRestartMidImport(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startChild(t, dir, roots, "OKPHOTOSD_INBOX_ROOM=6000")
	d.setRoots()
	const n = 15
	writeJPEGs(t, filepath.Join(dir, "card", "100A"), n)
	sc := d.scan(filepath.Join(dir, "card"), "Card")
	// The working root offline: the store operations wait, the inbox fills to its mark and the
	// import pauses there with files left to copy.
	marker := filepath.Join(roots["working"], ".okphotos", "root.json")
	os.Rename(marker, marker+".away")
	imp := d.ok(202, "POST", "/api/import", map[string]any{"scan_id": sc})
	importID := imp["import_id"].(string)
	d.eventually("the import paused at the inbox mark", 30*time.Second, func() bool {
		c := d.ok(200, "GET", "/api/storage/cache", nil)["inbox"].(map[string]any)
		return c["paused"] == true
	})
	job := d.ok(200, "GET", "/api/jobs/"+imp["job_id"].(string), nil)["job"].(map[string]any)
	if job["state"] != "running" || job["progress"].(map[string]any)["done"].(float64) >= n {
		t.Fatalf("import not in the middle: %v", job)
	}
	d.kill()
	os.Rename(marker+".away", marker)

	d2 := startChild(t, dir, roots)
	var resumed map[string]any
	d2.eventually("a resumed import job", 20*time.Second, func() bool {
		for _, j := range d2.ok(200, "GET", "/api/jobs?kind=import", nil)["jobs"].([]any) {
			jm := j.(map[string]any)
			if jm["id"] != imp["job_id"] && jm["refs"].(map[string]any)["import_id"] == importID {
				resumed = jm
				return true
			}
		}
		return false
	})
	old := d2.ok(200, "GET", "/api/jobs/"+imp["job_id"].(string), nil)["job"].(map[string]any)
	if old["state"] != "failed" || old["error"].(map[string]any)["error"] != "interrupted" {
		t.Fatalf("the killed job: %v", old)
	}
	j := d2.waitJob(resumed["id"].(string))
	res := j["result"].(map[string]any)
	if j["state"] != "done" || res["import_id"] != importID || res["imported"].(float64) != n {
		t.Fatalf("resumed import: %v", j)
	}
	d2.eventually("every file stored", 30*time.Second, func() bool {
		return d2.status()["inbox"].(map[string]any)["count"].(float64) == 0
	})
	if st := d2.status(); st["assets"].(float64) != n {
		t.Fatalf("assets after the resumed import: %v", st)
	}
	if got := len(files(roots["working"])); got != n {
		t.Fatalf("%d files on the working root, want %d: %v", got, n, files(roots["working"]))
	}
}

// A daemon killed in the middle of an apply (between the copy and the commit of the second
// promotion) recovers at the next start: the batch resumes under a new storage_apply job and
// every photo ends up on the picked root only.
func TestRestartMidApply(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startChild(t, dir, roots)
	d.setRoots()
	writeJPEGs(t, filepath.Join(dir, "src", "a"), 3)
	sc := d.scan(filepath.Join(dir, "src"), "A")
	d.waitJob(d.ok(202, "POST", "/api/import", map[string]any{"scan_id": sc})["job_id"].(string))
	d.eventually("stored", 30*time.Second, func() bool { return d.status()["inbox"].(map[string]any)["count"].(float64) == 0 })
	d.kill()

	plan := fmt.Sprintf(`{"faults":[{"kind":"kill","step":"put.rename","role":"picked","nth":2,"when":"after"}],"log":%q}`,
		filepath.Join(dir, "faults.log"))
	d2 := startChild(t, dir, roots, fsx.EnvFaults+"="+plan)
	ids := d2.ok(200, "GET", "/api/assets/ids?recursive=1", nil)["ids"].([]any)
	d2.ok(200, "POST", "/api/assets/marks", map[string]any{"ids": ids, "flag": "pick"})
	planID, counts := d2.planCounts()
	if counts["promote"] != 3 {
		t.Fatalf("plan: %v", counts)
	}
	ap := d2.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": planID})
	d2.waitExit(30 * time.Second)
	if raw, _ := os.ReadFile(filepath.Join(dir, "faults.log")); !strings.Contains(string(raw), "kill") {
		t.Fatalf("the kill fault did not fire: %s", raw)
	}

	d3 := startChild(t, dir, roots)
	old := d3.ok(200, "GET", "/api/jobs/"+ap["job_id"].(string), nil)["job"].(map[string]any)
	if old["error"].(map[string]any)["error"] != "interrupted" {
		t.Fatalf("the killed apply job: %v", old)
	}
	var follow map[string]any
	d3.eventually("a storage_apply job following the batch", 20*time.Second, func() bool {
		for _, j := range d3.ok(200, "GET", "/api/jobs?kind=storage_apply", nil)["jobs"].([]any) {
			jm := j.(map[string]any)
			if jm["id"] != ap["job_id"] && jm["refs"].(map[string]any)["batch_id"] == ap["batch_id"] {
				follow = jm
				return true
			}
		}
		return false
	})
	if j := d3.waitJob(follow["id"].(string)); j["state"] != "done" || j["result"].(map[string]any)["done"].(float64) != 3 {
		t.Fatalf("followed batch: %v", j)
	}
	d3.eventually("the release phase", 30*time.Second, func() bool {
		var originals int
		for _, f := range files(roots["picked"]) {
			if !strings.HasSuffix(f, ".okp") {
				originals++
			}
		}
		return originals == 3 && len(files(roots["working"])) == 0
	})
	if _, counts = d3.planCounts(); counts["promote"] != 0 {
		t.Fatalf("plan after recovery: %v", counts)
	}
}
