// Package exportcheck checks okp_export (WP-A8b) from the outside, through okphotoctl, with
// readers that are not the core's own: Go's image/jpeg, internal/filecheck (a TIFF, EXIF and ICC
// reader written for these tests), Go's compress/zlib, and, when this machine has them, Python
// Pillow with libtiff and Little CMS, and lcms2's tificc. A missing tool skips its part.
//
// Tolerances (stated once, checked below):
//
//   - TIFF16 export, no sharpening: equal to `okphotoctl render --format rgb16` of the same
//     params, sample for sample.
//   - TIFF8 export: within 1 code of `render --format ppm`, on at most 0.5 % of the samples
//     (both dither the same way; the export quantises the 16-bit render).
//   - JPEG export, quality 95, 4:4:4: at least 40 dB PSNR against the PPM render (Go decode).
//   - A TIFF the core reads, exported at full size without sharpening: equal to its pixels.
package exportcheck

import (
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/jpeg"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"okphotos/core/tests/helpers/filecheck"
)

func ctl(t testing.TB) string {
	t.Helper()
	p := os.Getenv("OKPHOTOS_CTL")
	if p == "" {
		t.Skip("OKPHOTOS_CTL is not set; run through `make test`")
	}
	return p
}

type ctlError struct {
	Exit    int
	Name    string `json:"error"`
	Message string `json:"message"`
}

func (e *ctlError) Error() string { return fmt.Sprintf("exit %d: %s: %s", e.Exit, e.Name, e.Message) }

