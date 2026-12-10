package storage

import (
	"context"
	"errors"
	"fmt"
	"time"

	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
)

// The apply policies of STORAGE.md 7.5. `manual` does nothing here. `scheduled` applies once a
// day at Settings.ApplyAt (local time of the machine); `idle` applies after
// Settings.IdleMinutes without API input (Touch). Both take the groups of the plan that are
// not held: demotions lower a photo's replica count, so they wait for ApproveDemotions unless
// the setting auto_demote is on.

// parseAt parses "HH:MM".
func parseAt(s string) (h, m int, err error) {
	if len(s) != 5 || s[2] != ':' {
		return 0, 0, fmt.Errorf("storage: apply.at %q is not HH:MM", s)
	}
	if _, err := fmt.Sscanf(s, "%02d:%02d", &h, &m); err != nil || h < 0 || h > 23 || m < 0 || m > 59 {
		return 0, 0, fmt.Errorf("storage: apply.at %q is not HH:MM", s)
	}
	return h, m, nil
}

// lastOccurrence is the most recent HH:MM local time at or before now.
func lastOccurrence(now time.Time, h, m int) time.Time {
	t := time.Date(now.Year(), now.Month(), now.Day(), h, m, 0, 0, now.Location())
	if t.After(now) {
		t = t.AddDate(0, 0, -1)
	}
	return t
}

// policyDue reports whether the automatic apply is due now, and why.
func (e *Engine) policyDue(now time.Time) (bool, string) {
	s := e.settings()
	key := fmt.Sprintf("%s|%s|%d", s.ApplyPolicy, s.ApplyAt, s.IdleMinutes)
	e.mu.Lock()
	defer e.mu.Unlock()
	if key != e.armedKey {
		// The policy was just switched on (or the daemon just started): it watches from now.
		// A time of day that passed before is not caught up.
		e.armedKey, e.armedAt = key, now
	}
	switch s.ApplyPolicy {
	case PolicyScheduled:
		h, m, err := parseAt(s.ApplyAt)
		if err != nil {
			return false, ""
		}
		at := lastOccurrence(now, h, m)
		if at.After(e.armedAt) && at.After(e.lastFire) {
			return true, "scheduled at " + s.ApplyAt
		}
	case PolicyIdle:
		idle := time.Duration(s.IdleMinutes) * time.Minute
		if now.Sub(e.lastInput) >= idle && !e.lastFire.After(e.lastInput) {
			return true, fmt.Sprintf("idle for %d minutes", s.IdleMinutes)
		}
	}
	return false, ""
}

// PolicyTick evaluates the apply policy once: when an automatic apply is due it computes the
// plan and applies the groups that are not held. The scheduler calls it every
// Config.PolicyTick; tests call it directly. fired is true when a batch was started.
func (e *Engine) PolicyTick(ctx context.Context) (fired bool, res ApplyResult, err error) {
	now := e.clock.Now()
	due, why := e.policyDue(now)
	if !due {
		return false, res, nil
	}
	res, err = e.AutoApply(ctx)
	var running *jobs.RunningError
	switch {
	case errors.As(err, &running), errors.Is(err, ErrPlanStale):
		// An apply is running, or the plan moved under us: look again at the next tick.
		return false, res, nil
	case err != nil && !errors.Is(err, ErrPlanEmpty):
		return false, res, err
	}
	e.mu.Lock()
	e.lastFire = now
	e.mu.Unlock()
	if errors.Is(err, ErrPlanEmpty) {
		return false, res, nil
	}
	e.logf("storage: automatic apply (%s): batch %d", why, res.BatchID)
	return true, res, nil
}

// AutoApply is what the scheduled and idle policies do: apply the current plan with the
// default kinds. Held demotions stay in the plan. ErrPlanEmpty when there is nothing to do.
func (e *Engine) AutoApply(ctx context.Context) (ApplyResult, error) {
	p, err := e.Plan(ctx)
	if err != nil {
		return ApplyResult{}, err
	}
	kinds := p.DefaultKinds()
	if len(kinds) == 0 {
		return ApplyResult{}, ErrPlanEmpty
	}
	return e.ApplyJob(ctx, p.ID, kinds)
}

func (e *Engine) policyLoop() {
	defer e.wg.Done()
	var lastPrune time.Time
	for {
		select {
		case <-e.ctx.Done():
			return
		case <-e.clock.After(e.cfg.PolicyTick):
		}
		if _, _, err := e.PolicyTick(e.ctx); err != nil && e.ctx.Err() == nil {
			e.logf("storage: automatic apply: %v", err)
		}
		if now := e.clock.Now(); now.Sub(lastPrune) >= 24*time.Hour {
			lastPrune = now
			if _, err := e.Prune(e.ctx); err != nil && e.ctx.Err() == nil {
				e.logf("storage: pruning old operations: %v", err)
			}
		}
	}
}

// planLoop sends the `plan` event when the diff changed, at most once a second.
func (e *Engine) planLoop() {
	defer e.wg.Done()
	t := time.NewTicker(time.Second)
	defer t.Stop()
	for {
		select {
		case <-e.ctx.Done():
			return
		case <-t.C:
		}
		e.mu.Lock()
		dirty := e.planDirty
		e.planDirty = false
		e.mu.Unlock()
		if !dirty {
			continue
		}
		p, err := e.Plan(e.ctx)
		if err != nil {
			continue
		}
		e.mu.Lock()
		same := e.lastPlan == p.ID
		e.lastPlan = p.ID
		e.mu.Unlock()
		if !same {
			e.pub.Publish(events.Plan(PlanEvent(p)))
		}
	}
}

// PlanEvent is the payload of the `plan` event for a plan (docs/API.md 2).
func PlanEvent(p *Plan) events.PlanData {
	return events.PlanData{
		PlanID: p.ID,
		Counts: events.PlanCounts{Promote: p.Group(KindPromote).Count, Demote: p.Group(KindDemote).Count,
			Move: p.Group(KindMove).Count, SidecarPut: p.Group(KindSidecarPut).Count, Trash: p.Group(KindTrash).Count},
		HeldDemotions: p.HeldDemotions(),
		Bytes:         p.Totals.Bytes,
	}
}
