package backup

import (
	"context"
	"errors"
	"strconv"
	"strings"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
)

// Triggers (STORAGE.md 10): daily at a set time (default), every N minutes, after each applied
// batch (option), and "Back up now". The scheduler runs at most one backup at a time; a
// trigger that comes while one runs is folded into it (after_apply: one more run afterwards).

// maxWait bounds every sleep of the scheduler, so a changed wall clock (suspend, NTP step) is
// noticed within a minute.
const maxWait = time.Minute

// dailyTimes returns the most recent time of day `at` (HH:MM in loc) at or before now and the
// first one after now.
func dailyTimes(now time.Time, at string, loc *time.Location) (prev, next time.Time) {
	h, m := parseHHMM(at)
	l := now.In(loc)
	today := time.Date(l.Year(), l.Month(), l.Day(), h, m, 0, 0, loc)
	if !today.After(now) {
		return today, time.Date(l.Year(), l.Month(), l.Day()+1, h, m, 0, 0, loc)
	}
	return time.Date(l.Year(), l.Month(), l.Day()-1, h, m, 0, 0, loc), today
}

func parseHHMM(s string) (int, int) {
	hh, mm, ok := strings.Cut(s, ":")
	if !ok {
		return 3, 0
	}
	h, err1 := strconv.Atoi(hh)
	m, err2 := strconv.Atoi(mm)
	if err1 != nil || err2 != nil {
		return 3, 0
	}
	return h, m
}

// nextLocked returns when the next automatic backup is due; ok is false when none is
// scheduled (mode off and nothing pending, or no library or no backup root). A due time in
// the past means "now". Callers hold s.mu.
func (s *Service) nextLocked(now time.Time) (time.Time, bool) {
	if s.closed || s.opt.Catalog() == nil || s.opt.Root() == nil {
		return time.Time{}, false
	}
	if s.pending {
		return now, true
	}
	var regular time.Time
	ok := false
	switch s.sched.Schedule.Mode {
	case "daily":
		prev, next := dailyTimes(now, s.sched.Schedule.At, s.opt.Location)
		// A missed time (the daemon was not running, or the machine slept) is caught up at once.
		if s.lastTry.Before(prev) {
			regular = prev
		} else {
			regular = next
		}
		ok = true
	case "interval":
		if s.sched.Schedule.IntervalMinutes != nil {
			d := time.Duration(*s.sched.Schedule.IntervalMinutes) * time.Minute
			if s.lastTry.IsZero() {
				regular = now
			} else {
				regular = s.lastTry.Add(d)
			}
			ok = true
		}
	}
	if !s.retryAt.IsZero() && (!ok || s.retryAt.Before(regular)) {
		return s.retryAt, true
	}
	return regular, ok
}

// NextAt returns when the next automatic backup is due (ok false: none is scheduled).
func (s *Service) NextAt() (time.Time, bool) {
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.nextLocked(now)
}

// Start begins the scheduler. The time of the newest snapshot in the catalog is taken as the
// last attempt, so a restart does not back up again at once.
func (s *Service) Start() {
	s.mu.Lock()
	if s.started || s.closed {
		s.mu.Unlock()
		return
	}
	s.started = true
	s.mu.Unlock()
	if cat := s.opt.Catalog(); cat != nil {
		if rows, err := catalogRows(context.Background(), cat); err == nil && len(rows) > 0 {
			s.mu.Lock()
			if s.lastTry.IsZero() {
				s.lastTry = rows[0].At
			}
			s.mu.Unlock()
		}
	}
	go s.loop()
}

// Close stops the scheduler, cancels a backup it started and waits for the running backup or
// restore to end.
func (s *Service) Close() {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return
	}
	s.closed = true
	started := s.started
	s.mu.Unlock()
	close(s.stop)
	s.cancelCtx()
	if started {
		<-s.loopDone
	}
	s.run <- struct{}{} // wait for a running backup or restore
	<-s.run
}

// poke wakes the scheduler to recompute its next time.
func (s *Service) poke() {
	select {
	case s.wake <- struct{}{}:
	default:
	}
}

// AfterApply is the hook for the end of an applied batch (B4's executor, or C4): when the
// setting backup.schedule.after_apply is on, a backup is started soon (one more after a
// running one). Cheap and non-blocking.
func (s *Service) AfterApply() {
	s.mu.Lock()
	on := s.sched.Schedule.AfterApply
	if on {
		s.pending = true
	}
	s.mu.Unlock()
	if on {
		s.poke()
	}
}

