package main

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"image"
	"image/color"
	"image/jpeg"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/sharedpreview"
)

// makeDevelopableDNG builds a small synthetic developable DNG (240x160 sensor) with an
// embedded JPEG in IFD1 so the full daemon pipeline (import -> develop edit/paste/reset ->
// sharedpreview) runs end-to-end without external sample files.
func makeDevelopableDNG(t *testing.T, seed int, c color.RGBA) ([]byte, []byte) {
	t.Helper()
	const rawW, rawH, off, w, h = 248, 168, 4, 240, 160
	cfa := [4]byte{1, 2, 0, 1}
	strip := make([]byte, rawW*rawH*2)
	for y := 0; y < rawH; y++ {
		for x := 0; x < rawW; x++ {
			v := 512 + 40*((x/8+y/8+seed)%64) + 300*int(cfa[(y&1)*2+(x&1)])
			binary.LittleEndian.PutUint16(strip[(y*rawW+x)*2:], uint16(v))
		}
	}
	u16 := func(v ...uint16) []byte {
		b := make([]byte, 2*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint16(b[2*i:], x)
		}
		return b
	}
	u32 := func(v ...uint32) []byte {
		b := make([]byte, 4*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint32(b[4*i:], x)
		}
		return b
	}
	type entry struct {
		tag, typ uint16
		count    uint32
		val      []byte
	}
	model := []byte("LEICA Q2\x00")
	entries := []entry{
		{0x00FE, 4, 1, u32(0)},
		{0x0100, 4, 1, u32(rawW)},
		{0x0101, 4, 1, u32(rawH)},
		{0x0102, 3, 1, u16(16)},
		{0x0103, 3, 1, u16(1)},
		{0x0106, 3, 1, u16(32803)},
		{0x010F, 2, 7, []byte("OKTEST\x00")},
		{0x0110, 2, uint32(len(model)), model},
		{0x0111, 4, 1, nil}, // StripOffsets
		{0x0112, 3, 1, u16(1)},
		{0x0115, 3, 1, u16(1)},
		{0x0116, 4, 1, u32(rawH)},
		{0x0117, 4, 1, u32(uint32(len(strip)))},
		{0x828D, 3, 2, u16(2, 2)},
		{0x828E, 1, 4, cfa[:]},
		{0xC612, 1, 4, []byte{1, 4, 0, 0}},
		{0xC619, 3, 2, u16(2, 2)},
		{0xC61A, 3, 4, u16(512, 512, 512, 512)},
		{0xC61D, 4, 1, u32(16383)},
		{0xC61F, 4, 2, u32(off, off)},
		{0xC620, 4, 2, u32(w, h)},
		{0xC628, 5, 3, u32(4780, 10000, 10000, 10000, 5640, 10000)},
	}
	ifdOff := uint32(8)
	extra := ifdOff + 2 + 12*uint32(len(entries)) + 4
	valueOff := make([]uint32, len(entries))
	for i, e := range entries {
		if len(e.val) > 4 {
			valueOff[i] = extra
			extra += uint32(len(e.val)+1) &^ 1
		}
	}
	stripOff := extra
	raw := make([]byte, int(stripOff)+len(strip))
	copy(raw, []byte{'I', 'I', 42, 0})
	binary.LittleEndian.PutUint32(raw[4:], ifdOff)
	binary.LittleEndian.PutUint16(raw[ifdOff:], uint16(len(entries)))
	for i, e := range entries {
		p := raw[int(ifdOff)+2+12*i:]
		binary.LittleEndian.PutUint16(p[0:], e.tag)
		binary.LittleEndian.PutUint16(p[2:], e.typ)
		binary.LittleEndian.PutUint32(p[4:], e.count)
		switch {
		case e.tag == 0x0111:
			binary.LittleEndian.PutUint32(p[8:], stripOff)
		case len(e.val) > 4:
			binary.LittleEndian.PutUint32(p[8:], valueOff[i])
			copy(raw[valueOff[i]:], e.val)
		default:
			copy(p[8:], e.val)
		}
	}
	copy(raw[stripOff:], strip)

	im := image.NewRGBA(image.Rect(0, 0, 160, 120))
	for y := 0; y < 120; y++ {
		for x := 0; x < 160; x++ {
			im.SetRGBA(x, y, c)
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, im, &jpeg.Options{Quality: 85}); err != nil {
		t.Fatal(err)
	}
	jpg := buf.Bytes()
	le := binary.LittleEndian
	next := 10 + 12*int(le.Uint16(raw[8:]))
	le.PutUint32(raw[next:], uint32(len(raw)))
	offIFD := uint32(len(raw) + 2 + 12*2 + 4)
	raw = le.AppendUint16(raw, 2)
	for i, v := range []uint32{offIFD, uint32(len(jpg))} {
		raw = le.AppendUint16(raw, 0x0201+uint16(i))
		raw = le.AppendUint16(raw, 4)
		raw = le.AppendUint32(raw, 1)
		raw = le.AppendUint32(raw, v)
	}
	return append(le.AppendUint32(raw, 0), jpg...), jpg
}

func (d *testDaemon) getImage(path string) (int, []byte) {
	d.t.Helper()
	res, err := http.Get(d.url + path)
	if err != nil {
		d.t.Fatal(err)
	}
	defer res.Body.Close()
	body, err := io.ReadAll(res.Body)
	if err != nil {
		d.t.Fatal(err)
	}
	return res.StatusCode, body
}

func checkSharedMeta(t *testing.T, previewsRoot string, kind cache.Kind, shaHex string, wantRev int64) bool {
	t.Helper()
	rel, err := sharedpreview.RelPath(kind, shaHex)
	if err != nil {
		return false
	}
	raw, err := os.ReadFile(filepath.Join(previewsRoot, filepath.FromSlash(rel)))
	if err != nil {
		return false
	}
	var sum [32]byte
	if _, err := hex.Decode(sum[:], []byte(shaHex)); err != nil {
		return false
	}
	meta, _, err := sharedpreview.InspectJPEG(raw)
	if err != nil {
		return false
	}
	return meta.Kind == kind && meta.SHA == sum && meta.EditRev == wantRev && meta.FormatVersion == sharedpreview.FormatVersion
}

// TestDaemonSharedPreviewsLifecycle exercises the full daemon integration on temp roots:
// import -> async shared preview publication -> cold local cache warm & reads with original
// root offline -> single saved edit, bulk paste, and reset -> Embedded preservation & unset
// normal path -> Build Missing Previews backfill and safe restart.
func TestDaemonSharedPreviewsLifecycle(t *testing.T) {
	if !realBases() {
		t.Skip("requires core decode+base capabilities")
	}
	if findCtl() == "" {
		t.Skip("okphotoctl not found (set OKPHOTOS_CTL)")
	}
	isolateHome(t)
	dir, roots := scratch(t)
	previewsDir := filepath.Join(dir, "roots", "previews")
	if err := os.MkdirAll(previewsDir, 0o700); err != nil {
		t.Fatal(err)
	}
	roots["previews"] = previewsDir

	d := startInProcess(t, dir, roots)
	putRoots := func(previews any) {
		body := d.ok(200, "PUT", "/api/storage/roots", map[string]any{
			"working":        roots["working"],
			"picked":         roots["picked"],
			"backup":         roots["backup"],
			"previews":       previews,
			"create_markers": true,
		})
		for _, pj := range body["probe_jobs"].([]any) {
			d.waitJob(pj.(map[string]any)["job_id"].(string))
		}
	}
	putRoots(previewsDir)

	// 1. Import 2 developable DNGs + 1 JPEG and wait for store ops + async shared publication.
	card := filepath.Join(dir, "card")
	if err := os.MkdirAll(card, 0o700); err != nil {
		t.Fatal(err)
	}
	dng1, emb1 := makeDevelopableDNG(t, 1, color.RGBA{R: 180, G: 60, B: 40, A: 255})
	dng2, _ := makeDevelopableDNG(t, 2, color.RGBA{R: 40, G: 160, B: 90, A: 255})
	if err := os.WriteFile(filepath.Join(card, "RAW_001.DNG"), dng1, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(card, "RAW_002.DNG"), dng2, 0o600); err != nil {
		t.Fatal(err)
	}
	var jpgBuf bytes.Buffer
	im := image.NewRGBA(image.Rect(0, 0, 64, 48))
	for y := 0; y < 48; y++ {
		for x := 0; x < 64; x++ {
			im.SetRGBA(x, y, color.RGBA{R: 30, G: 80, B: 200, A: 255})
		}
	}
	if err := jpeg.Encode(&jpgBuf, im, nil); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(card, "PHOTO_003.JPG"), jpgBuf.Bytes(), 0o600); err != nil {
		t.Fatal(err)
	}

	scanID := d.scan(card, "2026/trip")
	imp := d.ok(202, "POST", "/api/import", map[string]any{"scan_id": scanID})
	if j := d.waitJob(imp["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("import job: %v", j)
	}
	// Wait for inbox store ops to finish so originals live on working root.
	d.eventually("inbox drained", 20*time.Second, func() bool {
		st := d.status()
		return st != nil && st["inbox"].(map[string]any)["count"].(float64) == 0
	})

	assetsRes := d.ok(200, "GET", "/api/assets?sort=name", nil)
	items := assetsRes["items"].([]any)
	if len(items) != 3 {
		t.Fatalf("expected 3 assets, got %d", len(items))
	}
	type assetRef struct {
		id   int64
		name string
		sha  string
	}
	byName := map[string]assetRef{}
	var allIDs []int64
	for _, raw := range items {
		m := raw.(map[string]any)
		ref := assetRef{id: int64(m["id"].(float64)), name: m["name"].(string), sha: m["sha"].(string)}
		byName[ref.name] = ref
		allIDs = append(allIDs, ref.id)
	}
	raw1 := byName["RAW_001.DNG"]
	raw2 := byName["RAW_002.DNG"]
	jpg3 := byName["PHOTO_003.JPG"]

	d.eventually("imported assets published to shared previews", 20*time.Second, func() bool {
		for _, a := range []assetRef{raw1, raw2, jpg3} {
			if !checkSharedMeta(t, previewsDir, cache.Thumbs, a.sha, 0) ||
				!checkSharedMeta(t, previewsDir, cache.Previews, a.sha, 0) {
				return false
			}
		}
		return true
	})

	// 2. Single saved edit (rev 1), bulk paste (rev 1), and reset (rev 2) publish asynchronously.
	e1 := d.ok(200, "PUT", "/api/assets/"+strconv.FormatInt(raw1.id, 10)+"/edit", map[string]any{
		"params": map[string]any{"v": 1, "exposure": 1.25},
		"label":  "Brighten",
	})
	if int64(e1["edit_rev"].(float64)) != 1 {
		t.Fatalf("edit_rev = %v", e1["edit_rev"])
	}
	d.eventually("single edit rev 1 published", 20*time.Second, func() bool {
		return checkSharedMeta(t, previewsDir, cache.Thumbs, raw1.sha, 1) &&
			checkSharedMeta(t, previewsDir, cache.Previews, raw1.sha, 1)
	})

	paste := d.ok(200, "POST", "/api/edits/paste", map[string]any{
		"from":   raw1.id,
		"to":     []int64{raw2.id},
		"groups": []string{"tone"},
	})
	if len(paste["updated"].([]any)) != 1 {
		t.Fatalf("paste result: %v", paste)
	}
	d.eventually("bulk paste rev 1 published", 20*time.Second, func() bool {
		return checkSharedMeta(t, previewsDir, cache.Thumbs, raw2.sha, 1) &&
			checkSharedMeta(t, previewsDir, cache.Previews, raw2.sha, 1)
	})

	e2 := d.ok(200, "PUT", "/api/assets/"+strconv.FormatInt(raw1.id, 10)+"/edit", map[string]any{
		"params":   nil,
		"base_rev": 1,
		"label":    "Reset",
	})
	if int64(e2["edit_rev"].(float64)) != 2 {
		t.Fatalf("reset edit_rev = %v", e2["edit_rev"])
	}
	d.eventually("reset edit rev 2 published", 20*time.Second, func() bool {
		return checkSharedMeta(t, previewsDir, cache.Thumbs, raw1.sha, 2) &&
			checkSharedMeta(t, previewsDir, cache.Previews, raw1.sha, 2)
	})

	// 3. Cold local cache + original root OFFLINE: warm and thumb/preview reads succeed from shared previews!
	if code := d.in.stop(t); code != exitOK {
		t.Fatalf("daemon stop exit %d", code)
	}
	if err := os.RemoveAll(filepath.Join(dir, "cache")); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(dir, "cache"), 0o700); err != nil {
		t.Fatal(err)
	}
	workingOffline := roots["working"] + ".offline"
	if err := os.Rename(roots["working"], workingOffline); err != nil {
		t.Fatal(err)
	}
	workingRestored := false
	defer func() {
		if !workingRestored {
			_ = os.Rename(workingOffline, roots["working"])
		}
	}()

	d = startInProcess(t, dir, roots)
	warm := d.ok(200, "POST", "/api/storage/previews/warm", map[string]any{"ids": allIDs})
	if warm["ok"] != true {
		t.Fatalf("warm: %v", warm)
	}
	for _, tc := range []struct {
		sha string
		rev int64
	}{
		{raw1.sha, 2},
		{raw2.sha, 1},
		{jpg3.sha, 0},
	} {
		for _, kind := range []string{"thumb", "preview"} {
			code, body := d.getImage("/img/" + kind + "/" + tc.sha + "/" + strconv.FormatInt(tc.rev, 10))
			if code != 200 {
				t.Fatalf("cold-cache %s %s rev %d with working offline: HTTP %d (%s)", kind, tc.sha[:8], tc.rev, code, body)
			}
			if _, err := jpeg.DecodeConfig(bytes.NewReader(body)); err != nil {
				t.Fatalf("invalid JPEG for %s %s: %v", kind, tc.sha[:8], err)
			}
		}
	}

	// Bring working root back online and verify Embedded is preserved.
	if err := os.Rename(workingOffline, roots["working"]); err != nil {
		t.Fatal(err)
	}
	workingRestored = true
	d.eventually("working root back online", 10*time.Second, func() bool {
		r := d.ok(200, "GET", "/api/storage/roots", nil)
		for _, item := range r["roots"].([]any) {
			m := item.(map[string]any)
			if m["role"] == "working" && m["state"] == "online" {
				return true
			}
		}
		return false
	})
	code, gotEmb := d.getImage("/img/embedded/" + raw1.sha)
	if code != 200 || !bytes.Equal(gotEmb, emb1) {
		t.Fatalf("GET /img/embedded with previews set: code=%d len=%d (want %d)", code, len(gotEmb), len(emb1))
	}

	// 4. Unset previews root: normal path preserved (warm no-op, build 503, renditions & embedded via develop.Renditions).
	putRoots(nil)
	if warm := d.ok(200, "POST", "/api/storage/previews/warm", map[string]any{"ids": allIDs}); warm["ok"] != true {
		t.Fatalf("warm unset: %v", warm)
	}
	if code, body := d.do("POST", "/api/storage/previews/build", map[string]any{}); code != 503 || body["error"] != "root_offline" {
		t.Fatalf("build unset: %d %v", code, body)
	}
	if code := d.in.stop(t); code != exitOK {
		t.Fatalf("daemon stop exit %d", code)
	}
	// Clear local cache completely and verify unset path regenerates cleanly from originals.
	if err := os.RemoveAll(filepath.Join(dir, "cache")); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(dir, "cache"), 0o700); err != nil {
		t.Fatal(err)
	}
	d = startInProcess(t, dir, roots)
	for _, path := range []string{
		"/img/thumb/" + raw1.sha + "/2",
		"/img/preview/" + raw1.sha + "/2",
		"/img/embedded/" + raw1.sha,
	} {
		code, body := d.getImage(path)
		if code != 200 || len(body) == 0 {
			t.Fatalf("unset fallback %s: code=%d len=%d", path, code, len(body))
		}
	}

	// 5. Backfill: point to a fresh empty previews root and run Build Missing Previews.
	previewsDir2 := filepath.Join(dir, "roots", "previews2")
	if err := os.MkdirAll(previewsDir2, 0o700); err != nil {
		t.Fatal(err)
	}
	putRoots(previewsDir2)
	build := d.ok(202, "POST", "/api/storage/previews/build", map[string]any{})
	bj := d.waitJob(build["job_id"].(string))
	if bj["state"] != "done" {
		t.Fatalf("backfill job: %v", bj)
	}
	bres := bj["result"].(map[string]any)
	if bres["ensured"].(float64) != 3 || bres["failed"].(float64) != 0 {
		t.Fatalf("backfill result: %v", bres)
	}
	for _, tc := range []struct {
		sha string
		rev int64
	}{
		{raw1.sha, 2},
		{raw2.sha, 1},
		{jpg3.sha, 0},
	} {
		if !checkSharedMeta(t, previewsDir2, cache.Thumbs, tc.sha, tc.rev) ||
			!checkSharedMeta(t, previewsDir2, cache.Previews, tc.sha, tc.rev) {
			t.Fatalf("backfill did not publish fresh shared previews for %s rev %d", tc.sha[:8], tc.rev)
		}
	}

	// Safe restart of Build Missing Previews with working offline and cold local cache skips all 3 completed objects.
	if code := d.in.stop(t); code != exitOK {
		t.Fatalf("daemon stop exit %d", code)
	}
	if err := os.RemoveAll(filepath.Join(dir, "cache")); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(dir, "cache"), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(roots["working"], workingOffline); err != nil {
		t.Fatal(err)
	}
	workingRestored = false
	d = startInProcess(t, dir, roots)
	build2 := d.ok(202, "POST", "/api/storage/previews/build", map[string]any{})
	bj2 := d.waitJob(build2["job_id"].(string))
	if bj2["state"] != "done" {
		t.Fatalf("second backfill with working offline: %v", bj2)
	}
	bres2 := bj2["result"].(map[string]any)
	if bres2["ensured"].(float64) != 3 || bres2["failed"].(float64) != 0 {
		t.Fatalf("second backfill result: %v", bres2)
	}
	if code := d.in.stop(t); code != exitOK {
		t.Fatalf("final daemon stop exit %d", code)
	}
}