// run runs okphotoctl; a death by signal fails the test (a crash in the core).
func run(t testing.TB, args ...string) ([]byte, error) {
	t.Helper()
	cmd := exec.Command(ctl(t), args...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	err := cmd.Run()
	if err == nil {
		return stdout.Bytes(), nil
	}
	var ee *exec.ExitError
	if !errors.As(err, &ee) || ee.ExitCode() < 0 {
		t.Fatalf("okphotoctl %s: %v %s", args[0], err, stderr.String())
	}
	ce := &ctlError{Exit: ee.ExitCode()}
	_ = json.Unmarshal(stderr.Bytes(), ce)
	return nil, ce
}

func mustRun(t testing.TB, args ...string) []byte {
	t.Helper()
	out, err := run(t, args...)
	if err != nil {
		t.Fatalf("okphotoctl %v: %v", args, err)
	}
	return out
}

func readFile(t testing.TB, p string) []byte {
	t.Helper()
	b, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

// readPPM loads a binary P6 file.
func readPPM(t testing.TB, p string) (w, h int, pix []byte) {
	t.Helper()
	b := readFile(t, p)
	var maxv int
	n, err := fmt.Sscanf(string(b[:min(len(b), 64)]), "P6\n%d %d\n%d\n", &w, &h, &maxv)
	if n != 3 || err != nil {
		t.Fatalf("ppm header: %v", err)
	}
	return w, h, b[len(b)-w*h*3:]
}

func psnr(a, b []byte) float64 {
	var se float64
	for i := range a {
		d := float64(a[i]) - float64(b[i])
		se += d * d
	}
	if se == 0 {
		return math.Inf(1)
	}
	return 10 * math.Log10(255*255/(se/float64(len(a))))
}

func rgbOf(img image.Image) []byte {
	b := img.Bounds()
	out := make([]byte, 0, b.Dx()*b.Dy()*3)
	for y := b.Min.Y; y < b.Max.Y; y++ {
		for x := b.Min.X; x < b.Max.X; x++ {
			r, g, bl, _ := img.At(x, y).RGBA()
			out = append(out, byte(r>>8), byte(g>>8), byte(bl>>8))
		}
	}
	return out
}

// TestExportMatchesRender: the exported pixels against okphotoctl render of the same params.
func TestExportMatchesRender(t *testing.T) {
	ctl(t)
	dir := t.TempDir()
	for _, params := range []string{`{"sharpen":{"amount":0}}`, `{"look":"linear","exposure":0.4,"saturation":30,"crop":{"x":0.1,"y":0,"w":0.8,"h":0.9,"angle":0},"rotate":270}`} {
		src := "synthetic:400x300"
		mustRun(t, "render", src, "--params", params, "--format", "ppm", "--out", filepath.Join(dir, "r.ppm"))
		mustRun(t, "render", src, "--params", params, "--format", "rgb16", "--out", filepath.Join(dir, "r.rgb16"))
		w, h, ref8 := readPPM(t, filepath.Join(dir, "r.ppm"))
		ref16 := readFile(t, filepath.Join(dir, "r.rgb16"))

		mustRun(t, "export", src, "--params", params, "--no-sharpen", "--format", "tiff16", "--out", filepath.Join(dir, "e16.tif"))
		im, err := filecheck.DecodeTIFF(readFile(t, filepath.Join(dir, "e16.tif")))
		if err != nil || im.Width != w || im.Height != h || im.Bits != 16 {
			t.Fatalf("%s: tiff16 %v", params, err)
		}
		for i, v := range im.Pix {
			if want := binary.NativeEndian.Uint16(ref16[2*i:]); v != want {
				t.Fatalf("%s: tiff16 sample %d = %d, render %d", params, i, v, want)
			}
		}
		mustRun(t, "export", src, "--params", params, "--no-sharpen", "--format", "tiff8", "--out", filepath.Join(dir, "e8.tif"))
		im, err = filecheck.DecodeTIFF(readFile(t, filepath.Join(dir, "e8.tif")))
		if err != nil || im.Bits != 8 {
			t.Fatal(err)
		}
		off := 0
		for i, v := range im.Pix {
			if d := int(v) - int(ref8[i]); d < -1 || d > 1 {
				t.Fatalf("%s: tiff8 sample %d = %d, render %d", params, i, v, ref8[i])
			} else if d != 0 {
				off++
			}
		}
		if off*200 > len(im.Pix) {
			t.Fatalf("%s: tiff8: %d of %d samples differ by one", params, off, len(im.Pix))
		}
		mustRun(t, "export", src, "--params", params, "--no-sharpen", "--quality", "95", "--subsampling", "444", "--out", filepath.Join(dir, "e.jpg"))
		j, err := jpeg.Decode(bytes.NewReader(readFile(t, filepath.Join(dir, "e.jpg"))))
		if err != nil || j.Bounds().Dx() != w || j.Bounds().Dy() != h {
			t.Fatalf("%s: jpeg %v", params, err)
		}
		if p := psnr(rgbOf(j), ref8); p < 40 {
			t.Fatalf("%s: jpeg PSNR %.1f dB, want >= 40", params, p)
		} else {
			t.Logf("%s: tiff16 equal, tiff8 %d samples off by one, jpeg %.1f dB", params, off, p)
		}
	}
}

// writeDNG writes a small developable DNG (Leica Q2 profile) with Exif and GPS directories, a
// MakerNote and a serial number (which an export must drop), and orientation 6.
func writeDNG(t testing.TB, path string, w, h int) {
	t.Helper()
	le := binary.LittleEndian
	type ent struct {
		tag, typ uint16
		count    uint32
		val      []byte
		ptr      int // 1: Exif IFD, 2: GPS IFD, 3: pixel data
	}
	u16 := func(v ...uint16) []byte {
		b := make([]byte, 2*len(v))
		for i, x := range v {
			le.PutUint16(b[2*i:], x)
		}
		return b
	}
	u32 := func(v ...uint32) []byte {
		b := make([]byte, 4*len(v))
		for i, x := range v {
			le.PutUint32(b[4*i:], x)
		}
		return b
	}
	asc := func(s string) []byte { return append([]byte(s), 0) }
	rat := u32
	pix := make([]byte, w*h*2)
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			v := 1200 + 6000*(0.5+0.5*math.Sin(float64(x)*0.11+float64(y)*0.05))
			if (x/9+y/7)%2 == 1 {
				v *= 1.3
			}
			le.PutUint16(pix[2*(y*w+x):], uint16(math.Min(v, 16383)))
		}
	}
	ifd0 := []ent{
		{0x00FE, 4, 1, u32(0), 0}, {0x0100, 4, 1, u32(uint32(w)), 0}, {0x0101, 4, 1, u32(uint32(h)), 0},
		{0x0102, 3, 1, u16(16), 0}, {0x0103, 3, 1, u16(1), 0}, {0x0106, 3, 1, u16(32803), 0},
		{0x010F, 2, 7, asc("OKTEST"), 0}, {0x0110, 2, 9, asc("LEICA Q2"), 0}, {0x0111, 4, 1, u32(0), 3},
		{0x0112, 3, 1, u16(6), 0}, {0x0115, 3, 1, u16(1), 0}, {0x0116, 4, 1, u32(uint32(h)), 0},
		{0x0117, 4, 1, u32(uint32(len(pix))), 0}, {0x828D, 3, 2, u16(2, 2), 0}, {0x828E, 1, 4, []byte{0, 1, 1, 2}, 0},
		{0x8769, 4, 1, u32(0), 1}, {0x8825, 4, 1, u32(0), 2}, {0xC612, 1, 4, []byte{1, 4, 0, 0}, 0},
		{0xC619, 3, 2, u16(2, 2), 0}, {0xC61A, 3, 4, u16(512, 512, 512, 512), 0}, {0xC61D, 4, 1, u32(16383), 0},
		{0xC628, 5, 3, rat(5000, 10000, 10000, 10000, 6250, 10000), 0},
	}
	exif := []ent{
		{0x829A, 5, 1, rat(1, 250), 0}, {0x829D, 5, 1, rat(17, 10), 0}, {0x8827, 3, 1, u16(400), 0},
		{0x9003, 2, 20, asc("2026:01:02 03:04:05"), 0}, {0x9011, 2, 7, asc("+09:00"), 0},
		{0x920A, 5, 1, rat(28, 1), 0}, {0x927C, 7, 8, []byte("MAKERNOT"), 0}, {0xA431, 2, 6, asc("12345"), 0},
		{0xA434, 2, 16, asc("OKTEST 1:1.7/28"), 0},
	}
	gps := []ent{
		{0x0000, 1, 4, []byte{2, 3, 0, 0}, 0}, {0x0001, 2, 2, asc("N"), 0}, {0x0002, 5, 3, rat(35, 1, 39, 1, 2952, 100), 0},
		{0x0003, 2, 2, asc("E"), 0}, {0x0004, 5, 3, rat(139, 1, 41, 1, 3000, 100), 0},
	}
	ifds := [][]ent{ifd0, exif, gps}
	size := func(es []ent) int {
		n := 2 + 12*len(es) + 4
		for _, e := range es {
			if len(e.val) > 4 {
				n += (len(e.val) + 1) &^ 1
			}
		}
		return n
	}
	start := []int{8, 8 + size(ifd0), 8 + size(ifd0) + size(exif)}
	pixOff := start[2] + size(gps)
	out := make([]byte, pixOff+len(pix))
	copy(out, "II*\x00")
	le.PutUint32(out[4:], 8)
	for k, es := range ifds {
		p := start[k]
		val := p + 2 + 12*len(es) + 4
		le.PutUint16(out[p:], uint16(len(es)))
		for i, e := range es {
			q := out[p+2+12*i:]
			le.PutUint16(q, e.tag)
			le.PutUint16(q[2:], e.typ)
			le.PutUint32(q[4:], e.count)
			switch {
			case e.ptr == 3:
				le.PutUint32(q[8:], uint32(pixOff))
			case e.ptr > 0:
				le.PutUint32(q[8:], uint32(start[e.ptr]))
			case len(e.val) <= 4:
				copy(q[8:], e.val)
			default:
				le.PutUint32(q[8:], uint32(val))
				copy(out[val:], e.val)
				val += (len(e.val) + 1) &^ 1
			}
		}
	}
	copy(out[pixOff:], pix)
	if err := os.WriteFile(path, out, 0o600); err != nil {
		t.Fatal(err)
	}
}

