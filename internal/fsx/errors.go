package fsx

import (
	"errors"
	"io"
	"math/rand/v2"
	"strings"
	"syscall"
	"time"
)

// Sentinel errors. Every error returned by a Root method is an *Error whose Unwrap yields one of
// these (when one applies) and the underlying system error (when there is one), so both
// errors.Is(err, fsx.ErrExists) and errors.Is(err, syscall.EIO) work.
var (
	// ErrOffline: the marker is missing, unreadable, foreign or of the wrong role. Callers wait
	// and retry; they never read it as "file missing".
	ErrOffline = errors.New("fsx: root offline")
	// ErrStalled: a call on the root made no progress within the watchdog time. Offline class.
	ErrStalled = errors.New("fsx: root stalled")
	// ErrExists: the destination, or a name equal to it under simple case folding, exists.
	ErrExists = errors.New("fsx: destination exists")
	// ErrNotExist: the file (or the parent directory of a destination) does not exist.
	ErrNotExist = errors.New("fsx: file does not exist")
	// ErrBadPath: a malformed rel, or a path that is a directory or symbolic link where a file
	// is required. A programming error; it is returned before any system call when it can be.
	ErrBadPath = errors.New("fsx: bad path")
	// ErrShortWrite: Put received fewer or more bytes than its size, or the file system
	// accepted fewer bytes than were written. Retryable.
	ErrShortWrite = errors.New("fsx: short write")
	// ErrShortRead: Fetch read fewer bytes than the open file's size. Retryable.
	ErrShortRead = errors.New("fsx: short read")
	// ErrRenameFailed marks any failed rename (EXDEV included). Permanent: a refused rename is
	// reported, never worked around by copying.
	ErrRenameFailed = errors.New("fsx: rename failed")
	// ErrMarkerMissing: the root has no marker file at all (an empty mount point, or a folder
	// never set up as a root). It comes with ErrOffline: errors.Is(err, ErrMarkerMissing) tells
	// "no marker" apart from an unreadable or foreign one without reading State().Reason.
	ErrMarkerMissing = errors.New("fsx: marker missing")
	// ErrForeignRoot: InitRoot found a marker of another library or role.
	ErrForeignRoot = errors.New("fsx: directory holds a marker of another library or role")
	// ErrMismatch: Verify found a stored copy whose size or SHA-256 differs from the asset's.
	ErrMismatch = errors.New("fsx: stored copy does not match")
)

// errAbandoned is returned by steps of a call that the watchdog has already given up on. The
// caller has already received ErrStalled, so nobody sees it.
var errAbandoned = errors.New("fsx: call abandoned after a stall")

// Error is the error type of every Root method.
type Error struct {
	Op   string // the method: put, fetch, stat, rename, remove, mkdir, walk, online, …
	Role Role   // the role of the root
	Rel  string // the relative path the call was about
	Step string // the step that failed (see Steps), empty when the call failed before any step
	Kind error  // one of the sentinel errors above, or nil
	Err  error  // the underlying error (usually an *os.PathError or syscall.Errno), or nil
}

func (e *Error) Error() string {
	var b strings.Builder
	b.WriteString("fsx: ")
	b.WriteString(e.Op)
	if e.Role != "" || e.Rel != "" {
		b.WriteString(" ")
		b.WriteString(string(e.Role))
		b.WriteString(":")
		b.WriteString(e.Rel)
	}
	if e.Step != "" {
		b.WriteString(" [")
		b.WriteString(e.Step)
		b.WriteString("]")
	}
	if e.Kind != nil {
		b.WriteString(": ")
		b.WriteString(strings.TrimPrefix(e.Kind.Error(), "fsx: "))
	}
	if e.Err != nil {
		b.WriteString(": ")
		b.WriteString(e.Err.Error())
	}
	return b.String()
}

// Unwrap returns the sentinel and the cause, so errors.Is and errors.As see both.
func (e *Error) Unwrap() []error {
	out := make([]error, 0, 2)
	if e.Kind != nil {
		out = append(out, e.Kind)
	}
	if e.Err != nil {
		out = append(out, e.Err)
	}
	return out
}

// Class is what a caller does with an error (STORAGE.md 5.1).
type Class int

const (
	ClassNone      Class = iota // err == nil
	ClassOffline                // ErrOffline, ErrStalled: wait for the root; the operation keeps its place
	ClassRetryable              // retry with Backoff; no attempt limit
	ClassPermanent              // report it; never worked around silently
)

func (c Class) String() string {
	switch c {
	case ClassNone:
		return "none"
	case ClassOffline:
		return "offline"
	case ClassRetryable:
		return "retryable"
	case ClassPermanent:
		return "permanent"
	}
	return "unknown"
}

// retryableErrnos are the system errors that are worth retrying (STORAGE.md 5.1).
var retryableErrnos = []syscall.Errno{syscall.EIO, syscall.ENOTCONN, syscall.ESTALE, syscall.ETIMEDOUT, syscall.ENOSPC}

// Classify returns the class of err. The order matters: offline first, then anything that
// says "rename failed" (always permanent, even when the cause was EIO), then the permanent
// sentinels, then the retryable list. Anything unclassified is permanent.
func Classify(err error) Class {
	switch {
	case err == nil:
		return ClassNone
	case errors.Is(err, ErrOffline), errors.Is(err, ErrStalled):
		return ClassOffline
	case errors.Is(err, ErrRenameFailed), errors.Is(err, syscall.EXDEV):
		return ClassPermanent
	case errors.Is(err, ErrExists), errors.Is(err, ErrNotExist), errors.Is(err, ErrBadPath),
		errors.Is(err, ErrMismatch), errors.Is(err, ErrForeignRoot):
		return ClassPermanent
	case errors.Is(err, ErrShortWrite), errors.Is(err, ErrShortRead),
		errors.Is(err, io.ErrShortWrite), errors.Is(err, io.ErrUnexpectedEOF):
		return ClassRetryable
	}
	for _, e := range retryableErrnos {
		if errors.Is(err, e) {
			return ClassRetryable
		}
	}
	return ClassPermanent
}

// Backoff parameters (STORAGE.md 5.1 and 16.4).
const (
	BackoffFirst  = 5 * time.Second
	BackoffMax    = 10 * time.Minute
	BackoffJitter = 0.20
)

// BackoffBase is the delay before retry number attempt (1-based) without jitter: 5 s, 10 s,
// 20 s, … up to 10 minutes.
func BackoffBase(attempt int) time.Duration {
	if attempt < 1 {
		attempt = 1
	}
	d := BackoffFirst
	for i := 1; i < attempt; i++ {
		d *= 2
		if d >= BackoffMax {
			return BackoffMax
		}
	}
	return d
}

// Backoff is BackoffBase varied by ±20 %. u is a number in [0, 1); pass rand.Float64() (Jitter
// does that) or a fixed value in tests.
func Backoff(attempt int, u float64) time.Duration {
	base := float64(BackoffBase(attempt))
	f := 1 - BackoffJitter + 2*BackoffJitter*u
	return time.Duration(base * f)
}

// Jitter returns Backoff(attempt) with a random variation.
func Jitter(attempt int) time.Duration { return Backoff(attempt, rand.Float64()) }
