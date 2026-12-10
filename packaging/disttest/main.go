// Command disttest is the HTTP half of `make test-dist` (packaging/test-dist.sh, WP-E4): it
// talks to an installed okphotosd the way the UI does and checks that the daemon found its
// bundled okphotoctl.
//
//	disttest fixture DIR                    write DIR/DCIM/100TEST/L1000001.DNG (synthetic)
//	disttest check -base URL -roots DIR -source DIR -version V
//
// check: GET /api/status with the guard header (app, version, pid); the readiness request the
// macOS launcher makes (GET / with only Host); the guard (a mutation without X-OKPhotos is
// refused); PUT /api/storage/roots with three scratch roots; scan and import the source; then
// the imported asset must carry what only okphotoctl can give (camera model from the DNG's
// tags and an embedded preview), and /img/embedded and /img/preview must return JPEGs.
// Every byte of the fixture is made here; no real photo is used.
package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"time"
)

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: disttest fixture DIR | disttest check -base URL -roots DIR -source DIR -version V")
		os.Exit(2)
	}
	var err error
	switch os.Args[1] {
	case "fixture":
		if len(os.Args) != 3 {
			err = errors.New("usage: disttest fixture DIR")
			break
		}
		err = writeFixture(os.Args[2])
	case "check":
		fs := flag.NewFlagSet("check", flag.ExitOnError)
		base := fs.String("base", "", "daemon URL, http://127.0.0.1:PORT")
		roots := fs.String("roots", "", "directory for the three scratch storage roots")
		source := fs.String("source", "", "import source directory (disttest fixture)")
		version := fs.String("version", "", "expected version in GET /api/status")
		fs.Parse(os.Args[2:])
		err = check(*base, *roots, *source, *version)
	default:
		err = fmt.Errorf("unknown command %q", os.Args[1])
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "disttest:", err)
		os.Exit(1)
	}
}

// ---- the fixture: a DNG in the shape of a Leica Q2 file ----------------------------------

type entry struct {
	tag, typ uint16
	count    uint32
	val      []byte // literal value, or nil when ref is set
	ref      func() uint32
}

type ifd struct{ entries []entry }

func le16(v ...uint16) []byte {
	b := make([]byte, 2*len(v))
	for i, x := range v {
		binary.LittleEndian.PutUint16(b[2*i:], x)
	}
	return b
}

func le32(v ...uint32) []byte {
	b := make([]byte, 4*len(v))
	for i, x := range v {
		binary.LittleEndian.PutUint32(b[4*i:], x)
	}
	return b
}

func (d *ifd) short(tag uint16, v ...uint16) {
	d.entries = append(d.entries, entry{tag: tag, typ: 3, count: uint32(len(v)), val: le16(v...)})
}
func (d *ifd) long(tag uint16, v ...uint32) {
	d.entries = append(d.entries, entry{tag: tag, typ: 4, count: uint32(len(v)), val: le32(v...)})
}
func (d *ifd) ascii(tag uint16, s string) {
	v := append([]byte(s), 0)
	d.entries = append(d.entries, entry{tag: tag, typ: 2, count: uint32(len(v)), val: v})
}
func (d *ifd) raw(tag, typ uint16, v []byte) {
	d.entries = append(d.entries, entry{tag: tag, typ: typ, count: uint32(len(v)), val: v})
}
func (d *ifd) rational(tag uint16, num, den uint32) {
	d.entries = append(d.entries, entry{tag: tag, typ: 5, count: 1, val: le32(num, den)})
}
func (d *ifd) offset(tag uint16, at func() uint32) {
	d.entries = append(d.entries, entry{tag: tag, typ: 4, count: 1, ref: at})
}