func checkExif(t testing.TB, what string, b []byte, w, h int, gps bool) {
	t.Helper()
	d, err := filecheck.ParseDir(b)
	if err != nil {
		t.Fatalf("%s: exif: %v", what, err)
	}
	str := func(ifd filecheck.IFD, tag uint16) string {
		if e, ok := ifd[tag]; ok {
			return d.String(e)
		}
		return ""
	}
	if str(d.IFD0, 0x010F) != "OKTEST" || str(d.IFD0, 0x0110) != "LEICA Q2" || !strings.HasPrefix(str(d.IFD0, 0x0131), "OKPhotos ") {
		t.Fatalf("%s: make / model / software %q %q %q", what, str(d.IFD0, 0x010F), str(d.IFD0, 0x0110), str(d.IFD0, 0x0131))
	}
	if e, ok := d.IFD0[0x0112]; !ok || d.Uint(e, 0) != 1 {
		t.Fatalf("%s: orientation not 1", what)
	}
	if d.ChainLen != 1 || d.Exif == nil {
		t.Fatalf("%s: %d IFDs in the chain, exif %v", what, d.ChainLen, d.Exif != nil)
	}
	if str(d.Exif, 0x9003) != "2026:01:02 03:04:05" || str(d.Exif, 0x9011) != "+09:00" || str(d.Exif, 0xA434) != "OKTEST 1:1.7/28" {
		t.Fatalf("%s: dates / lens", what)
	}
	if e := d.Exif[0x8827]; d.Uint(e, 0) != 400 || d.Rational(d.Exif[0x829A], 0) != 1.0/250 || d.Rational(d.Exif[0x829D], 0) != 1.7 {
		t.Fatalf("%s: exposure", what)
	}
	if int(d.Uint(d.Exif[0xA002], 0)) != w || int(d.Uint(d.Exif[0xA003], 0)) != h || d.Uint(d.Exif[0xA001], 0) != 1 {
		t.Fatalf("%s: pixel dimensions / colour space", what)
	}
	if _, ok := d.Exif[0x927C]; ok {
		t.Fatalf("%s: MakerNote kept", what)
	}
	if _, ok := d.Exif[0xA431]; ok {
		t.Fatalf("%s: serial number kept", what)
	}
	if gps != (d.GPS != nil) {
		t.Fatalf("%s: GPS %v, want %v", what, d.GPS != nil, gps)
	}
	if gps && (str(d.GPS, 1) != "N" || d.Rational(d.GPS[2], 2) != 29.52) {
		t.Fatalf("%s: GPS values", what)
	}
}

