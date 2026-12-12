package develop

import (
	"context"
	"fmt"
	"io"
	"os"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/ingest"
)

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
		if edit.EditRev != key.Rev {
			return fmt.Errorf("edit changed during rendition lookup")
		}
		return m.withOriginal(ctx, &a, func(src *sourceEntry) error {
			doc := edit.Params
			if doc == nil {
				doc = src.defaults // reset, unlike an explicit RAW colour edit
			}
			p, err := imaging.ParseParams(doc)
			if err != nil {
				return err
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
	})
}

// JPEG originals are not developable. Regenerate them the same way as at import.
func (r Renditions) jpeg(ctx context.Context, a catalog.Asset, kind cache.Kind, w io.Writer) error {
	orig, err := r.Module.opts.Source.Acquire(ctx, &a)
	if err != nil {
		return err
	}
	defer orig.release()
	f, err := os.Open(orig.Path)
	if err != nil {
		return err
	}
	defer f.Close()
	if err := r.Module.pool.acquire(ctx); err != nil {
		return err
	}
	defer r.Module.pool.release()
	images, err := ingest.MakeRenditions(f, a.Orientation, nil)
	if err != nil {
		return err
	}
	data := images.Preview
	if kind == cache.Thumbs {
		data = images.Thumb
	}
	_, err = w.Write(data)
	return err
}

// Embedded restores the camera JPEG unchanged, independent of the current edit.
func (r Renditions) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	return r.Cache.GetOrFetch(ctx, cache.Embedded, cache.Key{SHA: a.SHA()}, func(ctx context.Context, w io.Writer) error {
		return r.Module.withOriginal(ctx, &a, func(src *sourceEntry) error {
			data, err := src.img.EmbeddedPreview()
			if err != nil {
				return err
			}
			_, err = w.Write(data)
			return err
		})
	})
}

func (m *Module) withOriginal(ctx context.Context, a *catalog.Asset, fn func(*sourceEntry) error) error {
	if err := m.pool.acquire(ctx); err != nil {
		return err
	}
	defer m.pool.release()
	src := m.sources.get(m.opts.Source.Key(a), func(ctx context.Context) (Original, error) {
		return m.opts.Source.Acquire(ctx, a)
	})
	defer m.sources.release(src)
	if err := src.wait(ctx); err != nil {
		return err
	}
	return fn(src)
}
