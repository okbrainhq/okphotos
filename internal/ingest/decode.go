package ingest

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"strings"
	"syscall"
	"time"
)

// The first parse of an untrusted file (metadata and embedded preview) runs in a child process,
// okphotoctl (docs/PIPELINE.md 10), with a timeout. A crash or a hang in the C core then costs
// the child, never the daemon: the file is imported without a preview and the reason is
// recorded (import_files.error / message, and the job log).

// Problem codes recorded for a file whose first decode did not give metadata or a preview.
const (
	ProblemCrash   = "decode_crash"   // the child died by a signal
	ProblemTimeout = "decode_timeout" // the child did not finish in time and was killed
	ProblemError   = "decode_error"   // the core returned an error (message has its status)
)

// DecodeError is a failed child run.
type DecodeError struct {
	Code   string // ProblemCrash, ProblemTimeout, ProblemError
	Status string // okp status name for ProblemError ("format", "truncated", "not_found", …)
	Msg    string
}

func (e *DecodeError) Error() string {
	if e.Status != "" {
		return e.Code + ": " + e.Status + ": " + e.Msg
	}
	return e.Code + ": " + e.Msg
}

// Meta is the part of the metadata JSON (docs/PIPELINE.md 8) that import uses.
type Meta struct {
	V           int      `json:"v"`
	Format      string   `json:"format"`
	Make        *string  `json:"make"`
	Model       *string  `json:"model"`
	Lens        *string  `json:"lens"`
	CapturedAt  *string  `json:"captured_at"`
	UTCOffset   *string  `json:"utc_offset"`
	ISO         *float64 `json:"iso"`
	Shutter     *float64 `json:"shutter"`
	Aperture    *float64 `json:"aperture"`
	Focal       *float64 `json:"focal"`
	Orientation int      `json:"orientation"`
	Width       int      `json:"width"`
	Height      int      `json:"height"`
	Preview     *struct {
		Width  int   `json:"width"`
		Height int   `json:"height"`
		Bytes  int64 `json:"bytes"`
	} `json:"preview"`
	Developable bool    `json:"developable"`
	Reason      *string `json:"reason"`
	Truncated   bool    `json:"truncated"`
}

// ctl runs okphotoctl.
type ctl struct {
	path    string
	timeout time.Duration
}

// maxCtlOutput bounds what is read from the child (metadata JSON is about 1 KB).
const maxCtlOutput = 1 << 20

type capped struct {
	buf bytes.Buffer
	max int
}

func (c *capped) Write(p []byte) (int, error) {
	if room := c.max - c.buf.Len(); room > 0 {
		if len(p) > room {
			c.buf.Write(p[:room])
		} else {
			c.buf.Write(p)
		}
	}
	return len(p), nil
}

// run starts okphotoctl with args and returns its stdout. Every failure is a *DecodeError
// unless ctx itself was cancelled (then ctx.Err()).
func (c *ctl) run(ctx context.Context, args ...string) ([]byte, error) {
	if c.path == "" {
		return nil, &DecodeError{Code: ProblemError, Status: "unavailable", Msg: "okphotoctl is not configured"}
	}
	rctx, cancel := context.WithTimeout(ctx, c.timeout)
	defer cancel()
	cmd := exec.CommandContext(rctx, c.path, args...)
	var out, errb capped
	out.max, errb.max = maxCtlOutput, 64<<10
	cmd.Stdout, cmd.Stderr = &out, &errb
	cmd.Stdin = nil
	cmd.Env = append(os.Environ(), "LC_ALL=C")
	cmd.WaitDelay = 2 * time.Second
	childAttrs(cmd)
	err := cmd.Run()
	if err == nil {
		return out.buf.Bytes(), nil
	}
	if ctx.Err() != nil {
		return nil, ctx.Err()
	}
	if rctx.Err() != nil {
		return nil, &DecodeError{Code: ProblemTimeout, Msg: fmt.Sprintf("okphotoctl %s did not finish within %s", args[0], c.timeout)}
	}
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		if ws, ok := ee.Sys().(syscall.WaitStatus); ok && ws.Signaled() {
			return nil, &DecodeError{Code: ProblemCrash, Msg: fmt.Sprintf("okphotoctl %s died: %s", args[0], ws.Signal())}
		}
		var e struct {
			Error   string `json:"error"`
			Message string `json:"message"`
		}
		if json.Unmarshal(bytes.TrimSpace(errb.buf.Bytes()), &e) == nil && e.Error != "" {
			return nil, &DecodeError{Code: ProblemError, Status: e.Error, Msg: e.Message}
		}
		return nil, &DecodeError{Code: ProblemError, Status: "exit", Msg: fmt.Sprintf("okphotoctl %s: exit status %d: %s",
			args[0], ee.ExitCode(), strings.TrimSpace(errb.buf.String()))}
	}
	return nil, &DecodeError{Code: ProblemError, Status: "exec", Msg: err.Error()}
}