// RunNow starts a `backup` job ("Back up now", POST /api/backup/run). It returns
// *jobs.RunningError when a backup job is unfinished. The job's result is a Result; with the
// backup root offline the job fails with root_offline and nothing is staged.
func (s *Service) RunNow() (jobs.Job, error) {
	if s.opt.Jobs == nil {
		return jobs.Job{}, errors.New("backup: RunNow needs Options.Jobs")
	}
	return s.opt.Jobs.Start(jobs.KindBackup, s.jobFunc(s.ctx))
}

func (s *Service) jobFunc(parent context.Context) jobs.Func {
	return func(ctx context.Context, t *jobs.Task) (any, error) {
		ctx, cancel := context.WithCancel(ctx)
		defer cancel()
		stop := context.AfterFunc(parent, cancel)
		defer stop()
		res, err := s.Run(ctx, t)
		if res == nil {
			return nil, err
		}
		return res, err
	}
}

func (s *Service) loop() {
	defer close(s.loopDone)
	for {
		now := s.now()
		s.mu.Lock()
		next, ok := s.nextLocked(now)
		busy := s.running
		s.mu.Unlock()
		wait := maxWait
		if ok && !busy {
			if !next.After(now) {
				s.trigger()
				// The run (or the skip) pokes when it ends; recompute after a short pause so a
				// skip that left nothing due does not spin.
				wait = time.Second
			} else if d := next.Sub(now); d < wait {
				wait = d
			}
		}
		select {
		case <-s.stop:
			return
		case <-s.wake:
		case <-s.opt.After(wait):
		}
	}
}

// trigger runs one due automatic backup, or skips it with a reason: the root is offline (no
// job, no staging: the skip is reported in the status and the `backup` event and retried with
// backoff), or nothing changed in the catalog since the last successful backup of this
// process.
func (s *Service) trigger() {
	cat, vol := s.opt.Catalog(), s.opt.Root()
	if cat == nil || vol == nil {
		return
	}
	// Never run automatic backups from an empty (0-asset) catalog: prevents overwriting real
	// backups after a lost var/state or fresh setup.
	assets, err := catalogAssetCount(context.Background(), cat)
	if err != nil {
		s.opt.Logf("backup: scheduled backup skipped: cannot inspect catalog: %v", err)
		return
	}
	if assets == 0 {
		s.mu.Lock()
		s.lastTry = s.now()
		s.pending = false
		s.retryAt = time.Time{}
		s.mu.Unlock()
		s.opt.Logf("backup: scheduled backup skipped: catalog is empty (0 assets)")
		s.publish()
		return
	}
	s.mu.Lock()
	unchanged := s.lastErr == nil && s.okCat == cat && s.okGen == cat.DB().Generation() && !s.lastDone.IsZero()
	s.mu.Unlock()
	if unchanged {
		s.mu.Lock()
		s.lastTry = s.now()
		s.pending = false
		s.mu.Unlock()
		s.opt.Logf("backup: scheduled backup skipped: the catalog has not changed since the last backup")
		s.publish()
		return
	}
	if err := vol.Online(); err != nil {
		now := s.now()
		e := classify(err)
		e.Message = "skipped: the backup root is not online: " + err.Error()
		s.mu.Lock()
		s.state, s.lastErr, s.lastTry = "failed", e, now
		s.failures++
		s.retryAt = now.Add(retryDelay(s.failures))
		s.mu.Unlock()
		s.opt.Logf("backup: %s", e.Message)
		s.publish()
		return
	}
	s.mu.Lock()
	s.running = true // until the job's Run takes over; cleared by endRun
	s.mu.Unlock()
	if s.opt.Jobs != nil {
		if _, err := s.opt.Jobs.Start(jobs.KindBackup, s.jobFunc(s.ctx)); err != nil {
			var re *jobs.RunningError
			s.mu.Lock()
			s.running = false
			if !errors.As(err, &re) {
				s.state, s.lastErr = "failed", classify(err)
			}
			s.mu.Unlock()
			if !errors.As(err, &re) {
				s.opt.Logf("backup: cannot start the scheduled backup: %v", err)
			}
		}
		return
	}
	go func() {
		if _, err := s.Run(s.ctx, nil); err != nil {
			s.opt.Logf("backup: scheduled backup failed: %v", err)
		}
	}()
}

// retryDelay is the backoff after a failed attempt (STORAGE.md 5.1: 5 s doubling to 10 min,
// ±20 %).
func retryDelay(failures int) time.Duration { return fsx.Jitter(failures) }
