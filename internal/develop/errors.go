package develop

import (
	"context"
	"errors"
	"net/http"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server"
)

// Errors of docs/API.md section 11 used by this package.

func errSessionGoneHTTP() *server.HTTPError {
	return server.NewError(http.StatusNotFound, "session_gone", "the Develop session is closed; open it again")
}

func errSupersededHTTP() *server.HTTPError {
	return server.NewError(http.StatusConflict, "superseded", "a newer request replaced this one")
}

func errNotReady() *server.HTTPError {
	return server.NewError(http.StatusServiceUnavailable, "not_ready", "the photo is still being fetched or decoded")
}

func errDecodeFailed(msg string) *server.HTTPError {
	return server.NewError(http.StatusUnprocessableEntity, "decode_failed", msg)
}

func errUnavailable(msg string) *server.HTTPError {
	return server.NewError(http.StatusServiceUnavailable, "unavailable", msg)
}

func errInternal() *server.HTTPError {
	return server.NewError(http.StatusInternalServerError, "internal_error", "internal error; see the daemon log")
}

func errAssetNotFound(ids []int64) *server.HTTPError {
	return server.NewError(http.StatusNotFound, "asset_not_found", "no such asset").With("ids", ids)
}

func errUnsupportedFile(reason string) *server.HTTPError {
	return server.NewError(http.StatusConflict, "unsupported_file", "this file cannot be developed ("+reason+")").With("reason", reason)
}

// paramsError maps a params document the core refused: 400 bad_params naming the key. Any
// other failure of the core is unexpected here.
func paramsError(err error) *server.HTTPError {
	var ce *imaging.Error
	if errors.As(err, &ce) && ce.Code == imaging.CodeParams {
		return server.NewError(http.StatusBadRequest, "bad_params", ce.Msg).With("field", ce.Field)
	}
	return errInternal()
}

// failureText is the message of a failed base: the core's own for core errors.
func failureText(err error) string {
	var ce *imaging.Error
	if errors.As(err, &ce) {
		return ce.Msg
	}
	return err.Error()
}

// baseFailure maps the error of a failed session or base build (API.md 6.3: 422 decode_failed
// with the core's message; root_offline and full caches are temporary).
func baseFailure(err error) *server.HTTPError {
	var ro *RootOfflineError
	switch {
	case errors.As(err, &ro):
		return server.NewError(http.StatusServiceUnavailable, "root_offline", ro.Error()).With("root", ro.Root)
	case errors.Is(err, errCacheFull):
		return errUnavailable("not enough memory for this photo's base image; close other photos and retry")
	case errors.Is(err, errSessionGone), errors.Is(err, errModuleClosed):
		return errSessionGoneHTTP()
	case errors.Is(err, errSuperseded):
		return errSupersededHTTP()
	}
	var ce *imaging.Error
	if errors.As(err, &ce) {
		if ce.Code == imaging.CodeNoMem || ce.Code == imaging.CodeLimit {
			return errUnavailable(ce.Msg)
		}
		return errDecodeFailed(ce.Msg)
	}
	return errDecodeFailed(err.Error())
}

// requestEnded maps the end of a request context: a newer request (409 superseded), the
// session closing (404 session_gone), or the client going away (nobody reads the answer).
func requestEnded(ctx context.Context) *server.HTTPError {
	switch cause := context.Cause(ctx); {
	case errors.Is(cause, errSuperseded):
		return errSupersededHTTP()
	case errors.Is(cause, errSessionGone), errors.Is(cause, errModuleClosed):
		return errSessionGoneHTTP()
	default:
		return errUnavailable("the request was cancelled")
	}
}

// runError maps a failure while rendering: cancellation through the request context, else the
// core's error.
func runError(ctx context.Context, err error) *server.HTTPError {
	if ctx.Err() != nil {
		return requestEnded(ctx)
	}
	var ce *imaging.Error
	if errors.As(err, &ce) {
		switch ce.Code {
		case imaging.CodeParams:
			return paramsError(err)
		case imaging.CodeNoMem, imaging.CodeLimit:
			return errUnavailable(ce.Msg)
		case imaging.CodeInvalid:
			return server.BadRequest("view", ce.Msg)
		}
		return errDecodeFailed(ce.Msg)
	}
	return baseFailure(err)
}

// catalogError maps a catalog failure.
func catalogError(err error) *server.HTTPError {
	var he *server.HTTPError
	var nf *catalog.NotFoundError
	var pe *catalog.ParamError
	var ce *catalog.ConflictError
	switch {
	case errors.As(err, &he):
		return he
	case errors.Is(err, server.ErrNoLibrary):
		return server.NewError(http.StatusConflict, "no_library", "there is no library yet: set the storage roots or restore a backup")
	case errors.As(err, &nf):
		if nf.What == "asset" {
			return errAssetNotFound(nf.IDs)
		}
		return server.NewError(http.StatusNotFound, nf.What+"_not_found", "no such "+nf.What)
	case errors.As(err, &pe):
		return server.BadRequest(pe.Param, pe.Param+" "+pe.Message)
	case errors.As(err, &ce):
		return server.NewError(http.StatusConflict, ce.Code, ce.Message)
	case errors.Is(err, context.Canceled), errors.Is(err, context.DeadlineExceeded):
		return errUnavailable("the request was cancelled")
	}
	return errInternal()
}
