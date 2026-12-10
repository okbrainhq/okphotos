package reconcile

import (
	"context"
	"os"
	"time"
)

// throttle holds a byte rate over the whole of a deep verify: after n bytes it lets the reader
// go on only once n/rate seconds have passed since it started. A pause longer than a second
// (a slow file, a yield to foreground work) is not paid back with a burst.
type throttle struct {
	rate  int64 // bytes per second; <= 0: no limit
	start time.Time
	n     int64
	sleep func(ctx context.Context, d time.Duration) error
}

func newThrottle(rate int64) *throttle {
	return &throttle{rate: rate, start: time.Now(), sleep: sleepCtx}
}

func sleepCtx(ctx context.Context, d time.Duration) error {
	t := time.NewTimer(d)
	defer t.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-t.C:
		return nil
	}
}

// take accounts for n bytes and waits until the rate allows them.
func (t *throttle) take(ctx context.Context, n int) error {
	if t.rate <= 0 {
		return ctx.Err()
	}
	t.n += int64(n)
	due := t.start.Add(time.Duration(float64(t.n) / float64(t.rate) * float64(time.Second)))
	now := time.Now()
	if lag := now.Sub(due); lag > time.Second {
		// Behind by more than a second: start counting afresh from now.
		t.start, t.n = now, 0
		return ctx.Err()
	}
	if d := due.Sub(now); d > 0 {
		return t.sleep(ctx, d)
	}
	return ctx.Err()
}

// throttledDiscard is the writer a deep verify hashes through: it discards the bytes (fsx.Fetch
// hashes them) at the throttle's rate, and stops when ctx ends.
type throttledDiscard struct {
	ctx context.Context
	t   *throttle
}

func (w *throttledDiscard) Write(p []byte) (int, error) {
	if err := w.t.take(w.ctx, len(p)); err != nil {
		return 0, err
	}
	return len(p), nil
}

func statFile(p string) (os.FileInfo, error) { return os.Stat(p) }
