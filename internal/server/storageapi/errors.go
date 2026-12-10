package storageapi

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"

	"okphotos/internal/backup"
	"okphotos/internal/catalog"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
)

// codeStatus is the HTTP status of the error codes of docs/API.md section 11 that this package
// can answer with, for errors that only carry a code (ErrorCode).
var codeStatus = map[string]int{
	"bad_request":        http.StatusBadRequest,
	"conflict":           http.StatusConflict,
	"not_implemented":    http.StatusNotImplemented,
	"unavailable":        http.StatusServiceUnavailable,
	"no_library":         http.StatusConflict,
	"library_exists":     http.StatusConflict,
	"job_running":        http.StatusConflict,
	"fs_not_found":       http.StatusNotFound,
	"fs_denied":          http.StatusForbidden,
	"fs_not_dir":         http.StatusBadRequest,
	"source_in_state":    http.StatusConflict,
	"scan_not_found":     http.StatusNotFound,
	"scan_not_ready":     http.StatusConflict,
	"root_invalid":       http.StatusBadRequest,
	"marker_missing":     http.StatusConflict,
	"root_foreign":       http.StatusConflict,
	"root_in_use":        http.StatusConflict,
	"root_offline":       http.StatusServiceUnavailable,
	"plan_stale":         http.StatusConflict,
	"plan_empty":         http.StatusConflict,
	"op_not_found":       http.StatusNotFound,
	"snapshot_not_found": http.StatusNotFound,
	"snapshot_invalid":   http.StatusUnprocessableEntity,
	"rebuild_not_found":  http.StatusNotFound,
	"no_preview":         http.StatusNotFound,
	"asset_not_found":    http.StatusNotFound,
	"folder_not_found":   http.StatusNotFound,
}

func noLibrary() *server.HTTPError {
	return server.NewError(http.StatusConflict, "no_library", "there is no library yet: set the storage roots or restore a backup")
}

func notImplementedB7() *server.HTTPError {
	return server.NewError(http.StatusNotImplemented, "not_implemented",
		"this endpoint is part of the contract (docs/API.md) but work package B7 has not landed yet").With("owner", "B7")
}

func rootOffline(role string) *server.HTTPError {
	return server.NewError(http.StatusServiceUnavailable, "root_offline", "the "+role+" root is not online").With("root", role)
}

// apiError maps the errors of the storage packages to the error codes of docs/API.md 11.
// Unexpected errors are logged and answered with 500 internal_error.
func (s *Service) apiError(r *http.Request, err error) error {
	var he *server.HTTPError
	var re *jobs.RunningError
	var stale *storage.StaleError
	var kinds *storage.KindsError
	var nf *storage.NotFoundError
	var ce *storage.ConflictError
	var be *backup.Error
	var pe *catalog.ParamError
	var cnf *catalog.NotFoundError
	var coded interface {
		error
		ErrorCode() string
	}
	switch {
	case err == nil:
		return nil
	case errors.As(err, &he):
		return he
	case errors.Is(err, server.ErrNoLibrary):
		return noLibrary()
	case errors.As(err, &re), errors.Is(err, jobs.ErrClosed):
		return server.JobStartError(err)
	case errors.As(err, &stale):
		var cur any
		if stale.CurrentPlanID != "" {
			cur = stale.CurrentPlanID
		}
		return server.NewError(http.StatusConflict, "plan_stale", "the plan changed since it was fetched").With("current_plan_id", cur)
	case errors.Is(err, storage.ErrPlanEmpty):
		return server.NewError(http.StatusConflict, "plan_empty", "the selected groups of the plan have no operation")
	case errors.As(err, &kinds):
		return server.BadRequest("kinds", "unknown group kind "+kinds.Kind)
	case errors.As(err, &nf):
		if nf.What == "op" || nf.What == "operation" {
			e := server.NewError(http.StatusNotFound, "op_not_found", err.Error())
			if len(nf.IDs) > 0 {
				e.With("ids", nf.IDs)
			}
			return e
		}
		return server.NewError(http.StatusNotFound, nf.What+"_not_found", err.Error())
	case errors.As(err, &ce):
		e := server.NewError(http.StatusConflict, "conflict", ce.Message)
		if len(ce.IDs) > 0 {
			e.With("ids", ce.IDs)
		}
		return e
	case errors.Is(err, storage.ErrClosed):
		return server.NewError(http.StatusServiceUnavailable, "unavailable", "the storage engine is restarting; try again")
	case errors.As(err, &pe):
		return server.BadRequest(pe.Param, pe.Param+" "+pe.Message)
	case errors.As(err, &cnf):
		return server.NewError(http.StatusNotFound, cnf.What+"_not_found", err.Error())
	case errors.As(err, &be) && codeStatus[be.Code] != 0:
		return server.NewError(codeStatus[be.Code], be.Code, be.ErrorMessage())
	case errors.As(err, &coded) && codeStatus[coded.ErrorCode()] != 0:
		msg := coded.Error()
		if m, ok := coded.(interface{ ErrorMessage() string }); ok {
			msg = m.ErrorMessage()
		}
		return server.NewError(codeStatus[coded.ErrorCode()], coded.ErrorCode(), msg)
	case errors.Is(err, context.Canceled) && r != nil && r.Context().Err() != nil:
		return server.NewError(http.StatusServiceUnavailable, "unavailable", "request cancelled")
	case sqlite.IsBusy(err):
		return server.NewError(http.StatusServiceUnavailable, "unavailable", "the catalog is busy; try again")
	}
	where := ""
	if r != nil {
		where = r.Method + " " + r.URL.Path + ": "
	}
	s.log.Printf("%s%v", where, err)
	return server.NewError(http.StatusInternalServerError, "internal_error", "internal error; see the daemon log")
}

// fail writes the API error for err.
func (s *Service) fail(w http.ResponseWriter, r *http.Request, err error) {
	server.WriteError(w, s.apiError(r, err))
}

func jsonString(v any) (string, error) {
	b, err := json.Marshal(v)
	return string(b), err
}