// fixtureDNG lays out IFD0 (camera tags, SubIFDs: raw and preview, Exif IFD), the IFDs, their
// out-of-line values, then the preview JPEG and the raw data (as internal/ingest's fixtures do).
func fixtureDNG() ([]byte, error) {
	const pw, ph, rw, rh = 192, 128, 64, 48
	img := image.NewRGBA(image.Rect(0, 0, pw, ph))
	for y := 0; y < ph; y++ {
		for x := 0; x < pw; x++ {
			img.Set(x, y, color.RGBA{uint8(x * 255 / pw), uint8(y * 255 / ph), 128, 255})
		}
	}
	var jb bytes.Buffer
	if err := jpeg.Encode(&jb, img, &jpeg.Options{Quality: 90}); err != nil {
		return nil, err
	}
	preview := jb.Bytes()
	rawData := make([]byte, rw*rh*14/8)
	for i := range rawData {
		rawData[i] = byte(i * 7)
	}

	ifd0, rawIFD, prevIFD, exif := &ifd{}, &ifd{}, &ifd{}, &ifd{}
	ifds := []*ifd{ifd0, rawIFD, prevIFD, exif}
	var ifdOff [4]uint32
	var previewOff, rawOff uint32

	ifd0.long(0x00FE, 1)
	ifd0.ascii(0x010F, "OKTEST CAMERA AG")
	ifd0.ascii(0x0110, "LEICA Q2")
	ifd0.short(0x0112, 1)
	ifd0.entries = append(ifd0.entries, entry{tag: 0x014A, typ: 4, count: 2}) // SubIFDs, filled below
	ifd0.offset(0x8769, func() uint32 { return ifdOff[3] })
	ifd0.raw(0xC612, 1, []byte{1, 4, 0, 0})

	rawIFD.long(0x00FE, 0)
	rawIFD.long(0x0100, rw)
	rawIFD.long(0x0101, rh)
	rawIFD.short(0x0102, 14)
	rawIFD.short(0x0103, 1)
	rawIFD.short(0x0106, 32803)
	rawIFD.offset(0x0111, func() uint32 { return rawOff })
	rawIFD.short(0x0115, 1)
	rawIFD.long(0x0116, rh)
	rawIFD.long(0x0117, uint32(len(rawData)))
	rawIFD.short(0x828D, 2, 2)
	rawIFD.raw(0x828E, 1, []byte{0, 1, 1, 2})
	rawIFD.short(0xC61D, 16383)

	prevIFD.long(0x00FE, 1)
	prevIFD.long(0x0100, pw)
	prevIFD.long(0x0101, ph)
	prevIFD.short(0x0103, 7)
	prevIFD.offset(0x0111, func() uint32 { return previewOff })
	prevIFD.long(0x0117, uint32(len(preview)))

	exif.rational(0x829A, 1, 250)
	exif.rational(0x829D, 17, 10)
	exif.short(0x8827, 400)
	exif.ascii(0x9003, "2026:01:02 03:04:05")
	exif.rational(0x920A, 28, 1)

	// Layout: header, IFDs, out-of-line values, preview, raw.
	off := uint32(8)
	for i, d := range ifds {
		ifdOff[i] = off
		off += 2 + 12*uint32(len(d.entries)) + 4
	}
	subIFDs := func() []byte { return le32(ifdOff[1], ifdOff[2]) }
	extOff := map[[2]int]uint32{}
	for i, d := range ifds {
		for j, e := range d.entries {
			size := len(e.val)
			if e.tag == 0x014A {
				size = 8
			}
			if size > 4 {
				extOff[[2]int{i, j}] = off
				off += uint32(size+1) &^ 1
			}
		}
	}
	previewOff = off
	off += uint32(len(preview))
	rawOff = off
	off += uint32(len(rawData))

	out := make([]byte, off)
	copy(out, []byte{'I', 'I', 42, 0})
	binary.LittleEndian.PutUint32(out[4:], ifdOff[0])
	for i, d := range ifds {
		q := out[ifdOff[i]:]
		binary.LittleEndian.PutUint16(q, uint16(len(d.entries)))
		for j, e := range d.entries {
			eq := q[2+12*j:]
			binary.LittleEndian.PutUint16(eq, e.tag)
			binary.LittleEndian.PutUint16(eq[2:], e.typ)
			binary.LittleEndian.PutUint32(eq[4:], e.count)
			val := e.val
			if e.tag == 0x014A {
				val = subIFDs()
			}
			if e.ref != nil {
				val = le32(e.ref())
			}
			if at, ok := extOff[[2]int{i, j}]; ok {
				binary.LittleEndian.PutUint32(eq[8:], at)
				copy(out[at:], val)
			} else {
				copy(eq[8:], val)
			}
		}
	}
	copy(out[previewOff:], preview)
	copy(out[rawOff:], rawData)
	return out, nil
}

