package reconcile

import (
	"context"
	"errors"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/jobs"
)

// AfterRestore starts the reconcile that a restore from backup asks for (backup.ReconcileNeeded,
// STORAGE.md 10): a quick verify of both tier roots as a storage_verify job. The restored catalog
// is older than the roots; the verify compares them, takes over the metadata of sidecars that
// are newer than the catalog, and stores the repair plan (photos imported or moved since the
// snapshot come back through adopt). It clears the flag when it completes. It returns the job
// id, or "" when no reconcile is needed or a tier root is not online (the flag stays, and the
// daemon calls this again at its next start; the owner can also verify from Storage).
// The daemon calls it after a restore job (its verify_job_id) and once at start.
func (r *Reconciler) AfterRestore(ctx context.Context) (string, error) {
	need, info, err := backup.ReconcileNeeded(ctx, r.cat)
	if err != nil || !need {
		return "", err
	}
	j, err := r.VerifyJob(ctx, VerifyRequest{Depth: DepthQuick})
	var off *RootOfflineError
	var run *jobs.RunningError
	switch {
	case errors.As(err, &off):
		r.logf("reconcile: the catalog restored from %s needs a reconcile; waiting for the %s root", info.Snapshot, off.Root)
		return "", nil
	case errors.As(err, &run):
		return run.JobID, nil
	case err != nil:
		return "", err
	}
	return j.JobID, nil
}

// Start runs the nightly deep verify slices (settings deep_verify: mode nightly, one slice of
// slice_minutes at `at`, local time) until Close. A slice is a deep verify job that continues
// the unfinished one; when that one completes, the next night starts a new pass.
func (r *Reconciler) Start() {
	r.mu.Lock()
	if r.stop != nil {
		r.mu.Unlock()
		return
	}
	ctx, cancel := context.WithCancel(context.Background())
	r.stop = cancel
	r.done = make(chan struct{})
	r.mu.Unlock()
	go r.schedule(ctx)
}

// Close stops the scheduler (a running slice is a job: the job manager's shutdown stops it,
// with its position saved).
func (r *Reconciler) Close() {
	r.mu.Lock()
	stop, done := r.stop, r.done
	r.stop = nil
	r.mu.Unlock()
	if stop != nil {
		stop()
		<-done
	}
}

// nextSlice is the next time a nightly slice starts after now, or zero when off.
func nextSlice(s Settings, now time.Time) time.Time {
	if s.DeepVerifyMode != "nightly" {
		return time.Time{}
	}
	at, err := time.ParseInLocation("15:04", s.DeepVerifyAt, now.Location())
	if err != nil {
		return time.Time{}
	}
	t := time.Date(now.Year(), now.Month(), now.Day(), at.Hour(), at.Minute(), 0, 0, now.Location())
	if !t.After(now) {
		t = t.AddDate(0, 0, 1)
	}
	return t
}

func (r *Reconciler) schedule(ctx context.Context) {
	defer close(r.done)
	for {
		s := r.settings()
		next := nextSlice(s, r.now())
		wait := time.Minute // settings may change: look again
		if !next.IsZero() {
			if d := next.Sub(r.now()); d < wait {
				wait = d
			}
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(wait):
		}
		if next.IsZero() || r.now().Before(next) || r.cfg.Jobs == nil {
			continue
		}
		slice := time.Duration(s.SliceMinutes) * time.Minute
		if _, err := r.VerifyJob(ctx, VerifyRequest{Depth: DepthDeep, Slice: slice}); err != nil {
			r.logf("reconcile: nightly deep verify not started: %v", err)
		}
	}
}
