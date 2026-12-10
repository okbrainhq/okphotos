package ingest

import (
	"bufio"
	"bytes"
	"context"
	"errors"
	"image"
	"image/color"
	"image/jpeg"
	"math"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"okphotos/internal/fsx"
)

func TestFitSize(t *testing.T) {
	for _, c := range []struct{ w, h, max, ww, wh int }{
		{8368, 5584, 2048, 2048, 1367}, {5584, 8368, 384, 256, 384}, {100, 50, 384, 100, 50},
		{1616, 1080, 2048, 1616, 1080}, {10000, 1, 384, 384, 1}, {2048, 2048, 2048, 2048, 2048},
	} {
		if w, h := fitSize(c.w, c.h, c.max); w != c.ww || h != c.wh {
			t.Errorf("fit %dx%d in %d: %dx%d, want %dx%d", c.w, c.h, c.max, w, h, c.ww, c.wh)
		}
	}
}

// Area averaging keeps flat colours exactly, averages a fine checkerboard to mid grey (no
// aliasing), and matches a direct float reference on a smooth image.
func TestBoxResize(t *testing.T) {
	const w, h = 333, 217
	flat := make([]byte, w*h*3)
	checker := make([]byte, w*h*3)
	for i := 0; i < w*h; i++ {
		x, y := i%w, i/w
		flat[3*i], flat[3*i+1], flat[3*i+2] = 10, 128, 250
		v := byte(0)
		if (x+y)%2 == 0 {
			v = 255
		}
		checker[3*i], checker[3*i+1], checker[3*i+2] = v, v, v
	}
	for _, sz := range [][2]int{{100, 65}, {37, 24}, {333, 217}, {1, 1}} {
		f := boxPlane(flat, 3*w, 3, w, h, w, h, sz[0], sz[1])
		for i := 0; i < len(f); i += 3 {
			if math.Abs(float64(f[i])-10) > 0.01 || math.Abs(float64(f[i+1])-128) > 0.01 || math.Abs(float64(f[i+2])-250) > 0.01 {
				t.Fatalf("flat to %v: %v", sz, f[i:i+3])
			}
		}
		if sz[0] < w/4 {
			c := boxPlane(checker, 3*w, 3, w, h, w, h, sz[0], sz[1])
			for i := range c {
				if math.Abs(float64(c[i])-127.5) > 255.0/16 {
					t.Fatalf("checker to %v: sample %d = %v", sz, i, c[i])
				}
			}
		}
	}
}

func TestYCbCrPathMatchesGenericPath(t *testing.T) {
	src := image.NewRGBA(image.Rect(0, 0, 640, 427))
	for y := 0; y < 427; y++ {
		for x := 0; x < 640; x++ {
			src.Set(x, y, color.RGBA{uint8(x * 255 / 639), uint8(y * 255 / 426), uint8((x + y) * 255 / 1065), 255})
		}
	}
	for _, ss := range []int{100, 90} { // 4:2:0 and 4:4:4 in image/jpeg
		var b bytes.Buffer
		jpeg.Encode(&b, src, &jpeg.Options{Quality: ss})
		img, err := jpeg.Decode(&b)
		if err != nil {
			t.Fatal(err)
		}
		fast := toRGBA(img, 160, 107)
		// reference: convert every pixel to RGBA first, then area-average
		full := image.NewRGBA(img.Bounds())
		for y := 0; y < 427; y++ {
			for x := 0; x < 640; x++ {
				full.Set(x, y, img.At(x, y))
			}
		}
		ref := resizeRGBA(full, 160, 107)
		// The plane path averages before converting, the reference converts (and clamps) every
		// pixel first: on a smooth image they agree to rounding.
		var maxd, sum int
		for i := range fast.Pix {
			d := int(fast.Pix[i]) - int(ref.Pix[i])
			if d < 0 {
				d = -d
			}
			maxd = max(maxd, d)
			sum += d
		}
		if mean := float64(sum) / float64(len(fast.Pix)); maxd > 3 || mean > 1 {
			t.Errorf("quality %d: Y'CbCr plane path differs from the RGB path by up to %d, mean %.2f", ss, maxd, mean)
		}
	}
}

