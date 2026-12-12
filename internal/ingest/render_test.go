package ingest

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"image/jpeg"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"okphotos/internal/cache"
)

func TestRenderScaleAndArgs(t *testing.T) {
	for _, c := range []struct {
		w, h, o int
		want    string
	}{
		{8368, 5584, 1, "--scale 4 --format rgba8 --out OUT --width 2048"},  // Q2: 2092 at scale 4
		{7008, 4672, 1, "--scale 2 --format rgba8 --out OUT --width 2048"},  // A7C II: 1752 at 4
		{5472, 3648, 1, "--scale 2 --format rgba8 --out OUT --width 2048"},  // RX100 VII
		{5472, 3648, 6, "--scale 2 --format rgba8 --out OUT --height 2048"}, // portrait: the long edge is the height
		{5472, 3648, 8, "--scale 2 --format rgba8 --out OUT --height 2048"},
		{5472, 3648, 3, "--scale 2 --format rgba8 --out OUT --width 2048"},
		{20000, 12000, 1, "--scale 8 --format rgba8 --out OUT --width 2048"},
		{3000, 2000, 1, "--scale 2 --format rgba8 --out OUT --width 1500"}, // never enlarged
		{0, 0, 1, "--scale 2 --format rgba8 --out OUT --width 2048"},       // no size known
	} {
		got := strings.Join(renderArgs("F", &Meta{Width: c.w, Height: c.h, Orientation: c.o}, PreviewSize, "OUT"), " ")
		if want := "render F " + c.want; got != want {
			t.Errorf("%dx%d o%d: %q, want %q", c.w, c.h, c.o, got, want)
		}
	}
}