func checkICC(t testing.TB, what string, icc []byte) {
	t.Helper()
	p, err := filecheck.ParseICC(icc)
	if err != nil {
		t.Fatalf("%s: %v", what, err)
	}
	if p.Version != 0x02100000 || p.Class != "mntr" || p.Space != "RGB " || p.PCS != "XYZ " || p.Description != "sRGB IEC61966-2.1" {
		t.Fatalf("%s: icc header %+v", what, p)
	}
	for _, tag := range []string{"desc", "cprt", "wtpt", "rTRC", "gTRC", "bTRC"} {
		if p.Tags[tag] == nil {
			t.Fatalf("%s: icc has no %s", what, tag)
		}
	}
	// The colorants sum to the D50 PCS white (to s15Fixed16 rounding).
	for j, want := range []float64{0.9642, 1, 0.8249} {
		if s := p.Colorant[0][j] + p.Colorant[1][j] + p.Colorant[2][j]; math.Abs(s-want) > 2.0/65536 {
			t.Fatalf("%s: colorants sum %v, want %v", what, s, want)
		}
	}
}

func python(t testing.TB) string {
	py, err := exec.LookPath("python3")
	if err != nil {
		return ""
	}
	if exec.Command(py, "-I", "-c", "import PIL.Image, PIL.ImageCms, PIL.features; assert PIL.features.check('libtiff')").Run() != nil {
		return ""
	}
	return py
}

