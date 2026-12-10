package server

import (
	"errors"
	"net/http"

	"okphotos/internal/jobs"
)

// StartJob starts a job for an endpoint and maps the manager's refusals to API errors:
// 409 job_running (with job_id) for an exclusive kind that is already running, 503 unavailable
// during shutdown. The endpoint then answers with WriteJobStarted:
//
//	job, herr := s.StartJob(jobs.KindBackup, run)
//	if herr != nil {
//		server.WriteError(w, herr)
//		return
//	}
//	server.WriteJobStarted(w, job, nil)
func (s *Server) StartJob(kind jobs.Kind, fn jobs.Func) (jobs.Job, *HTTPError) {
	job, err := s.jobs.Start(kind, fn)
	if err != nil {
		return jobs.Job{}, JobStartError(err)
	}
	return job, nil
}

// JobStartError maps an error of jobs.Manager.Start to an API error.
func JobStartError(err error) *HTTPError {
	var re *jobs.RunningError
	switch {
	case errors.As(err, &re):
		return NewError(http.StatusConflict, "job_running", "a "+string(re.Kind)+" job is already running").With("job_id", re.JobID)
	case errors.Is(err, jobs.ErrClosed):
		return NewError(http.StatusServiceUnavailable, "unavailable", "the daemon is shutting down")
	default:
		return NewError(http.StatusInternalServerError, "internal_error", "cannot start the job: "+err.Error())
	}
}

// WriteJobStarted writes 202 {"job_id": …} plus any extra members (docs/API.md 1.5).
func WriteJobStarted(w http.ResponseWriter, job jobs.Job, extra map[string]any) {
	body := map[string]any{}
	for k, v := range extra {
		body[k] = v
	}
	body["job_id"] = job.ID
	WriteJSON(w, http.StatusAccepted, body)
}

func jobNotFound(id string) *HTTPError {
	return NewError(http.StatusNotFound, "job_not_found", "no job "+id)
}

func kindNames() []string {
	out := make([]string, len(jobs.Kinds))
	for i, k := range jobs.Kinds {
		out[i] = string(k)
	}
	return out
}

func stateNames() []string {
	out := make([]string, len(jobs.States))
	for i, st := range jobs.States {
		out[i] = string(st)
	}
	return out
}

// GET /api/jobs?state=&kind=&limit= (docs/API.md 2.3): newest first.
func (s *Server) handleJobs(w http.ResponseWriter, r *http.Request, _ Params) {
	if herr := CheckQuery(r, "state", "kind", "limit"); herr != nil {
		WriteError(w, herr)
		return
	}
	states, herr := QueryList(r, "state", stateNames())
	if herr != nil {
		WriteError(w, herr)
		return
	}
	kinds, herr := QueryList(r, "kind", kindNames())
	if herr != nil {
		WriteError(w, herr)
		return
	}
	limit, herr := QueryInt(r, "limit", 100, 1, 500)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	f := jobs.Filter{Limit: limit}
	for _, st := range states {
		f.States = append(f.States, jobs.State(st))
	}
	for _, k := range kinds {
		f.Kinds = append(f.Kinds, jobs.Kind(k))
	}
	WriteJSON(w, http.StatusOK, map[string]any{"jobs": s.jobs.List(f)})
}

// GET /api/jobs/{id}?log_after=N: the job and its log.
func (s *Server) handleJob(w http.ResponseWriter, r *http.Request, p Params) {
	if herr := CheckQuery(r, "log_after"); herr != nil {
		WriteError(w, herr)
		return
	}
	after, herr := QueryInt(r, "log_after", -1, 0, 1<<31-1)
	if herr != nil {
		WriteError(w, herr)
		return
	}
	id := p["id"]
	job, ok := s.jobs.Get(id)
	if !jobs.ValidID(id) || !ok {
		WriteError(w, jobNotFound(id))
		return
	}
	lines, next, err := s.jobs.Log(id, after)
	if errors.Is(err, jobs.ErrNotFound) {
		WriteError(w, jobNotFound(id))
		return
	}
	if err != nil {
		s.log.Printf("job %s: reading the log: %v", id, err)
		WriteError(w, NewError(http.StatusInternalServerError, "internal_error", "cannot read the job log; see the daemon log"))
		return
	}
	WriteJSON(w, http.StatusOK, map[string]any{"job": job, "log": lines, "log_next": next})
}

// POST /api/jobs/{id}/cancel (no body, or {}).
func (s *Server) handleJobCancel(w http.ResponseWriter, r *http.Request, p Params) {
	if herr := CheckQuery(r); herr != nil {
		WriteError(w, herr)
		return
	}
	if herr := DecodeEmptyBody(r); herr != nil {
		WriteError(w, herr)
		return
	}
	id := p["id"]
	if !jobs.ValidID(id) {
		WriteError(w, jobNotFound(id))
		return
	}
	job, err := s.jobs.Cancel(id)
	switch {
	case errors.Is(err, jobs.ErrNotFound):
		WriteError(w, jobNotFound(id))
	case errors.Is(err, jobs.ErrFinished):
		WriteError(w, NewError(http.StatusConflict, "job_finished", "job "+id+" has already ended ("+string(job.State)+")"))
	case err != nil:
		WriteError(w, err)
	default:
		WriteJSON(w, http.StatusOK, map[string]any{"job": job})
	}
}
