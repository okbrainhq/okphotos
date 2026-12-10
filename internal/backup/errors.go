package backup

import (
	"context"
	"errors"
	"fmt"
	"syscall"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
)

// Error codes (docs/API.md 11) carried by *Error. The job manager turns ErrorCode into the
// job's error object; C4 maps the codes with an HTTP status to its responses.
const (
	CodeRootOffline      = "root_offline"       // 503: the backup root is unset, offline, stalled or foreign
	CodeMarkerMissing    = "marker_missing"     // 409: the path has no marker (restore from a path)
	CodeRootForeign      = "root_foreign"       // 409: not a backup marker, or another library's
	CodeFsNotFound       = "fs_not_found"       // 404: the path does not exist
	CodeNoLibrary        = "no_library"         // 409: no catalog to back up
	CodeLibraryExists    = "library_exists"     // 409: restore over a catalog without Replace
	CodeSnapshotNotFound = "snapshot_not_found" // 404
	CodeSnapshotInvalid  = "snapshot_invalid"   // 422: hash, gzip, integrity, library or schema check failed
	CodeConflict         = "conflict"           // 409: a backup or restore is already running
	CodeHashMismatch     = "hash_mismatch"      // job error: what landed on the root is not what was written
	CodeNoSpace          = "no_space"           // job error: ENOSPC
	CodeIOError          = "io_error"           // job error: other retryable I/O errors
	CodeTimeout          = "timeout"            // job error: ETIMEDOUT
	CodeInternal         = "internal_error"
)

// Error is an error with a stable code. Retryable reports whether the scheduler should try
// again soon (with backoff) rather than at the next regular time.
type Error struct {
	Code      string
	Message   string
	Retryable bool
	Err       error
}

func (e *Error) Error() string {
	if e.Err != nil && e.Message == "" {
		return e.Code + ": " + e.Err.Error()
	}
	return e.Code + ": " + e.Message
}

// ErrorCode is the API error code.
func (e *Error) ErrorCode() string { return e.Code }

// ErrorMessage is the message without the code.
func (e *Error) ErrorMessage() string {
	if e.Message == "" && e.Err != nil {
		return e.Err.Error()
	}
	return e.Message
}

func (e *Error) Unwrap() error { return e.Err }

func newErr(code string, err error, format string, args ...any) *Error {
	return &Error{Code: code, Message: fmt.Sprintf(format, args...), Err: err}
}

// ErrSchemaTooNew is wrapped by the snapshot_invalid error of a restore whose snapshot was
// written by a newer OKPhotos (errors.As finds the *catalog.ErrSchemaTooNew too).
var ErrSchemaTooNew = errors.New("backup: the snapshot's schema is newer than this program")

// CodeOf returns the code of err: the code of an *Error in its chain, otherwise a code derived
// from the fsx error class and errno.
func CodeOf(err error) string {
	var e *Error
	if errors.As(err, &e) {
		return e.Code
	}
	return classify(err).Code
}

// classify turns an error of an fsx call into an *Error (the message keeps the original text).
func classify(err error) *Error {
	if err == nil {
		return nil
	}
	var be *Error
	if errors.As(err, &be) {
		return be
	}
	if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return &Error{Code: "cancelled", Message: err.Error(), Err: err}
	}
	var tooNew *catalog.ErrSchemaTooNew
	if errors.As(err, &tooNew) {
		return &Error{Code: CodeSnapshotInvalid, Message: err.Error(), Err: err}
	}
	e := &Error{Message: err.Error(), Err: err}
	switch {
	case errors.Is(err, fsx.ErrMismatch):
		e.Code, e.Retryable = CodeHashMismatch, true
	case fsx.Classify(err) == fsx.ClassOffline:
		e.Code, e.Retryable = CodeRootOffline, true
	case errors.Is(err, syscall.ENOSPC):
		e.Code, e.Retryable = CodeNoSpace, true
	case errors.Is(err, syscall.ETIMEDOUT):
		e.Code, e.Retryable = CodeTimeout, true
	case fsx.Classify(err) == fsx.ClassRetryable:
		e.Code, e.Retryable = CodeIOError, true
	case errors.Is(err, fsx.ErrNotExist), errors.Is(err, fsx.ErrExists):
		// On the backup root these mean a write that was lost after a clean close, or a leftover
		// of a run that was killed: the next attempt repairs and writes again.
		e.Code, e.Retryable = CodeIOError, true
	default:
		e.Code = CodeInternal
	}
	return e
}
