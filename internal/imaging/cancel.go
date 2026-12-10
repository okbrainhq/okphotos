package imaging

/*
#include "okphoto.h"
*/
import "C"

import (
	"context"
	"sync"
)

// callWithCancel runs fn, a long call into the core, with an okp_cancel flag that is raised
// when ctx is done. The flag is C memory (the running call reads it while another goroutine
// raises it) and is freed only after fn has returned and the raising goroutine can no longer
// touch it. With a context that can never be cancelled fn gets NULL. If ctx is already done
// the flag is raised before the call, which then returns OKP_E_CANCELLED at its first check.
// No Go lock is held while fn runs.
func callWithCancel(ctx context.Context, fn func(c *C.okp_cancel) C.int) C.int {
	if ctx == nil || ctx.Done() == nil {
		return fn(nil)
	}
	p := C.okp_cancel_new()
	if p == nil {
		return C.OKP_E_NOMEM
	}
	tok := &cancelToken{p: p}
	if ctx.Err() != nil {
		C.okp_cancel_request(p)
	}
	stop := context.AfterFunc(ctx, tok.request)
	rc := fn(p)
	stop()
	// If the AfterFunc has started it is about to take the lock; after this it sees nil.
	tok.mu.Lock()
	tok.p = nil
	tok.mu.Unlock()
	C.okp_cancel_free(p)
	return rc
}

type cancelToken struct {
	mu sync.Mutex
	p  *C.okp_cancel
}

func (t *cancelToken) request() {
	t.mu.Lock()
	if t.p != nil {
		C.okp_cancel_request(t.p)
	}
	t.mu.Unlock()
}