// meta reads the metadata JSON of file.
func (c *ctl) meta(ctx context.Context, file string) (*Meta, error) {
	out, err := c.run(ctx, "meta", file)
	if err != nil {
		return nil, err
	}
	var m Meta
	if err := json.Unmarshal(out, &m); err != nil {
		return nil, &DecodeError{Code: ProblemError, Status: "output", Msg: "okphotoctl meta: unreadable output: " + err.Error()}
	}
	if m.Orientation < 1 || m.Orientation > 8 {
		m.Orientation = 1
	}
	return &m, nil
}

// preview extracts the embedded JPEG of file to out (written by the child, which may leave a
// partial file behind when it fails: the caller removes out on error).
func (c *ctl) preview(ctx context.Context, file, out string) error {
	_, err := c.run(ctx, "preview", file, "--out", out)
	return err
}

// scanPreview renders a TIFF scan (docs/PIPELINE.md 18.6) to a JPEG at out that fits
// PreviewSize, upright (the EXIF orientation is applied), without output sharpening (previews
// are not sharpened, PARAMS.md "Sharpening") or metadata. The child writes out.part and renames.
func (c *ctl) scanPreview(ctx context.Context, file, out string) error {
	size := fmt.Sprint(PreviewSize)
	_, err := c.run(ctx, "export", file, "--out", out, "--format", "jpeg", "--quality", "90",
		"--max-width", size, "--max-height", size, "--no-sharpen", "--metadata", "none")
	return err
}

// firstDecode is the result of the first parse of an inbox copy.
type firstDecode struct {
	meta     *Meta  // nil when the metadata could not be read
	preview  string // path of the extracted embedded JPEG, "" when none
	rendered string // path of a preview rendered from the image itself (TIFF scans), upright
	problem  *DecodeError
}

// decodeFirst runs the out-of-process first decode of an inbox file of a container-parsed
// format: metadata, then the embedded preview when the metadata says there is one. tmpOut is
// where the preview is written.
func (c *ctl) decodeFirst(ctx context.Context, file, tmpOut string) (firstDecode, error) {
	var r firstDecode
	m, err := c.meta(ctx, file)
	if err != nil {
		var de *DecodeError
		if errors.As(err, &de) {
			r.problem = de
			return r, nil
		}
		return r, err
	}
	r.meta = m
	if m.Format == "tiff" && m.Preview == nil {
		// A scan has no embedded JPEG: the core renders one from its pixels (WP-A8b).
		if err := c.scanPreview(ctx, file, tmpOut); err != nil {
			os.Remove(tmpOut)
			var de *DecodeError
			if errors.As(err, &de) {
				r.problem = de
				return r, nil
			}
			return r, err
		}
		r.rendered = tmpOut
		return r, nil
	}
	if m.Preview == nil {
		return r, nil
	}
	if err := c.preview(ctx, file, tmpOut); err != nil {
		os.Remove(tmpOut)
		var de *DecodeError
		if errors.As(err, &de) {
			r.problem = de
			return r, nil
		}
		return r, err
	}
	r.preview = tmpOut
	return r, nil
}
