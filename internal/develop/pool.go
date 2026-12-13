package develop

import (
	"context"
	"sync/atomic"
)

// pool bounds the CPU work of Develop: base builds, renders, histograms and frame encoding each
// run inside one slot. Waiting for a slot respects the caller's context, so a superseded or
// abandoned request leaves the queue at once.
type pool struct {
	yield func() // preempt a speculative build when foreground work would queue
	slots chan struct{}
	inUse atomic.Int64
	peak  atomic.Int64
}

func newPool(n int) *pool { return &pool{slots: make(chan struct{}, n)} }

func (p *pool) acquire(ctx context.Context) error {
	if ctx.Err() != nil {
		return context.Cause(ctx)
	}
	if p.tryAcquire() {
		return nil
	}
	if p.yield != nil {
		p.yield()
	}
	select {
	case p.slots <- struct{}{}:
	case <-ctx.Done():
		return context.Cause(ctx)
	}
	p.acquired()
	return nil
}

func (p *pool) tryAcquire() bool {
	select {
	case p.slots <- struct{}{}:
		p.acquired()
		return true
	default:
		return false
	}
}

func (p *pool) acquired() {
	n := p.inUse.Add(1)
	for {
		old := p.peak.Load()
		if n <= old || p.peak.CompareAndSwap(old, n) {
			break
		}
	}
}

func (p *pool) release() {
	p.inUse.Add(-1)
	<-p.slots
}

func (p *pool) size() int     { return cap(p.slots) }
func (p *pool) busy() int     { return int(p.inUse.Load()) }
func (p *pool) peakBusy() int { return int(p.peak.Load()) }
