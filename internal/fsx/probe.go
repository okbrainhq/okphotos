package fsx

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	mrand "math/rand/v2"
	"time"
)

// ProbeOptions sizes the probe. Zero values take the defaults of STORAGE.md 5.3.
type ProbeOptions struct {
	SmallSize int64 // default 4 KiB
	LargeSize int64 // default 64 MiB
}

// ProbeStep is one timed step of a probe (docs/API.md 8.1).
type ProbeStep struct {
	Name  string  `json:"name"`
	OK    bool    `json:"ok"`
	MS    int64   `json:"ms"`
	Error *string `json:"error"`
	Bytes int64   `json:"bytes,omitempty"`
}

// ProbeResult is the stored and displayed result of a probe (docs/API.md 8.1).
type ProbeResult struct {
	Path          RootPath    `json:"path"`
	Role          Role        `json:"role"`
	At            time.Time   `json:"at"`
	OK            bool        `json:"ok"`
	Steps         []ProbeStep `json:"steps"`
	WriteMBps     *float64    `json:"write_mbps"`
	ReadMBps      *float64    `json:"read_mbps"`
	FreeBytesHint *int64      `json:"free_bytes_hint"`
	MtimeKept     bool        `json:"-"`
}

// Step returns the named step, or nil.
func (r *ProbeResult) Step(name string) *ProbeStep {
	for i := range r.Steps {
		if r.Steps[i].Name == name {
			return &r.Steps[i]
		}
	}
	return nil
}

// Probe runs the probe of STORAGE.md 5.3 inside `.okphotos/probe-<random>/` and removes it
// afterwards: mkdir, a small and a large Put, Fetch of both with hash and size comparison, an
// mtime check (informational), a rename, removal, and the free-space hint (informational).
// Only mkdir, put, fetch, rename and remove must pass. A step after a failed required step is
// omitted; the clean-up is still attempted. The root must be online (marker present).
func (d *Dir) Probe(o ProbeOptions) ProbeResult {
	if o.SmallSize <= 0 {
		o.SmallSize = 4 << 10
	}
	if o.LargeSize <= 0 {
		o.LargeSize = 64 << 20
	}
	res := ProbeResult{Path: d.cfg.Path, Role: d.cfg.Role, At: time.Now().UTC().Truncate(time.Second), OK: true}
	var tok [4]byte
	rand.Read(tok[:])
	dir := probePrefix + hex.EncodeToString(tok[:])
	small, large, renamed := dir+"/small.bin", dir+"/large.bin", dir+"/small-renamed.bin"
	failed := false
	stepRun := func(name string, required bool, bytes int64, fn func() error) bool {
		if failed {
			return false
		}
		t0 := time.Now()
		err := fn()
		st := ProbeStep{Name: name, OK: err == nil, MS: time.Since(t0).Milliseconds(), Bytes: bytes}
		if err != nil {
			s := err.Error()
			st.Error = &s
			if required {
				failed = true
				res.OK = false
			}
		}
		res.Steps = append(res.Steps, st)
		return err == nil
	}
	mbps := func(n int64, name string) *float64 {
		st := res.Step(name)
		if st == nil || !st.OK {
			return nil
		}
		secs := float64(st.MS) / 1000
		if secs < 0.001 {
			secs = 0.001
		}
		v := float64(n) / 1e6 / secs
		v = float64(int64(v*10+0.5)) / 10
		return &v
	}

	created := false
	var smallSum, largeSum [32]byte
	mtime := time.Now().Add(-36 * time.Hour).Truncate(time.Second)
	stepRun("mkdir", true, 0, func() error {
		err := d.MkdirAll(dir)
		created = err == nil
		return err
	})
	stepRun("put_small", true, o.SmallSize, func() error {
		r, sum := probeData(o.SmallSize)
		smallSum = sum
		return d.Put(small, r, o.SmallSize, mtime)
	})
	stepRun("put_large", true, o.LargeSize, func() error {
		r, sum := probeData(o.LargeSize)
		largeSum = sum
		return d.Put(large, r, o.LargeSize, time.Time{})
	})
	check := func(rel string, want [32]byte, size int64) error {
		sum, n, err := d.Fetch(rel, io.Discard)
		if err != nil {
			return err
		}
		if n != size || sum != want {
			return fmt.Errorf("read back %d bytes with another hash than the %d written", n, size)
		}
		return nil
	}
	stepRun("fetch_small", true, o.SmallSize, func() error { return check(small, smallSum, o.SmallSize) })
	stepRun("fetch_large", true, o.LargeSize, func() error { return check(large, largeSum, o.LargeSize) })
	stepRun("mtime", false, 0, func() error {
		_, got, err := d.Stat(small)
		if err != nil {
			return err
		}
		if !got.Truncate(time.Second).Equal(mtime) {
			return errors.New("mtime not preserved")
		}
		res.MtimeKept = true
		return nil
	})
	stepRun("rename", true, 0, func() error {
		if err := d.Rename(small, renamed); err != nil {
			return err
		}
		if _, _, err := d.Stat(small); !errors.Is(err, ErrNotExist) {
			return fmt.Errorf("the old name is still there after the rename (%v)", err)
		}
		_, _, err := d.Stat(renamed)
		return err
	})
	stepRun("remove", true, 0, func() error {
		if err := d.Remove(renamed); err != nil {
			return err
		}
		if err := d.Remove(large); err != nil {
			return err
		}
		if err := d.removeDir(dir); err != nil {
			return err
		}
		created = false
		return nil
	})
	stepRun("free_space", false, 0, func() error {
		free, err := d.FreeSpace()
		if err == nil {
			res.FreeBytesHint = &free
		}
		return err
	})
	if created {
		// Clean up after a failed step, best effort.
		for _, rel := range []string{small, renamed, large} {
			d.Remove(rel)
		}
		d.removeDir(dir)
	}
	res.WriteMBps = mbps(o.LargeSize, "put_large")
	res.ReadMBps = mbps(o.LargeSize, "fetch_large")
	return res
}

