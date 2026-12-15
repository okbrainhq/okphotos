package develop

import (
	"bytes"
	"context"
	"fmt"
	"image/jpeg"
	"io"
	"os"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/ingest"
)

const maxEmbeddedRenditionBytes = 128 << 20

// Renditions fills library image cache misses without opening interactive sessions.
// GetOrFetch coalesces concurrent requests and publishes only complete JPEGs.
type Renditions struct {
	Module *Module
	Cache  *cache.Cache
}

// Render produces only the requested size at the asset's exact edit revision.
func (r Renditions) Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	key := cache.Key{SHA: a.SHA(), Rev: a.EditRev}
	return r.Cache.GetOrFetch(ctx, kind, key, func(ctx context.Context, w io.Writer) error {
		m := r.Module
		runCtx, done, err := m.beginWork(ctx)
		if err != nil {
			return err
		}
		defer done()
		err = r.render(runCtx, kind, a, key.Rev, w)
		if err != nil {
			if m.ctx.Err() != nil {
				return errModuleClosed
			}
			if ctx.Err() != nil {
				return ctx.Err()
			}
		}
		return err
	})
}

func (r Renditions) render(ctx context.Context, kind cache.Kind, a catalog.Asset, rev int64, w io.Writer) error {
	if a.Kind == "jpeg" {
		return r.jpeg(ctx, a, kind, w)
	}
	m := r.Module
	var edit catalog.Edit
	err := m.useCatalog(func(c *catalog.Catalog) error {
		var err error
		edit, err = c.GetEdit(ctx, a.ID)
		return err
	})
	if err != nil {
		return err
	}
	// A concurrent save must not put newer pixels under an immutable older URL.
	if edit.EditRev != rev {
		return fmt.Errorf("edit changed during rendition lookup")
	}
	// Match import (internal/ingest/run.go): only unedited RAWs at EditRev 0 may
	// regenerate thumbnails/previews from a full-size camera-embedded JPEG.
	useEmbedded := a.Kind == "raw" && a.DevelopReason != "tiff" && edit.EditRev == 0 && edit.Params == nil
	if useEmbedded {
		if wrote, err := r.tryCachedEmbedded(ctx, a, kind, w); err != nil || wrote {
			return err
		}
	}
	return m.withOriginal(ctx, &a, func(src *sourceEntry) error {
		var embedded []byte
		if useEmbedded {
			if data, err := src.img.EmbeddedPreview(); err == nil && embeddedSufficient(data, src.info.Developable()) {
				embedded = data
			}
		}
		if err := m.pool.acquire(ctx); err != nil {
			return err
		}
		defer m.pool.release()
		if err := ctx.Err(); err != nil {
			return context.Cause(ctx)
		}
		if len(embedded) > 0 {
			images, err := ingest.MakeRenditions(bytes.NewReader(embedded), src.info.Orientation, nil)
			if err == nil {
				if err := ctx.Err(); err != nil {
					return context.Cause(ctx)
				}
				return writeRendition(kind, images, w)
			}
			if !src.info.Developable() {
				return err
			}
		}
		doc := edit.Params
		if doc == nil {
			doc = src.defaults // reset, unlike an explicit RAW colour edit
		}
		p, err := imaging.ParseParams(doc)
		if err != nil {
			return err
		}
		if !src.info.Developable() && a.DevelopReason == "tiff" {
			edge, quality := ingest.PreviewSize, 90
			if kind == cache.Thumbs {
				edge, quality = ingest.ThumbSize, 85
			}
			return src.img.Export(ctx, p, imaging.ExportOptions{
				Format:    imaging.ExportJPEG,
				MaxWidth:  edge,
				MaxHeight: edge,
				Quality:   quality,
				NoEXIF:    true,
				NoSharpen: true,
			}, w)
		}
		info := src.info
		dw, dh := imaging.DevelopedSize(info.Width, info.Height, info.Orientation, p.Geometry(), false)
		width, height, quality := ingest.RenditionSize(dw, dh, kind == cache.Thumbs)
		scale := 1
		for scale < 8 && max(dw, dh)/(2*scale) >= max(width, height) {
			scale *= 2
		}
		// A library scroll may touch thousands of originals. A session base
		// pins its source and may schedule a proxy; keep this one transient.
		base, err := src.img.Build(ctx, scale, p.LensFlags())
		if err != nil {
			return err
		}
		defer base.Close()
		pix, err := base.RenderPixels(ctx, p, imaging.FullView(width, height), imaging.RGBA8)
		if err != nil {
			return err
		}
		defer pix.Free()
		return pix.EncodeJPEG(ctx, imaging.JPEGOptions{Quality: quality}, w)
	})
}

func (r Renditions) tryCachedEmbedded(ctx context.Context, a catalog.Asset, kind cache.Kind, w io.Writer) (bool, error) {
	h, err := r.Cache.Get(cache.Embedded, cache.Key{SHA: a.FileSHA()})
	if err != nil {
		return false, nil
	}
	defer h.Release()
	if err := r.Module.pool.acquire(ctx); err != nil {
		return false, err
	}
	defer r.Module.pool.release()
	if err := ctx.Err(); err != nil {
		return false, context.Cause(ctx)
	}
	f, err := h.Open()
	if err != nil {
		return false, nil
	}
	data, err := readEmbeddedFile(f)
	f.Close()
	if err != nil || !embeddedSufficient(data, a.DevelopReason == "") {
		return false, nil
	}
	images, err := ingest.MakeRenditions(bytes.NewReader(data), a.Orientation, nil)
	if err != nil {
		return false, nil
	}
	if err := ctx.Err(); err != nil {
		return false, context.Cause(ctx)
	}
	if err := writeRendition(kind, images, w); err != nil {
		return true, err
	}
	return true, nil
}