// orient maps the stored top-left pixel to where each EXIF orientation shows it.
func TestOrient(t *testing.T) {
	img := image.NewRGBA(image.Rect(0, 0, 3, 2))
	img.Pix[0] = 255 // stored (0,0) marked
	want := map[int][2]int{1: {0, 0}, 2: {2, 0}, 3: {2, 1}, 4: {0, 1}, 5: {0, 0}, 6: {1, 0}, 7: {1, 2}, 8: {0, 2}}
	for o := 1; o <= 8; o++ {
		out := orient(img, o)
		w, h := out.Rect.Dx(), out.Rect.Dy()
		if (o >= 5) != (w == 2 && h == 3) {
			t.Errorf("orientation %d: size %dx%d", o, w, h)
		}
		found := [2]int{-1, -1}
		for y := 0; y < h; y++ {
			for x := 0; x < w; x++ {
				if out.Pix[y*out.Stride+4*x] == 255 {
					found = [2]int{x, y}
				}
			}
		}
		if found != want[o] {
			t.Errorf("orientation %d: marker at %v, want %v", o, found, want[o])
		}
	}
}

func TestReadJPEGMeta(t *testing.T) {
	j := jpegWithExif(t, 40, 30, 1, 6, "OKCAM", "2025:01:02 03:04:05")
	m, err := readJPEGMeta(bytes.NewReader(j))
	if err != nil || m.Width != 40 || m.Height != 30 || m.Orientation != 6 || *m.Model != "OKCAM" ||
		*m.CapturedAt != "2025-01-02T03:04:05" || *m.ISO != 200 {
		t.Fatalf("%+v %v", m, err)
	}
	// no EXIF at all
	m, err = readJPEGMeta(bytes.NewReader(testJPEG(t, 20, 10, 1)))
	if err != nil || m.Width != 20 || m.Orientation != 1 || m.Model != nil {
		t.Fatalf("%+v %v", m, err)
	}
	if _, err := readJPEGMeta(strings.NewReader("not a jpeg")); err == nil {
		t.Fatal("accepted garbage")
	}
	// every truncation and a few corruptions of the header: no panic
	for n := 0; n < len(j) && n < 600; n++ {
		readJPEGMeta(bytes.NewReader(j[:n]))
		c := append([]byte(nil), j...)
		c[n] ^= 0xFF
		readJPEGMeta(bytes.NewReader(c))
	}
	if exifTime("2025:13:02 03:04:05x") != "2025-13-02T03:04:05" || exifTime("    :  :     :  :  ") != "" {
		t.Error("exifTime")
	}
}

func TestDecodeJPEGRefusesHugeFrames(t *testing.T) {
	j := testJPEG(t, 16, 16, 1)
	// patch the SOF0 size to 60000 x 60000
	i := bytes.Index(j, []byte{0xFF, 0xC0})
	j[i+5], j[i+6], j[i+7], j[i+8] = 0xEA, 0x60, 0xEA, 0x60
	if _, err := decodeJPEG(bytes.NewReader(j)); err == nil || !strings.Contains(err.Error(), "too large") {
		t.Fatalf("decodeJPEG: %v", err)
	}
}

func TestNames(t *testing.T) {
	for in, want := range map[string]string{
		"L1000123.DNG": "L1000123-2.DNG", "noext": "noext-2", "a.tar.gz": "a.tar-2.gz",
	} {
		if got := withSuffix(in, 2); got != want {
			t.Errorf("withSuffix(%q) = %q, want %q", in, got, want)
		}
	}
	for in, want := range map[string]string{
		" spaced ": "spaced", "tab\there": "tab_here", "bad\xffutf8": "bad_utf8", "": "_",
	} {
		if got := cleanName(in); got != want {
			t.Errorf("cleanName(%q) = %q, want %q", in, got, want)
		}
	}
	if long := cleanName(strings.Repeat("é", 200) + ".JPG"); len(long) > 255 || !strings.HasSuffix(long, ".JPG") {
		t.Errorf("long name %d bytes", len(long))
	}
	for in, want := range map[string]string{"A.DNG": "dng", "x.JPEG": "jpeg", "none": "bin", "x.t~": "bin", "x.": "bin"} {
		if got := inboxExt(in); got != want {
			t.Errorf("inboxExt(%q) = %q, want %q", in, got, want)
		}
	}
	for in, want := range map[string]Format{"a.ARW": FormatRAW, "b.jpg": FormatJPEG, "c.TIF": FormatTIFF,
		"d.HEIC": FormatHEIC, "e.MOV": FormatVideo, "f.wav": FormatOther} {
		if got := FormatOf(in); got != want {
			t.Errorf("FormatOf(%q) = %s", in, got)
		}
	}
	if f, n := destOf("Trip", "100LEICA/L1.DNG"); f != "Trip/100LEICA" || n != "L1.DNG" {
		t.Errorf("destOf: %q %q", f, n)
	}
}