// probeData returns n pseudo-random bytes and their SHA-256.
func probeData(n int64) (io.Reader, [32]byte) {
	var seed [32]byte
	rand.Read(seed[:])
	gen := mrand.NewChaCha8(seed)
	h := sha256.New()
	io.Copy(h, io.LimitReader(gen, n))
	var sum [32]byte
	copy(sum[:], h.Sum(nil))
	return io.LimitReader(mrand.NewChaCha8(seed), n), sum
}

// ---- verification -------------------------------------------------------------------------

// VerifyMode is the setting `verify` (STORAGE.md 5.4).
type VerifyMode string

const (
	VerifyHash VerifyMode = "hash" // default: Fetch and compare SHA-256 and size
	VerifySize VerifyMode = "size" // Stat only; weak, chosen explicitly
)

// Verify checks the stored copy at rel against an asset's SHA-256 and size. It returns nil, an
// error wrapping ErrMismatch, or the error of Fetch / Stat (offline, retryable, …).
func Verify(r Root, rel string, mode VerifyMode, sha [32]byte, size int64) error {
	switch mode {
	case VerifySize:
		n, _, err := r.Stat(rel)
		if err != nil {
			return err
		}
		if n != size {
			return fmt.Errorf("%w: %s has %d bytes, want %d", ErrMismatch, rel, n, size)
		}
		return nil
	case VerifyHash, "":
		got, n, err := Hash(context.Background(), r, rel, io.Discard)
		if err != nil {
			return err
		}
		if n != size || !bytes.Equal(got[:], sha[:]) {
			return fmt.Errorf("%w: %s has %d bytes and sha256 %x, want %d bytes and %x", ErrMismatch, rel, n, got[:8], size, sha[:8])
		}
		return nil
	}
	return fmt.Errorf("%w: unknown verify mode %q", ErrBadPath, mode)
}