func readEmbeddedFile(f *os.File) ([]byte, error) {
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() || st.Size() <= 0 || st.Size() > maxEmbeddedRenditionBytes {
		return nil, fmt.Errorf("invalid or oversized embedded JPEG")
	}
	data := make([]byte, st.Size())
	_, err = io.ReadFull(f, data)
	return data, err
}

func jpegDimensions(data []byte) (int, int, bool) {
	if info, err := imaging.ReadJPEGInfo(data); err == nil {
		return info.Width, info.Height, info.Width > 0 && info.Height > 0
	}
	cfg, err := jpeg.DecodeConfig(bytes.NewReader(data))
	if err != nil || cfg.Width <= 0 || cfg.Height <= 0 {
		return 0, 0, false
	}
	return cfg.Width, cfg.Height, true
}

func embeddedSufficient(data []byte, developable bool) bool {
	if len(data) == 0 || len(data) > maxEmbeddedRenditionBytes {
		return false
	}
	w, h, ok := jpegDimensions(data)
	if !ok {
		return false
	}
	if developable && max(w, h) < ingest.PreviewSize {
		return false
	}
	return true
}

func writeRendition(kind cache.Kind, images ingest.Renditions, w io.Writer) error {
	data := images.Preview
	if kind == cache.Thumbs {
		data = images.Thumb
	}
	_, err := w.Write(data)
	return err
}

// JPEG originals are not developable. Regenerate them the same way as at import.
func (r Renditions) jpeg(ctx context.Context, a catalog.Asset, kind cache.Kind, w io.Writer) error {
	m := r.Module
	if err := m.acquireRenditionSlot(ctx); err != nil {
		return err
	}
	defer m.releaseRenditionSlot()
	orig, err := m.opts.Source.Acquire(ctx, &a)
	if err != nil {
		return err
	}
	defer orig.release()
	f, err := os.Open(orig.Path)
	if err != nil {
		return err
	}
	defer f.Close()
	if err := m.pool.acquire(ctx); err != nil {
		return err
	}
	defer m.pool.release()
	if err := ctx.Err(); err != nil {
		return context.Cause(ctx)
	}
	images, err := ingest.MakeRenditions(f, a.Orientation, nil)
	if err != nil {
		return err
	}
	if err := ctx.Err(); err != nil {
		return context.Cause(ctx)
	}
	return writeRendition(kind, images, w)
}

// Embedded restores the camera JPEG unchanged, independent of the current edit.
func (r Renditions) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	return r.Cache.GetOrFetch(ctx, cache.Embedded, cache.Key{SHA: a.FileSHA()}, func(ctx context.Context, w io.Writer) error {
		m := r.Module
		runCtx, done, err := m.beginWork(ctx)
		if err != nil {
			return err
		}
		defer done()
		err = m.withOriginal(runCtx, &a, func(src *sourceEntry) error {
			data, err := src.img.EmbeddedPreview()
			if err != nil {
				return err
			}
			if err := runCtx.Err(); err != nil {
				return context.Cause(runCtx)
			}
			_, err = w.Write(data)
			return err
		})
		if err != nil {
			if m.ctx.Err() != nil {
				return errModuleClosed
			}
			if ctx.Err() != nil {
				return ctx.Err()
			}
		}
		return err
	})
}

func (m *Module) beginWork(ctx context.Context) (context.Context, func(), error) {
	if err := ctx.Err(); err != nil {
		return nil, nil, context.Cause(ctx)
	}
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return nil, nil, errModuleClosed
	}
	m.wg.Add(1)
	m.mu.Unlock()
	runCtx, cancel := context.WithCancelCause(ctx)
	stop := context.AfterFunc(m.ctx, func() { cancel(errModuleClosed) })
	return runCtx, func() {
		stop()
		cancel(nil)
		m.wg.Done()
	}, nil
}

func (m *Module) acquireRenditionSlot(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return context.Cause(ctx)
	}
	select {
	case m.renditionSlots <- struct{}{}:
		return nil
	case <-ctx.Done():
		return context.Cause(ctx)
	}
}

func (m *Module) releaseRenditionSlot() {
	<-m.renditionSlots
}

func (m *Module) withOriginal(ctx context.Context, a *catalog.Asset, fn func(*sourceEntry) error) error {
	if err := m.acquireRenditionSlot(ctx); err != nil {
		return err
	}
	defer m.releaseRenditionSlot()
	asset := *a
	src := m.sources.get(m.opts.Source.Key(&asset), func(ctx context.Context) (Original, error) {
		return m.opts.Source.Acquire(ctx, &asset)
	})
	defer m.sources.release(src)
	if err := src.wait(ctx); err != nil {
		return err
	}
	return fn(src)
}