func writeFixture(dir string) error {
	b, err := fixtureDNG()
	if err != nil {
		return err
	}
	d := filepath.Join(dir, "DCIM", "100TEST")
	if err := os.MkdirAll(d, 0o755); err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(d, "L1000001.DNG"), b, 0o644)
}

// ---- the HTTP check ----------------------------------------------------------------------

type client struct {
	base string
	http *http.Client
}

func (c *client) do(method, path string, body any, guard bool) (int, http.Header, []byte, error) {
	var rd io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			return 0, nil, nil, err
		}
		rd = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, c.base+path, rd)
	if err != nil {
		return 0, nil, nil, err
	}
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if guard {
		req.Header.Set("X-OKPhotos", "1")
	}
	res, err := c.http.Do(req)
	if err != nil {
		return 0, nil, nil, err
	}
	defer res.Body.Close()
	b, err := io.ReadAll(res.Body)
	return res.StatusCode, res.Header, b, err
}

// json does a guarded request and decodes a JSON answer with the wanted status.
func (c *client) json(method, path string, body any, want int) (map[string]any, error) {
	code, _, b, err := c.do(method, path, body, true)
	if err != nil {
		return nil, fmt.Errorf("%s %s: %w", method, path, err)
	}
	if code != want {
		return nil, fmt.Errorf("%s %s: status %d, want %d: %s", method, path, code, want, b)
	}
	var m map[string]any
	if err := json.Unmarshal(b, &m); err != nil {
		return nil, fmt.Errorf("%s %s: %w", method, path, err)
	}
	return m, nil
}

// job waits for a job to end and returns its result; a job that does not end "done" fails.
func (c *client) job(id string, limit time.Duration) (map[string]any, error) {
	end := time.Now().Add(limit)
	for time.Now().Before(end) {
		m, err := c.json("GET", "/api/jobs/"+id, nil, 200)
		if err != nil {
			return nil, err
		}
		j, _ := m["job"].(map[string]any)
		switch j["state"] {
		case "done":
			r, _ := j["result"].(map[string]any)
			return r, nil
		case "failed", "cancelled", "interrupted":
			return nil, fmt.Errorf("job %s ended %v: %v", id, j["state"], j["error"])
		}
		time.Sleep(100 * time.Millisecond)
	}
	return nil, fmt.Errorf("job %s did not end within %s", id, limit)
}

func (c *client) image(path string) error {
	code, h, b, err := c.do("GET", path, nil, true)
	if err != nil {
		return err
	}
	if code != 200 || h.Get("Content-Type") != "image/jpeg" || len(b) < 4 || b[0] != 0xFF || b[1] != 0xD8 {
		return fmt.Errorf("GET %s: status %d, type %q, %d bytes: %.200s", path, code, h.Get("Content-Type"), len(b), b)
	}
	if _, err := jpeg.DecodeConfig(bytes.NewReader(b)); err != nil {
		return fmt.Errorf("GET %s: not a JPEG: %w", path, err)
	}
	fmt.Printf("disttest: %s: %d-byte JPEG\n", path, len(b))
	return nil
}