// pyOracle reads an exported file with Pillow (libtiff, libjpeg, Little CMS): its size, a few
// EXIF tags, the profile's description, and how far converting it through its own profile to
// Little CMS's built-in sRGB moves the pixels.
const pyOracle = `
import sys, io, json
from PIL import Image, ImageCms
im = Image.open(sys.argv[1]); im.load()
ex = im.getexif(); sub = ex.get_ifd(0x8769); gps = ex.get_ifd(0x8825)
icc = im.info.get('icc_profile')
out = {'size': im.size, 'mode': im.mode, 'make': ex.get(271), 'model': ex.get(272), 'orientation': ex.get(274),
       'dto': sub.get(36867), 'iso': sub.get(34855), 'gps': len(gps), 'desc': None, 'moved': None}
if icc:
    prof = ImageCms.ImageCmsProfile(io.BytesIO(icc))
    out['desc'] = ImageCms.getProfileDescription(prof).strip()
    rgb = im.convert('RGB')
    conv = ImageCms.profileToProfile(rgb, prof, ImageCms.createProfile('sRGB'), outputMode='RGB')
    a, b = rgb.tobytes(), conv.tobytes()
    out['moved'] = max(abs(x - y) for x, y in zip(a, b))
print(json.dumps(out))
`

type pyResult struct {
	Size        [2]int `json:"size"`
	Mode        string
	Make, Model string
	Orientation int
	DTO         string `json:"dto"`
	ISO         int    `json:"iso"`
	GPS         int    `json:"gps"`
	Desc        string `json:"desc"`
	Moved       *int   `json:"moved"`
}

