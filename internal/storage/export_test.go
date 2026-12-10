package storage

import "context"

// CheckIndex compares the executor's index of live operations with the catalog.
func (e *Engine) CheckIndex(ctx context.Context) (missing, stale []int64, err error) {
	return e.checkIndex(ctx)
}
