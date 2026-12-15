package develop

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"image"
	"image/jpeg"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
)

// TestVirtualCopyIndependentDevelopRenditionsAndExport verifies that a master and its virtual
// copy share the exact same underlying source key, can be edited independently in Develop,
// render distinct cached thumbnails without cache-key collision, export independently in the
// same batch, and survive standalone deletion of the virtual copy without harming the master.
func TestVirtualCopyIndependentDevelopRenditionsAndExport(t *testing.T) {
	e := newEnv(t, Options{Source: SyntheticSource{}})
	ctx := context.Background()
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	rend := Renditions{Module: e.m, Cache: ssd}

	masterID := e.asset(1200, 800, "")
	// Give the master an initial edit before creating the virtual copy.
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", masterID), map[string]any{
		"params": map[string]any{"exposure": -1.0},
	}, 200, nil)

	vcs, err := e.cat.CreateVirtualCopies(ctx, []int64{masterID})
	if err != nil {
		t.Fatal(err)
	}
	if len(vcs) != 1 {
		t.Fatalf("got %d virtual copies, want 1", len(vcs))
	}
	vcID := vcs[0].ID

	// Edit the virtual copy differently (rotated 90° and bright) while leaving master untouched.
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", vcID), map[string]any{
		"params": map[string]any{"rotate": 90, "exposure": 1.5},
	}, 200, nil)

	master, err := e.cat.Asset(ctx, masterID)
	if err != nil {
		t.Fatal(err)
	}
	vc, err := e.cat.Asset(ctx, vcID)
	if err != nil {
		t.Fatal(err)
	}

	// CacheSource keys both master and virtual copy to the exact same underlying file SHA.
	cs := CacheSource{Cache: ssd}
	if cs.Key(&master) != cs.Key(&vc) || cs.Key(&master) != "sha:"+master.FileSHA() {
		t.Fatalf("CacheSource.Key mismatch: master=%s vc=%s file=%s", cs.Key(&master), cs.Key(&vc), master.FileSHA())
	}
	if master.SHA() == vc.SHA() {
		t.Fatal("master and virtual copy must have distinct rendition SHAs")
	}

	// Both open cleanly in Develop with their own independent saved params.
	var openM, openVC struct {
		Session string         `json:"session"`
		Params  map[string]any `json:"params"`
	}
	e.ok("POST", "/api/develop/open", map[string]any{"id": masterID}, 200, &openM)
	e.ok("POST", "/api/develop/open", map[string]any{"id": vcID}, 200, &openVC)
	defer func() {
		e.ok("POST", "/api/develop/close", map[string]any{"session": openM.Session}, 200, nil)
		e.ok("POST", "/api/develop/close", map[string]any{"session": openVC.Session}, 200, nil)
	}()
	if openM.Params["exposure"] != -1.0 || openM.Params["rotate"] != nil {
		t.Fatalf("master params = %v", openM.Params)
	}
	if openVC.Params["exposure"] != 1.5 || openVC.Params["rotate"] != float64(90) {
		t.Fatalf("vc params = %v", openVC.Params)
	}

	// Thumbnails for master and virtual copy are rendered and cached independently without collision.
	thumbSize := func(a catalog.Asset) (image.Point, []byte) {
		t.Helper()
		h, err := rend.Render(ctx, cache.Thumbs, a)
		if err != nil {
			t.Fatal(err)
		}
		defer h.Release()
		f, err := h.Open()
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		var buf bytes.Buffer
		if _, err := buf.ReadFrom(f); err != nil {
			t.Fatal(err)
		}
		img, err := jpeg.Decode(bytes.NewReader(buf.Bytes()))
		if err != nil {
			t.Fatal(err)
		}
		return img.Bounds().Size(), buf.Bytes()
	}
	mSz, mBytes := thumbSize(master)
	vcSz, vcBytes := thumbSize(vc)
	if mSz != image.Pt(384, 256) || vcSz != image.Pt(256, 384) {
		t.Fatalf("thumb sizes master=%v vc=%v, want 384x256 and 256x384", mSz, vcSz)
	}
	if bytes.Equal(mBytes, vcBytes) {
		t.Fatal("master and virtual copy thumbs should differ")
	}

	// Export both master and virtual copy in the same batch: distinct filenames and distinct rendered output.
	dest := filepath.Join(t.TempDir(), "export-vc")
	j := e.waitJob(e.startExport(map[string]any{
		"ids":       []int64{masterID, vcID},
		"dest":      dest,
		"long_edge": 600,
		"quality":   85,
	}))
	if j.Job.State != "done" {
		t.Fatalf("export job failed: %+v", j.Job)
	}
	var res exportResult
	if err := json.Unmarshal(j.Job.Result, &res); err != nil {
		t.Fatal(err)
	}
	wantFiles := []string{
		strings.TrimSuffix(master.Name, ".DNG") + ".jpg",
		strings.TrimSuffix(vc.Name, ".DNG") + ".jpg",
	}
	if res.Exported != 2 || !reflect.DeepEqual(res.Files, wantFiles) {
		t.Fatalf("export result = %+v, want files %v", res, wantFiles)
	}
	mExpBytes, err := os.ReadFile(filepath.Join(dest, res.Files[0]))
	if err != nil {
		t.Fatal(err)
	}
	vcExpBytes, err := os.ReadFile(filepath.Join(dest, res.Files[1]))
	if err != nil {
		t.Fatal(err)
	}
	mImg, err := jpeg.Decode(bytes.NewReader(mExpBytes))
	if err != nil {
		t.Fatal(err)
	}
	vcImg, err := jpeg.Decode(bytes.NewReader(vcExpBytes))
	if err != nil {
		t.Fatal(err)
	}
	if mImg.Bounds().Size() != image.Pt(600, 400) || vcImg.Bounds().Size() != image.Pt(400, 600) {
		t.Fatalf("exported sizes master=%v vc=%v, want 600x400 and 400x600", mImg.Bounds().Size(), vcImg.Bounds().Size())
	}

	// Delete the virtual copy; master must remain completely unaffected and still export cleanly.
	if _, err := e.cat.SetTrashedWithCopies(ctx, []int64{vcID}, true, true, false); err != nil {
		t.Fatal(err)
	}
	dest2 := filepath.Join(t.TempDir(), "export-after-delete")
	j2 := e.waitJob(e.startExport(map[string]any{
		"ids":       []int64{masterID},
		"dest":      dest2,
		"long_edge": 300,
	}))
	if j2.Job.State != "done" {
		t.Fatalf("master export after vc delete failed: %+v", j2.Job)
	}
}
