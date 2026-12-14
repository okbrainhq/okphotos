package ingest

import (
	"context"
	"encoding/json"
	"fmt"
	"image"
	"io"
	"os"
	"strconv"
	"time"
)

// CtlRender is the out-of-process implementation of Config.Render (the WP-A4 hook): it runs
//
//	okphotoctl render <inbox path> --scale S --width|--height <maxEdge> --format rgba8 --out <tmp>
//
// in a child process, exactly as the first decode does (ctl.run: the same timeout, killed when
// ctx is cancelled, killed with the daemon through Pdeathsig, stdout and stderr capped), and wraps
// the pixels it wrote as an *image.RGBA. The default develop parameters are used, so the image
// is upright (the core applies the EXIF orientation) with the camera's default crop.
//
// S is the largest of 8, 4 and 2 whose base still covers maxEdge on its long edge (scale 4 for
// a 2048 px preview of a 47 MP Q2 file, 2 for the 20 MP RX100 VII); the long edge of the
// developed image is asked for, the other one follows the aspect ratio, and the image is never
// enlarged. Every failure (exit status 3 with the core's error, death by a signal, a timeout,
// an output that is not what was asked for) is an error, and the caller falls back to the
// embedded JPEG. The temporary file is created in tmpDir ("" for the system's temporary
// directory) and always removed. timeout <= 0 means 60 s.
func CtlRender(ctlPath string, timeout time.Duration, tmpDir string) RenderFunc {
	return CtlRenderWithTempDir(ctlPath, timeout, func() string { return tmpDir })
}

// CtlRenderWithTempDir is CtlRender with a dynamic temporary directory getter so runtime temp
// storage updates apply to new renders immediately.
func CtlRenderWithTempDir(ctlPath string, timeout time.Duration, tmpDir func() string) RenderFunc {
	if timeout <= 0 {
		timeout = 60 * time.Second
	}
	c := &ctl{path: ctlPath, timeout: timeout}
	return func(ctx context.Context, inboxPath string, meta *Meta, maxEdge int) (*image.RGBA, error) {
		dir := ""
		if tmpDir != nil {
			dir = tmpDir()
		}
		return c.render(ctx, inboxPath, meta, maxEdge, dir)
	}
}

// renderScale is the base scale CtlRender asks for: the largest of 8, 4, 2 whose long edge
// still covers maxEdge, else 2 (a small file: its base at scale 2 is still a reduction, and the
// output is not enlarged).
func renderScale(w, h, maxEdge int) int {
	long := max(w, h)
	for _, s := range []int{8, 4, 2} {
		if long/s >= maxEdge {
			return s
		}
	}
	return 2
}

// renderArgs are the okphotoctl arguments of a render of file fitting maxEdge, written to out.
func renderArgs(file string, meta *Meta, maxEdge int, out string) []string {
	w, h := meta.Width, meta.Height
	if meta.Orientation >= 5 && meta.Orientation <= 8 {
		w, h = h, w // the developed image is upright: width and height swap for 5-8
	}
	s := renderScale(w, h, maxEdge)
	args := []string{"render", file, "--scale", strconv.Itoa(s), "--format", "rgba8", "--out", out}
	edge := maxEdge
	if w > 0 && h > 0 {
		edge = min(maxEdge, max(w, h)/s) // never enlarge
	}
	edge = max(edge, 1)
	if h > w {
		return append(args, "--height", strconv.Itoa(edge))
	}
	return append(args, "--width", strconv.Itoa(edge))
}

// render runs one okphotoctl render (see CtlRender).
func (c *ctl) render(ctx context.Context, file string, meta *Meta, maxEdge int, tmpDir string) (*image.RGBA, error) {
	if meta == nil || maxEdge <= 0 {
		return nil, fmt.Errorf("render: no metadata or no size")
	}
	f, err := os.CreateTemp(tmpDir, "okphotos-render-*.rgba")
	if err != nil {
		return nil, err
	}
	tmp := f.Name()
	f.Close()
	defer os.Remove(tmp)
	out, err := c.run(ctx, renderArgs(file, meta, maxEdge, tmp)...)
	if err != nil {
		return nil, err
	}
	var res struct {
		Width  int    `json:"width"`
		Height int    `json:"height"`
		Format string `json:"format"`
	}
	if err := json.Unmarshal(out, &res); err != nil {
		return nil, &DecodeError{Code: ProblemError, Status: "output", Msg: "okphotoctl render: unreadable output: " + err.Error()}
	}
	// One edge is maxEdge at most; the other follows the developed image's aspect ratio, which a
	// default crop can change a little but not by a factor of 4 (that bounds what is read).
	limit := 4 * maxEdge
	if res.Format != "rgba8" || res.Width < 1 || res.Height < 1 || res.Width > limit || res.Height > limit {
		return nil, &DecodeError{Code: ProblemError, Status: "output",
			Msg: fmt.Sprintf("okphotoctl render: unexpected output %dx%d %q", res.Width, res.Height, res.Format)}
	}
	size := int64(res.Width) * int64(res.Height) * 4
	fh, err := os.Open(tmp)
	if err != nil {
		return nil, err
	}
	defer fh.Close()
	if st, err := fh.Stat(); err != nil {
		return nil, err
	} else if st.Size() != size {
		return nil, &DecodeError{Code: ProblemError, Status: "output",
			Msg: fmt.Sprintf("okphotoctl render: %d bytes written, %d expected", st.Size(), size)}
	}
	img := image.NewRGBA(image.Rect(0, 0, res.Width, res.Height))
	if _, err := io.ReadFull(fh, img.Pix); err != nil {
		return nil, err
	}
	return img, nil
}
