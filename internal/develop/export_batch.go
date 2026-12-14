package develop

import (
	"context"
	"errors"
	"os"
	"path"
	"runtime"
	"strings"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/jobs"
)

// An export holds at most the current original and one lookahead. Only the
// consumer runs the internally threaded core (including Metal) or writes files.
// Even a one-slot Develop pool can overlap acquisition with that slot's work.
type exportItem struct {
	asset  catalog.Asset
	params []byte
	name   string
	skip   string
	err    error
	owner  *sourceCache
	src    *sourceEntry
}

// Read each asset and edit in a short catalog visit: a restore may swap catalogs.
func (m *Module) readExport(ctx context.Context, id int64, o exportOpts, seq int) *exportItem {
	item := new(exportItem)
	item.err = m.useCatalog(func(cat *catalog.Catalog) error {
		a, err := cat.Asset(ctx, id)
		if err != nil {
			return err
		}
		item.asset = a
		edit, err := cat.GetEdit(ctx, id)
		item.params = edit.Params
		return err
	})
	if item.err == nil {
		if item.asset.DevelopReason != "" {
			item.skip = "unsupported_file"
		} else if o.naming != nil {
			name, err := o.naming.render(item.asset, seq, o.ext, o.dest)
			if err != nil {
				item.err = err
			} else {
				item.name = name
			}
		} else {
			name := strings.TrimSuffix(item.asset.Name, path.Ext(item.asset.Name)) + o.ext
			if err := validateExportFilename(name, o.dest); err != nil {
				item.err = err
			} else {
				item.name = name
			}
		}
	}
	return item
}

// Borrow an already open/opening Develop original, but start new opens in a
// job-owned cache. Cancelling this job must not cancel another session's open.
func (it *exportItem) start(ctx context.Context, local *sourceCache) {
	m := local.m
	key := m.opts.Source.Key(&it.asset)
	it.owner = m.sources
	it.src = m.sources.peek(key)
	if it.src == nil {
		it.owner = local
		it.src = local.get(key, func(context.Context) (Original, error) {
			if err := ctx.Err(); err != nil {
				return Original{}, err
			}
			return m.opts.Source.Acquire(ctx, &it.asset)
		})
	}
}

func (it *exportItem) release() {
	if it == nil || it.src == nil {
		return
	}
	if it.owner != it.owner.m.sources {
		// Join our own opens, including cancelled lookahead, before dropping pins.
		<-it.src.done
	}
	it.owner.release(it.src)
	it.src = nil
}

func (m *Module) runExport(ctx context.Context, t *jobs.Task, ids []int64, o exportOpts) (any, error) {
	start := time.Now()
	t.SetUnit(jobs.UnitAssets)
	res := &exportResult{
		Dest: o.dest, Skipped: []pasteSkipped{}, Failed: []exportFailed{}, Files: []string{},
		GPURequested: o.format == imaging.ExportJPEG && !o.noGPU,
	}
	defer func() { res.ElapsedMS = time.Since(start).Milliseconds() }()
	total := int64(len(ids))
	t.Infof("export of %d assets to %s", total, o.dest)
	ctx, cancel := context.WithCancel(ctx)
	stop := context.AfterFunc(m.ctx, cancel)
	local := newSourceCache(m)
	var cur, next *exportItem
	defer func() {
		stop()
		cancel()
		cur.release()
		next.release()
	}()
	if err := ctx.Err(); err != nil {
		return res, err
	}
	names, err := openExportNames(ctx, o.dest)
	if err != nil {
		return res, err
	}
	defer names.close()
	lookahead := runtime.GOMAXPROCS(0) > 1 && physicalMemory() >= 8<<30
	nextSeq := 1
	if o.naming != nil {
		nextSeq = o.naming.cfg.SeqStart
	}
	readNext := func(id int64) *exportItem {
		it := m.readExport(ctx, id, o, nextSeq)
		if it.err == nil && it.skip == "" && it.name != "" {
			nextSeq++
		}
		return it
	}
	for i, id := range ids {
		if err := ctx.Err(); err != nil {
			return res, err
		}
		if cur == nil {
			cur = readNext(id)
		}
		t.Progress(int64(i), total, cur.asset.Name)
		// Only decide a skip once every preceding item has been published or
		// failed. In particular a failed first image never reserves its name.
		if cur.name != "" && o.onConflict == "skip" && names.exists(cur.name) {
			cur.skip = "dest_exists"
		}
		if cur.name != "" && cur.skip == "" && cur.src == nil && ctx.Err() == nil {
			cur.start(ctx, local)
		}
		if lookahead && i+1 < len(ids) && ctx.Err() == nil {
			next = readNext(ids[i+1])
			deferSkip := o.onConflict == "skip" && (catalog.Fold(cur.name) == catalog.Fold(next.name) || names.exists(next.name))
			if next.name != "" && !deferSkip && ctx.Err() == nil {
				next.start(ctx, local)
			}
		}
		err := cur.err
		var stats exportStats
		var name string
		if cur.src != nil && cur.skip == "" {
			err = cur.src.wait(ctx)
			// A speculative pin may have crowded out this fetch, or this fetch
			// may itself have failed while the preceding asset was pinned.
			if lookahead && errors.Is(err, cache.ErrNoRoom) && ctx.Err() == nil {
				lookahead = false
				next.release()
				cur.release()
				cur.start(ctx, local)
				err = cur.src.wait(ctx)
			}
			if err == nil && ctx.Err() == nil {
				name, err = m.writeExport(ctx, cur, o, names, &stats)
				if err == nil && name == "" {
					cur.skip = "dest_exists"
				}
			}
		}
		if name == "" && ctx.Err() != nil {
			return res, ctx.Err()
		}
		// Once publication succeeds, count it even if cancellation raced the syscall.
		res.record(t, id, cur, name, stats, err)
		cur.release()
		t.Progress(int64(i+1), total, cur.asset.Name)
		cur, next = next, nil
	}
	t.Infof("exported %d, skipped %d, failed %d", res.Exported, len(res.Skipped), len(res.Failed))
	return res, ctx.Err()
}

func (res *exportResult) record(t *jobs.Task, id int64, cur *exportItem, name string, stats exportStats, err error) {
	switch {
	case err != nil:
		code, msg := exportErrorCode(err)
		t.Errorf("%s (asset %d): %s", cur.asset.Name, id, msg)
		res.Failed = append(res.Failed, exportFailed{id, code, msg})
	case cur.skip != "":
		res.Skipped = append(res.Skipped, pasteSkipped{id, cur.skip})
	default:
		res.Exported++
		if stats.gpuTiles > 0 {
			res.GPUAccelerated++
		}
		if stats.copied {
			res.Copied++
		}
		if len(res.Files) < 1000 {
			res.Files = append(res.Files, name)
		}
	}
}

func (m *Module) writeExport(ctx context.Context, it *exportItem, o exportOpts, names *exportNames, stats *exportStats) (string, error) {
	tmp, err := os.CreateTemp(o.dest, ".okp-export-*.part")
	if err != nil {
		return "", err
	}
	defer os.Remove(tmp.Name())
	defer func() {
		if tmp != nil {
			tmp.Close()
		}
	}()
	if err = m.renderExport(ctx, it.src, it.params, o, tmp, stats); err != nil {
		return "", err
	}
	if mode := m.opts.ExportFileMode; mode != 0 {
		if err = tmp.Chmod(mode); err != nil {
			return "", err
		}
	}
	part := tmp.Name()
	err = tmp.Close()
	tmp = nil
	if err != nil {
		return "", err
	}
	return names.publish(ctx, part, it.name, o)
}
