package storage

import (
	"context"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

// Recovery describes what the startup recovery found.
type Recovery struct {
	Interrupted int // operations that were running when the process died
	Live        int // operations that resume now (queued, retrying, blocked)
	Stores      int // store operations created for inbox assets that had none
	Batches     int // batches that still have live operations
	Repinned    int // local copies pinned again for operations in their copy phase
}

// Recover is the startup recovery; Start calls it before anything runs. The catalog is the
// only memory the executor has, so recovery is short:
//
//   - an operation left `running` was in flight when the process died: it goes back to `queued`
//     at ops.step, and that step replays (every step first checks whether its effect exists);
//   - `retrying` and `blocked` operations keep their state and their retry time;
//   - an operation past its commit point is rolled forward by the same replay: the release
//     phase of its batch opens when no copy of the batch is still unfinished, exactly as
//     before the crash;
//   - an asset in the inbox without a store operation (an import that died between the asset
//     row and Store) gets one;
//   - a promote or demote between `local` and `verify` gets its local copy pinned again, so it
//     cannot be evicted before the operation's turn;
//   - a batch whose operations have all ended but that was never closed is closed.
//
// Leftover `.part-<op>` files are removed by the operation that owns them when its `put` step
// replays.
func (e *Engine) Recover(ctx context.Context) (Recovery, error) {
	var rec Recovery
	var live []Op
	var settle []int64
	pin := map[int64]cache.Key{}
	err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		rec = Recovery{}
		n, err := conn.ExecChanges("UPDATE ops SET state = 'queued', updated_at = ? WHERE state = 'running'", catalog.FormatTime(tx.Now()))
		if err != nil {
			return err
		}
		rec.Interrupted = int(n)

		rows := conn.Query(`SELECT a.id FROM assets a WHERE a.copy_of IS NULL AND a.tier = '' AND a.live_ops = 0 AND a.import_id IS NOT NULL
			AND NOT EXISTS (SELECT 1 FROM ops o WHERE o.asset_id = a.id AND o.kind = 'store' AND o.state = 'failed') ORDER BY a.id`)
		var need []int64
		for rows.Next() {
			need = append(need, rows.Int64(0))
		}
		if err := rows.Err(); err != nil {
			return err
		}
		for _, id := range need {
			if _, created, err := e.insertStore(tx, id, ""); err != nil {
				return err
			} else if created {
				rec.Stores++
			}
		}

		if live, err = queryOps(conn, "SELECT "+opCols+" FROM ops o WHERE o.state IN "+liveStatesSQL+" ORDER BY o.id"); err != nil {
			return err
		}
		rec.Live = len(live)
		batches := map[int64]bool{}
		clear(pin)
		for i := range live {
			op := &live[i]
			if op.BatchID != nil {
				batches[*op.BatchID] = true
			}
			if isTier(op.Kind) && (op.Step == StepMkdir || op.Step == StepPut || op.Step == StepVerify) {
				if a, err := loadAsset(conn, op.assetID()); err == nil {
					pin[op.ID] = originalKey(&a)
				}
			}
		}
		rec.Batches = len(batches)

		settle = settle[:0]
		rows = conn.Query(`SELECT b.id FROM batches b WHERE b.finished_at IS NULL
			AND NOT EXISTS (SELECT 1 FROM ops o WHERE o.batch_id = b.id AND o.state IN ` + liveStatesSQL + `)`)
		for rows.Next() {
			settle = append(settle, rows.Int64(0))
		}
		return rows.Err()
	})
	if err != nil {
		return rec, err
	}
	e.mu.Lock()
	e.index = liveIndex{ops: map[int64]*liveOp{}}
	e.needSync, e.maxSeen = true, 0
	for i := range live {
		e.index.put(&live[i])
		if live[i].State == StateRetrying && live[i].NextTryAt != nil {
			e.retryAt[live[i].ID] = *live[i].NextTryAt
		}
	}
	e.mu.Unlock()
	for id, key := range pin {
		if h, err := e.cache.Pin(cache.Originals, key); err == nil {
			e.mu.Lock()
			e.pins[id] = h
			e.mu.Unlock()
			rec.Repinned++
		}
	}
	for _, id := range settle {
		e.settleBatch(id)
	}
	e.mu.Lock()
	e.recovery = rec
	e.mu.Unlock()
	if rec.Interrupted+rec.Live+rec.Stores > 0 {
		e.logf("storage: recovery: %d operations resume (%d were in flight), %d store operations created, %d batches unfinished",
			rec.Live, rec.Interrupted, rec.Stores, rec.Batches)
	}
	return rec, nil
}

// Recovered returns what the recovery of the last Start found.
func (e *Engine) Recovered() Recovery {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.recovery
}

// checkIndex compares the live index with the catalog (tests).
func (e *Engine) checkIndex(ctx context.Context) (missing, stale []int64, err error) {
	var live []Op
	err = e.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		live, err = queryOps(conn, "SELECT "+opCols+" FROM ops o WHERE o.state IN "+liveStatesSQL+" ORDER BY o.id")
		return err
	})
	if err != nil {
		return nil, nil, err
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	seen := map[int64]bool{}
	for i := range live {
		seen[live[i].ID] = true
		l, ok := e.index.ops[live[i].ID]
		if !ok || l.step != live[i].Step || (l.state != live[i].State && !e.active[l.id]) {
			missing = append(missing, live[i].ID)
		}
	}
	for id := range e.index.ops {
		if !seen[id] {
			stale = append(stale, id)
		}
	}
	return missing, stale, nil
}