func check(base, roots, source, version string) error {
	if base == "" || roots == "" || source == "" || version == "" {
		return errors.New("check needs -base, -roots, -source and -version")
	}
	c := &client{base: strings.TrimSuffix(base, "/"), http: &http.Client{Timeout: 60 * time.Second}}

	st, err := c.json("GET", "/api/status", nil, 200)
	if err != nil {
		return err
	}
	if st["app"] != "okphotos" || st["version"] != version {
		return fmt.Errorf("status: app %v version %v, want okphotos %s", st["app"], st["version"], version)
	}
	fmt.Printf("disttest: status: okphotos %v, api %v, pid %v, core %v\n", st["version"], st["api"], st["pid"], st["core"])

	// The macOS launcher's readiness probe sends exactly this (macos/Launcher.m httpReady).
	if code, _, _, err := c.do("GET", "/", nil, false); err != nil || code != 200 {
		return fmt.Errorf("GET / without the guard header: status %d, %v (the launchers' readiness probe needs 200)", code, err)
	}
	// The guard: a mutation without X-OKPhotos is refused.
	if code, _, b, err := c.do("PUT", "/api/storage/roots", map[string]any{}, false); err != nil || code != 403 {
		return fmt.Errorf("PUT without X-OKPhotos: status %d (want 403), %v: %s", code, err, b)
	}

	paths := map[string]any{"create_markers": true}
	for _, role := range []string{"working", "picked", "backup"} {
		d := filepath.Join(roots, role)
		if err := os.MkdirAll(d, 0o700); err != nil {
			return err
		}
		paths[role] = d
	}
	r, err := c.json("PUT", "/api/storage/roots", paths, 200)
	if err != nil {
		return err
	}
	pjs, _ := r["probe_jobs"].([]any)
	for _, pj := range pjs {
		if _, err := c.job(pj.(map[string]any)["job_id"].(string), 60*time.Second); err != nil {
			return err
		}
	}

	sc, err := c.json("POST", "/api/import/scan", map[string]any{"source": source, "dest_folder": "disttest"}, 202)
	if err != nil {
		return err
	}
	if _, err := c.job(sc["job_id"].(string), 60*time.Second); err != nil {
		return err
	}
	im, err := c.json("POST", "/api/import", map[string]any{"scan_id": sc["scan_id"]}, 202)
	if err != nil {
		return err
	}
	res, err := c.job(im["job_id"].(string), 120*time.Second)
	if err != nil {
		return err
	}
	if n, _ := res["imported"].(float64); n != 1 {
		return fmt.Errorf("import result: %v", res)
	}
	fid, _ := res["dest_folder_id"].(float64)
	list, err := c.json("GET", fmt.Sprintf("/api/assets?folder=%d&recursive=1", int(fid)), nil, 200)
	if err != nil {
		return err
	}
	items, _ := list["items"].([]any)
	if len(items) != 1 {
		return fmt.Errorf("assets in the import folder: %d, want 1: %v", len(items), list)
	}
	a := items[0].(map[string]any)
	fmt.Printf("disttest: imported %v: kind %v, model %q, %vx%v, embedded %v, develop %v\n",
		a["name"], a["kind"], a["model"], a["width"], a["height"], a["embedded"], a["develop"])
	// Only okphotoctl (meta in a child process) reads the model and the embedded preview.
	if a["kind"] != "raw" || a["model"] != "LEICA Q2" || a["embedded"] == nil {
		return fmt.Errorf("the asset has no metadata from okphotoctl (was it found?): %v", a)
	}
	sha, _ := a["sha"].(string)
	rev, _ := a["edit_rev"].(float64)
	if err := c.image("/img/embedded/" + sha); err != nil {
		return err
	}
	if err := c.image(fmt.Sprintf("/img/thumb/%s/%d", sha, int(rev))); err != nil {
		return err
	}
	if err := c.image(fmt.Sprintf("/img/preview/%s/%d", sha, int(rev))); err != nil {
		return err
	}
	fmt.Println("disttest: check passed")
	return nil
}