// TestExportMetadata: ICC and EXIF of JPEG and TIFF exports of a DNG, read by filecheck and,
// when available, by Pillow / Little CMS and tificc.
func TestExportMetadata(t *testing.T) {
	ctl(t)
	dir := t.TempDir()
	dng := filepath.Join(dir, "in.dng")
	writeDNG(t, dng, 120, 80)
	py := python(t)
	for _, c := range []struct {
		format, metadata string
		gps              bool
	}{{"jpeg", "all", true}, {"jpeg", "no_gps", false}, {"tiff8", "all", true}, {"tiff16", "no_gps", false}} {
		out := filepath.Join(dir, "out-"+c.format+"-"+c.metadata)
		mustRun(t, "export", dng, "--format", c.format, "--metadata", c.metadata, "--out", out)
		b := readFile(t, out)
		// Orientation 6: 120 x 80 sensor pixels develop to 80 x 120.
		var exif, icc []byte
		if c.format == "jpeg" {
			var w, h int
			var err error
			exif, icc, w, h, err = filecheck.JPEGSegments(b)
			if err != nil || w != 80 || h != 120 {
				t.Fatalf("%s: %v %dx%d", out, err, w, h)
			}
			if _, err := jpeg.Decode(bytes.NewReader(b)); err != nil {
				t.Fatal(err)
			}
		} else {
			im, err := filecheck.DecodeTIFF(b)
			if err != nil || im.Width != 80 || im.Height != 120 {
				t.Fatalf("%s: %v", out, err)
			}
			exif, icc = b, im.ICC
		}
		checkExif(t, c.format+" "+c.metadata, exif, 80, 120, c.gps)
		checkICC(t, c.format+" "+c.metadata, icc)
		if py != "" && c.format != "tiff16" { // Pillow reads 16-bit RGB TIFF only partly
			cmd := exec.Command(py, "-I", "-c", pyOracle, out)
			res, err := cmd.Output()
			if err != nil {
				t.Fatalf("pillow: %v", err)
			}
			var r pyResult
			if err := json.Unmarshal(res, &r); err != nil {
				t.Fatal(err)
			}
			if r.Size != [2]int{80, 120} || r.Make != "OKTEST" || r.Model != "LEICA Q2" || r.Orientation != 1 ||
				r.DTO != "2026:01:02 03:04:05" || r.ISO != 400 || (r.GPS > 0) != c.gps || r.Desc != "sRGB IEC61966-2.1" ||
				r.Moved == nil || *r.Moved > 1 {
				t.Fatalf("pillow / lcms oracle on %s: %+v", c.format, r)
			}
			t.Logf("pillow + lcms: %s %s read back; converting through the embedded profile to lcms sRGB moves pixels by at most %d", c.format, c.metadata, *r.Moved)
		}
	}
	if py == "" {
		t.Log("python3 with Pillow (libtiff, lcms) not found: oracle skipped")
	}
	if tificc, err := exec.LookPath("tificc"); err == nil {
		// lcms2's tificc converts each TIFF from its embedded profile to lcms's built-in sRGB,
		// relative colorimetric, without a precalculated transform.
		for _, c := range []struct{ in, depth string }{{"out-tiff8-all", "-w8"}, {"out-tiff16-no_gps", "-w16"}} {
			in := filepath.Join(dir, c.in)
			conv := filepath.Join(dir, "tificc.tif")
			if out, err := exec.Command(tificc, c.depth, "-c0", "-t1", in, conv).CombinedOutput(); err != nil {
				t.Fatalf("tificc: %v %s", err, out)
			}
			a, errA := filecheck.DecodeTIFF(readFile(t, in))
			bb, errB := filecheck.DecodeTIFF(readFile(t, conv))
			if errA != nil || errB != nil || len(a.Pix) != len(bb.Pix) {
				t.Fatalf("tificc output: %v %v", errA, errB)
			}
			worst := 0
			for i := range a.Pix {
				worst = max(worst, int(math.Abs(float64(a.Pix[i])-float64(bb.Pix[i]))))
			}
			limit := 1
			if c.depth == "-w16" {
				limit = 16 // lcms 16-bit pipeline against the profile curve: 0.025 %
			}
			if worst > limit {
				t.Fatalf("tificc %s moved pixels by %d", c.in, worst)
			}
			t.Logf("tificc %s: embedded profile -> sRGB moves samples by at most %d", c.in, worst)
		}
	} else {
		t.Log("tificc not found: oracle skipped")
	}
}

