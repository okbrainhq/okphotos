package cache

import (
	"context"
	"errors"
	"fmt"
	"io"
)

// FetchFunc writes the content of a missing entry to w. For an original it is typically
//
//	func(ctx context.Context, w io.Writer) error { _, _, err := root.Fetch(rel, w); return err }
//
// The writer hashes as it goes; an Originals entry whose bytes do not hash to its key is
// rejected with ErrHashMismatch and never cached.
type FetchFunc func(ctx context.Context, w io.Writer) error

type flight struct {
	done    chan struct{} // closed when entry or err is set
	waiters int           // callers waiting besides the leader; each gets a pin
	entry   Entry
	err     error
}

// GetOrFetch returns a pinned handle to the entry, calling fetch to fill it on a miss. Concurrent
// calls for the same entry share one fetch (single flight): the first caller runs it with its
// own ctx and the others wait. If the leader's fetch fails, every waiter gets the same error,
// except that a waiter whose own ctx is still live retries when the leader's error was its
// context ending. A waiter whose ctx ends stops waiting and returns ctx.Err().
func (c *Cache) GetOrFetch(ctx context.Context, kind Kind, key Key, fetch FetchFunc) (*Handle, error) {
	key, err := kind.normalize(key)
	if err != nil {
		return nil, err
	}
	pk := pinKey{kind, kind.name(key)}
	for {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		c.mu.Lock()
		if h, ok := c.getLocked(pk); ok {
			c.mu.Unlock()
			c.touchFile(h)
			return h, nil
		}
		f := c.inflight[pk]
		if f == nil {
			f = &flight{done: make(chan struct{})}
			c.inflight[pk] = f
			c.mu.Unlock()
			return c.lead(ctx, kind, key, pk, f, fetch)
		}
		f.waiters++
		c.mu.Unlock()

		select {
		case <-f.done:
			if f.err == nil {
				return c.newHandle(f.entry), nil // the leader took our pin
			}
			if isContextErr(f.err) && ctx.Err() == nil {
				continue
			}
			return nil, f.err
		case <-ctx.Done():
			c.mu.Lock()
			var evicted []Entry
			select {
			case <-f.done:
				if f.err == nil {
					evicted = c.unpinLocked(pk)
				}
			default:
				f.waiters--
			}
			fn := c.onEvict
			c.mu.Unlock()
			notifyEvicted(fn, evicted)
			return nil, ctx.Err()
		}
	}
}

func isContextErr(err error) bool {
	return errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded)
}

// lead runs the fetch for a flight and resolves it.
func (c *Cache) lead(ctx context.Context, kind Kind, key Key, pk pinKey, f *flight, fetch FetchFunc) (h *Handle, err error) {
	resolved := false
	resolve := func(err error) {
		c.mu.Lock()
		f.err = err
		delete(c.inflight, pk)
		close(f.done)
		c.mu.Unlock()
		resolved = true
	}
	defer func() {
		if !resolved { // fetch panicked: release the waiters, let the panic continue
			resolve(errFetchAbandons)
		}
	}()

	w, err := c.Create(kind, key)
	if err != nil {
		resolve(err)
		return nil, err
	}
	if err := fetch(ctx, w); err != nil {
		w.Abort()
		err = fmt.Errorf("cache: fetch %s: %w", pk.name, err)
		resolve(err)
		return nil, err
	}
	_, err = w.commit(func(e Entry) {
		c.pins[pk] += 1 + f.waiters
		h = c.newHandle(e)
		f.entry = e
		delete(c.inflight, pk)
		close(f.done)
		resolved = true
	})
	if err != nil {
		resolve(err)
		return nil, err
	}
	return h, nil
}