func TestParseMountinfo(t *testing.T) {
	const info = `22 1 259:2 / / rw,relatime shared:1 - ext4 /dev/nvme0n1p8 rw
98 22 8:17 / /mnt/Arunoda002 ro,relatime shared:50 - exfat /dev/sdb1 ro,fmask=0022
99 22 8:33 / /run/media/me/CARD\040ONE rw,nosuid,nodev shared:51 - vfat /dev/sdc1 rw
100 22 0:50 / /home/me/data rw - ext4 /dev/nvme0n1p2 rw
101 22 8:49 / /media/x rw - - exfat /dev/sdd1 rw
`
	vols, err := parseMountinfo(bufio.NewScanner(strings.NewReader(info)))
	if err != nil {
		t.Fatal(err)
	}
	if len(vols) != 3 || vols[0].path != "/mnt/Arunoda002" || !vols[0].readOnly || vols[0].fsType != "exfat" ||
		vols[1].path != "/run/media/me/CARD ONE" || vols[1].readOnly || vols[1].fsType != "vfat" {
		t.Fatalf("%+v", vols)
	}
}

func TestSourcesListsHome(t *testing.T) {
	e := newEnv(t)
	srcs, err := e.in.Sources(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	home := false
	for _, s := range srcs {
		if s.Kind == SourceHome {
			home = true
		}
		if s.Kind != SourceHome && s.Kind != SourceCard && s.Kind != SourceDrive && s.Kind != SourceRecent {
			t.Errorf("kind %q", s.Kind)
		}
	}
	if !home {
		t.Error("no home shortcut")
	}
	// SystemSources (no catalog) gives the same list without recent imports, and leaves out a
	// root that contains the home directory.
	sys, err := SystemSources(nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(sys) == 0 || sys[len(sys)-1].Kind != SourceHome {
		t.Fatalf("SystemSources: %+v", sys)
	}
	hd, _ := os.UserHomeDir()
	var rp fsx.RootPath
	if err := rp.UnmarshalText([]byte(hd)); err != nil {
		t.Fatal(err)
	}
	sys, _ = SystemSources(map[fsx.Role]fsx.RootPath{fsx.RoleWorking: rp})
	for _, s := range sys {
		if s.Kind == SourceHome {
			t.Fatalf("home listed although it is a root: %+v", sys)
		}
	}
}

// A source inside a tier root is reported for "add in place"; roots, STATE and CACHE below a
// source are skipped; a source inside the backup root is refused.
func TestRootsAndLocalDirs(t *testing.T) {
	base := t.TempDir()
	work := filepath.Join(base, "src", "photos")
	backup := filepath.Join(base, "backup")
	for _, d := range []string{filepath.Join(work, "2026", "trip"), backup, filepath.Join(base, "src", "other")} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	os.WriteFile(filepath.Join(work, "2026", "trip", "a.bin"), []byte("a"), 0o644)
	os.WriteFile(filepath.Join(base, "src", "other", "b.bin"), []byte("b"), 0o644)
	wr, _ := fsx.ParseRootPath(work)
	br, _ := fsx.ParseRootPath(backup)
	e := newEnv(t, func(c *Config) { c.Roots = map[fsx.Role]fsx.RootPath{fsx.RoleWorking: wr, fsx.RoleBackup: br} })
	r, err := e.in.CheckSource(filepath.Join(work, "2026"))
	if err != nil || r == nil || r.Role != "working" || r.Folder != "2026" {
		t.Fatalf("in root: %+v %v", r, err)
	}
	if _, err := e.in.CheckSource(backup); !errors.Is(err, ErrSourceInLocal) {
		t.Fatalf("backup root: %v", err)
	}
	s, err := e.in.Scan(context.Background(), ScanRequest{Source: filepath.Join(base, "src"), DestFolder: "X"}, nil)
	if err != nil {
		t.Fatal(err)
	}
	sn := s.Snapshot()
	if len(sn.Items) != 1 || sn.Items[0].Rel != "other/b.bin" || sn.Skipped != 1 {
		t.Fatalf("items %+v skipped %d", sn.Items, sn.Skipped)
	}
}