// zlibTIFF writes an RGB or grey TIFF with Deflate made by Go's compress/zlib (dynamic Huffman
// codes, real LZ77 matches, any level), predictor 1 or 2, either byte order, strips of rps rows.
func zlibTIFF(w, h, spp, bits, level, pred, rps int, order binary.ByteOrder, pix []uint16) []byte {
	bps := bits / 8
	var strips [][]byte
	for y0 := 0; y0 < h; y0 += rps {
		var raw bytes.Buffer
		for y := y0; y < min(h, y0+rps); y++ {
			for i := 0; i < w*spp; i++ {
				v := pix[y*w*spp+i]
				if pred == 2 && i >= spp {
					v -= pix[y*w*spp+i-spp]
				}
				if bps == 1 {
					raw.WriteByte(byte(v))
				} else {
					var b [2]byte
					order.PutUint16(b[:], v)
					raw.Write(b[:])
				}
			}
		}
		var c bytes.Buffer
		zw, _ := zlib.NewWriterLevel(&c, level)
		zw.Write(raw.Bytes())
		zw.Close()
		strips = append(strips, c.Bytes())
	}
	type ent struct {
		tag, typ uint16
		vals     []uint32
	}
	photometric := uint32(2)
	if spp == 1 {
		photometric = 1
	}
	bpsv := make([]uint32, spp)
	for i := range bpsv {
		bpsv[i] = uint32(bits)
	}
	offs, lens := make([]uint32, len(strips)), make([]uint32, len(strips))
	es := []ent{{256, 4, []uint32{uint32(w)}}, {257, 4, []uint32{uint32(h)}}, {258, 3, bpsv}, {259, 3, []uint32{8}},
		{262, 3, []uint32{photometric}}, {273, 4, offs}, {277, 3, []uint32{uint32(spp)}}, {278, 4, []uint32{uint32(rps)}},
		{279, 4, lens}, {317, 3, []uint32{uint32(pred)}}}
	ifdLen := 2 + 12*len(es) + 4
	pos := 8 + ifdLen
	valOff := make([]int, len(es))
	for i, e := range es {
		sz := len(e.vals) * map[uint16]int{3: 2, 4: 4}[e.typ]
		if sz > 4 {
			valOff[i] = pos
			pos += (sz + 1) &^ 1
		}
	}
	for i, s := range strips {
		offs[i], lens[i] = uint32(pos), uint32(len(s))
		pos += len(s)
	}
	out := make([]byte, pos)
	if order == binary.BigEndian {
		copy(out, "MM")
	} else {
		copy(out, "II")
	}
	order.PutUint16(out[2:], 42)
	order.PutUint32(out[4:], 8)
	order.PutUint16(out[8:], uint16(len(es)))
	for i, e := range es {
		q := out[10+12*i:]
		order.PutUint16(q, e.tag)
		order.PutUint16(q[2:], e.typ)
		order.PutUint32(q[4:], uint32(len(e.vals)))
		dst := q[8:]
		if valOff[i] != 0 {
			order.PutUint32(q[8:], uint32(valOff[i]))
			dst = out[valOff[i]:]
		}
		for k, v := range e.vals {
			if e.typ == 3 {
				order.PutUint16(dst[2*k:], uint16(v))
			} else {
				order.PutUint32(dst[4*k:], v)
			}
		}
	}
	for i, s := range strips {
		copy(out[offs[i]:], s)
	}
	return out
}

// TestReadZlibTIFF: TIFFs compressed by Go's zlib, at every level, read by the core's inflate
// and exported at full size without sharpening, come back sample for sample.
func TestReadZlibTIFF(t *testing.T) {
	ctl(t)
	dir := t.TempDir()
	n := 0
	for _, bits := range []int{8, 16} {
		for _, spp := range []int{1, 3} {
			for _, level := range []int{zlib.NoCompression, zlib.BestSpeed, zlib.DefaultCompression, zlib.BestCompression, zlib.HuffmanOnly} {
				for _, pred := range []int{1, 2} {
					for _, order := range []binary.ByteOrder{binary.LittleEndian, binary.BigEndian} {
						w, h, rps := 173, 61, 13
						pix := make([]uint16, w*h*spp)
						for i := range pix {
							x, y := (i/spp)%w, i/spp/w
							v := uint32(x*317+y*911) + uint32(i%spp)*7919
							if (x/16+y/16)%3 == 0 {
								v = uint32(math.Sin(float64(i)) * 50000) // texture, so matches and literals mix
							}
							if bits == 8 {
								v &= 0xff
							}
							pix[i] = uint16(v)
						}
						in := filepath.Join(dir, "in.tif")
						os.WriteFile(in, zlibTIFF(w, h, spp, bits, level, pred, rps, order, pix), 0o600)
						out := filepath.Join(dir, "out.tif")
						mustRun(t, "export", in, "--format", fmt.Sprintf("tiff%d", bits), "--no-sharpen", "--metadata", "none", "--out", out)
						im, err := filecheck.DecodeTIFF(readFile(t, out))
						if err != nil || im.Width != w || im.Height != h || im.SPP != 3 {
							t.Fatal(err)
						}
						for i := 0; i < w*h; i++ {
							for c := 0; c < 3; c++ {
								want := pix[i*spp+min(c, spp-1)]
								if im.Pix[3*i+c] != want {
									t.Fatalf("bits %d spp %d level %d pred %d %v: pixel %d.%d = %d, want %d", bits, spp, level, pred, order, i, c, im.Pix[3*i+c], want)
								}
							}
						}
						n++
					}
				}
			}
		}
	}
	t.Logf("%d zlib-compressed TIFFs read exactly", n)
}