// renderCtl writes an okphotoctl stand-in: `render` behaves as the file MODE says (ok W H,
// fail, crash, hang, short, huge, junk) and records its arguments in ARGS; every other command
// runs the real okphotoctl (or fails when there is none).
func renderCtl(t *testing.T, real string) (ctl, modeFile, argsFile string) {
	dir := t.TempDir()
	ctl, modeFile, argsFile = filepath.Join(dir, "okphotoctl"), filepath.Join(dir, "MODE"), filepath.Join(dir, "ARGS")
	if real == "" {
		real = "false"
	}
	script := fmt.Sprintf(`#!/bin/sh
if [ "$1" != render ]; then exec %q "$@"; fi
echo "$@" > %q
out=; prev=
for a in "$@"; do [ "$prev" = --out ] && out=$a; prev=$a; done
set -- $(cat %q)
case "$1" in
ok)    cp %q "$out" || exit 1
       printf '{"width":%%d,"height":%%d,"format":"rgba8","scale":2}\n' $2 $3 ;;
fail)  echo '{"error":"truncated","message":"raw data past the end of the file"}' >&2; exit 3 ;;
crash) kill -SEGV $$ ;;
hang)  exec sleep 30 ;;
short) head -c 100 /dev/zero > "$out"; echo '{"width":10,"height":10,"format":"rgba8"}' ;;
huge)  echo '{"width":100000,"height":1,"format":"rgba8"}' ;;
junk)  echo 'not json' ;;
esac
`, real, argsFile, modeFile, modeFile+".rgba")
	if err := os.WriteFile(ctl, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return ctl, modeFile, argsFile
}

func setMode(t *testing.T, modeFile, mode string) {
	t.Helper()
	// Generate the bytes outside the child timeout. BSD tr processing each
	// byte of an 11 MiB preview can otherwise turn success into a timeout.
	var w, h int
	if _, err := fmt.Sscanf(mode, "ok %d %d", &w, &h); err == nil {
		if err := os.WriteFile(modeFile+".rgba", bytes.Repeat([]byte{0x80}, w*h*4), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(modeFile, []byte(mode+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
}

func TestCtlRender(t *testing.T) {
	ctl, modeFile, argsFile := renderCtl(t, "")
	tmp := t.TempDir()
	meta := &Meta{Width: 5472, Height: 3648, Orientation: 1}
	render := CtlRender(ctl, 2*time.Second, tmp)
	ctx := context.Background()
	empty := func() {
		t.Helper()
		if ents, _ := os.ReadDir(tmp); len(ents) != 0 {
			t.Errorf("temporary files left: %v", ents)
		}
	}

	setMode(t, modeFile, "ok 2048 1365")
	img, err := render(ctx, "/inbox/x.ARW", meta, PreviewSize)
	if err != nil {
		t.Fatal(err)
	}
	if img.Rect.Dx() != 2048 || img.Rect.Dy() != 1365 || img.Stride != 2048*4 || img.Pix[0] != 0x80 || img.Pix[len(img.Pix)-1] != 0x80 {
		t.Errorf("image %v stride %d", img.Rect, img.Stride)
	}
	args, _ := os.ReadFile(argsFile)
	if !strings.HasPrefix(string(args), "render /inbox/x.ARW --scale 2 --format rgba8 --out "+tmp+"/") ||
		!strings.HasSuffix(strings.TrimSpace(string(args)), "--width 2048") {
		t.Errorf("args %q", args)
	}
	empty()

	for _, c := range []struct {
		mode, code, status string
	}{
		{"fail", ProblemError, "truncated"}, // exit status 3 with the core's error
		{"crash", ProblemCrash, ""},         // death by a signal
		{"hang", ProblemTimeout, ""},        // killed after the timeout
		{"short", ProblemError, "output"},   // fewer bytes than announced
		{"huge", ProblemError, "output"},    // a size that was not asked for
		{"junk", ProblemError, "output"},
	} {
		setMode(t, modeFile, c.mode)
		start := time.Now()
		_, err := render(ctx, "/inbox/x.ARW", meta, PreviewSize)
		var de *DecodeError
		if !errors.As(err, &de) || de.Code != c.code || c.status != "" && de.Status != c.status {
			t.Errorf("%s: %v", c.mode, err)
		}
		if el := time.Since(start); el > 10*time.Second {
			t.Errorf("%s: took %s", c.mode, el)
		}
		empty()
	}

	// A cancelled context kills the child at once and is reported as the context's error.
	setMode(t, modeFile, "hang")
	cctx, cancel := context.WithCancel(ctx)
	time.AfterFunc(200*time.Millisecond, cancel)
	start := time.Now()
	if _, err := CtlRender(ctl, time.Minute, tmp)(cctx, "/inbox/x.ARW", meta, PreviewSize); !errors.Is(err, context.Canceled) {
		t.Errorf("cancel: %v", err)
	}
	if el := time.Since(start); el > 5*time.Second {
		t.Errorf("cancel took %s", el)
	}
	empty()
}

// Through an import: a RAW with a small embedded JPEG gets the rendered preview; when the render
// fails, the embedded JPEG is used and the import goes on.
func TestImportRenderedPreview(t *testing.T) {
	ctl, modeFile, _ := renderCtl(t, ctlPath(t))
	e := newEnv(t, func(c *Config) { c.Ctl = ctl; c.Render = CtlRender(ctl, 10*time.Second, "") })
	small, _ := makeDNG(t, dngOpts{seed: 1, previewW: 96, previewH: 64})
	e.write("r/small.dng", small)
	setMode(t, modeFile, "ok 2048 1365")
	res := e.importAll(e.scan("R", HashAlways))
	setMode(t, modeFile, "fail")
	small2, _ := makeDNG(t, dngOpts{seed: 2, previewW: 96, previewH: 64})
	e.write("r/fallback.dng", small2)
	res2 := e.importAll(e.scan("R", HashAlways))
	if res.Imported != 1 || res2.Imported != 1 {
		t.Fatalf("results %+v %+v", res, res2)
	}
	sizes := map[string][2]int{}
	for _, a := range e.assets() {
		hd, err := e.cache.Get(cache.Previews, cache.Key{SHA: a.SHA()})
		if err != nil {
			t.Fatalf("%s: %v", a.Name, err)
		}
		f, _ := hd.Open()
		img, err := jpeg.Decode(f)
		f.Close()
		hd.Release()
		if err != nil {
			t.Fatal(err)
		}
		sizes[a.Name] = [2]int{img.Bounds().Dx(), img.Bounds().Dy()}
		if a.EmbeddedWidth != 96 {
			t.Errorf("%s: embedded width %d", a.Name, a.EmbeddedWidth)
		}
	}
	if sizes["small.dng"] != [2]int{2048, 1365} || sizes["fallback.dng"] != [2]int{96, 64} {
		t.Errorf("preview sizes %v", sizes)
	}
}