// pyWrite makes TIFFs with Pillow's libtiff writer (LZW, Deflate, PackBits, with and without
// the horizontal predictor), 8-bit RGB, and prints their pixels as hex for the comparison.
const pyWrite = `
import sys
from PIL import Image
w, h = 97, 53
im = Image.new('RGB', (w, h))
im.putdata([((x * 7 + y * 3) % 256, (x * x + y) % 256, (255 - x - 2 * y) % 256) if (x // 8 + y // 8) % 2 else (40, 120, 200) for y in range(h) for x in range(w)])
for name, comp, pred in [('lzw', 'tiff_lzw', 1), ('lzw-pred', 'tiff_lzw', 2), ('deflate', 'tiff_adobe_deflate', 1),
                         ('deflate-pred', 'tiff_adobe_deflate', 2), ('packbits', 'packbits', 1)]:
    info = {317: pred} if pred == 2 else {}
    im.save(sys.argv[1] + '/' + name + '.tif', compression=comp, tiffinfo=info)
sys.stdout.write(im.tobytes().hex())
`

// TestReadLibtiffTIFF: TIFFs written by libtiff (through Pillow), when available.
func TestReadLibtiffTIFF(t *testing.T) {
	ctl(t)
	py := python(t)
	if py == "" {
		t.Skip("python3 with Pillow and libtiff not found")
	}
	dir := t.TempDir()
	out, err := exec.Command(py, "-I", "-c", pyWrite, dir).Output()
	if err != nil {
		t.Fatal(err)
	}
	want := make([]byte, len(out)/2)
	fmt.Sscanf(string(out), "%x", &want)
	for _, name := range []string{"lzw", "lzw-pred", "deflate", "deflate-pred", "packbits"} {
		in := filepath.Join(dir, name+".tif")
		dst := filepath.Join(dir, name+"-out.tif")
		mustRun(t, "export", in, "--format", "tiff8", "--no-sharpen", "--out", dst)
		im, err := filecheck.DecodeTIFF(readFile(t, dst))
		if err != nil || im.Width != 97 || im.Height != 53 {
			t.Fatalf("%s: %v", name, err)
		}
		for i, v := range im.Pix {
			if byte(v) != want[i] {
				t.Fatalf("%s: sample %d = %d, want %d", name, i, v, want[i])
			}
		}
	}
	t.Log("libtiff LZW, Deflate (with and without predictor) and PackBits files read exactly")
}

// TestExportErrorsCLI: usage errors and core errors of okphotoctl export.
func TestExportErrorsCLI(t *testing.T) {
	ctl(t)
	dir := t.TempDir()
	for _, c := range []struct {
		args []string
		exit int
		name string
	}{
		{[]string{"export", "synthetic:64x64"}, 2, ""},
		{[]string{"export", "synthetic:64x64", "--out", filepath.Join(dir, "x"), "--format", "png"}, 2, ""},
		{[]string{"export", "synthetic:64x64", "--out", filepath.Join(dir, "x"), "--subsampling", "411"}, 2, ""},
		{[]string{"export", "synthetic:64x64", "--out", filepath.Join(dir, "x"), "--metadata", "some"}, 2, ""},
		{[]string{"export", "synthetic:64x64", "--out", filepath.Join(dir, "x"), "--params", `{"sharpen":{"amount":200}}`}, 3, "params"},
		{[]string{"export", "synthetic:64x64", "--out", filepath.Join(dir, "no", "such", "dir", "x")}, 3, "io"},
	} {
		_, err := run(t, c.args...)
		var ce *ctlError
		if !errors.As(err, &ce) || ce.Exit != c.exit || (c.name != "" && ce.Name != c.name) {
			t.Fatalf("%v: %v", c.args, err)
		}
	}
	if _, err := os.Stat(filepath.Join(dir, "x")); err == nil {
		t.Fatal("a failed export left a file")
	}
}
