package develop

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"io/fs"
	"math"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"strings"
	"syscall"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/sqlite"
)

// MaxExportIDs is the largest ids list of POST /api/export (API.md 6.6).
const MaxExportIDs = 50000

// exportOpts are the validated options of one export.
type exportOpts struct {
	dest        string
	format      imaging.ExportFormat
	ext         string
	quality     int
	subsampling imaging.Subsampling
	longEdge    int
	sharpen     string // none, screen, print
	metadata    string // all, no_gps, none
	onConflict  string // suffix, skip, replace
}

type exportFailed struct {
	ID      int64  `json:"id"`
	Error   string `json:"error"`
	Message string `json:"message"`
}

// exportResult is the job result of API.md 6.6.
type exportResult struct {
	Dest     string         `json:"dest"`
	Exported int            `json:"exported"`
	Skipped  []pasteSkipped `json:"skipped"`
	Failed   []exportFailed `json:"failed"`
	Files    []string       `json:"files"`
}

func oneOf(param string, v *string, def string, allowed ...string) (string, *server.HTTPError) {
	if v == nil {
		return def, nil
	}
	for _, a := range allowed {
		if *v == a {
			return a, nil
		}
	}
	return "", server.BadRequest(param, param+" must be one of "+strings.Join(allowed, ", "))
}

// POST /api/export → 202 {"job_id"}
func (m *Module) handleExport(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		IDs         []int64 `json:"ids"`
		Filter      *string `json:"filter"`
		Dest        *string `json:"dest"`
		Format      *string `json:"format"`
		Quality     *int    `json:"quality"`
		Subsampling *string `json:"subsampling"`
		LongEdge    *int    `json:"long_edge"`
		Colorspace  *string `json:"colorspace"`
		Sharpen     *string `json:"sharpen"`
		Metadata    *string `json:"metadata"`
		OnConflict  *string `json:"on_conflict"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if (req.IDs == nil) == (req.Filter == nil) {
		server.WriteError(w, server.BadRequest("ids", "give exactly one of ids and filter"))
		return
	}
	if req.IDs != nil && (len(req.IDs) < 1 || len(req.IDs) > MaxExportIDs) {
		server.WriteError(w, server.BadRequest("ids", "ids must list 1 to 50000 asset ids"))
		return
	}
	o, herr := m.exportOptions(req.Dest, req.Format, req.Quality, req.Subsampling, req.LongEdge, req.Colorspace,
		req.Sharpen, req.Metadata, req.OnConflict)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var filter *catalog.Filter
	if req.Filter != nil {
		f, err := catalog.ParseFilterString(*req.Filter)
		var fe *catalog.FilterError
		if errors.As(err, &fe) {
			server.WriteError(w, server.NewError(http.StatusBadRequest, "bad_filter", fe.Message).With("param", fe.Param))
			return
		}
		if err != nil {
			server.WriteError(w, server.NewError(http.StatusBadRequest, "bad_filter", err.Error()).With("param", "filter"))
			return
		}
		filter = f
	}
	ctx := r.Context()
	ids := dedupe(req.IDs)
	var missing []int64
	err := m.useCatalog(func(cat *catalog.Catalog) error {
		if filter != nil {
			list, err := cat.AssetIDs(ctx, filter)
			ids = list.IDs
			return err
		}
		var err error
		missing, err = missingAssets(ctx, cat, ids)
		return err
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	} else if len(missing) > 0 {
		server.WriteError(w, errAssetNotFound(missing))
		return
	}
	if herr := makeDest(o.dest, m.opts.ExportDirMode); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if m.jobs == nil {
		server.WriteError(w, errUnavailable("export jobs are not available"))
		return
	}
	job, herr := m.jobs.StartJob(jobs.KindExport, func(ctx context.Context, t *jobs.Task) (any, error) {
		return m.runExport(ctx, t, ids, o)
	})
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

func dedupe(ids []int64) []int64 {
	seen := make(map[int64]bool, len(ids))
	out := make([]int64, 0, len(ids))
	for _, id := range ids {
		if !seen[id] {
			seen[id] = true
			out = append(out, id)
		}
	}
	return out
}

func missingAssets(ctx context.Context, cat *catalog.Catalog, ids []int64) ([]int64, error) {
	found := make(map[int64]bool, len(ids))
	err := cat.View(ctx, func(conn *sqlite.Conn) error {
		for i := 0; i < len(ids); i += 500 {
			chunk := ids[i:min(i+500, len(ids))]
			args := make([]any, len(chunk))
			for j, id := range chunk {
				args[j] = id
			}
			rows := conn.Query("SELECT id FROM assets WHERE id IN (?"+strings.Repeat(",?", len(chunk)-1)+")", args...)
			for rows.Next() {
				found[rows.Int64(0)] = true
			}
			if err := rows.Err(); err != nil {
				return err
			}
		}
		return nil
	})
	var missing []int64
	for _, id := range ids {
		if !found[id] {
			missing = append(missing, id)
		}
	}
	return missing, err
}

func (m *Module) exportOptions(dest, format *string, quality *int, subsampling *string, longEdge *int,
	colorspace, sharpen, metadata, onConflict *string) (exportOpts, *server.HTTPError) {
	var o exportOpts
	if dest == nil || !filepath.IsAbs(*dest) {
		return o, server.BadRequest("dest", "dest must be an absolute path")
	}
	o.dest = filepath.Clean(*dest)
	for _, dir := range m.exclude() {
		if within(o.dest, dir) {
			return o, server.BadRequest("dest", "dest must not be inside a storage root, the state or the cache directory")
		}
	}
	f, herr := oneOf("format", format, "jpeg", "jpeg", "tiff8", "tiff16")
	if herr != nil {
		return o, herr
	}
	o.format, o.ext = map[string]imaging.ExportFormat{"jpeg": imaging.ExportJPEG, "tiff8": imaging.ExportTIFF8,
		"tiff16": imaging.ExportTIFF16}[f], map[string]string{"jpeg": ".jpg", "tiff8": ".tif", "tiff16": ".tif"}[f]
	o.quality = 90
	if quality != nil {
		if *quality < 1 || *quality > 100 {
			return o, server.BadRequest("quality", "quality must be from 1 to 100")
		}
		o.quality = *quality
	}
	ss, herr := oneOf("subsampling", subsampling, "420", "444", "420")
	if herr != nil {
		return o, herr
	}
	o.subsampling = imaging.Subsampling420
	if ss == "444" {
		o.subsampling = imaging.Subsampling444
	}
	if longEdge != nil {
		if *longEdge != 0 && (*longEdge < 16 || *longEdge > 65535) {
			return o, server.BadRequest("long_edge", "long_edge must be 0 or from 16 to 65535")
		}
		o.longEdge = *longEdge
	}
	if _, herr := oneOf("colorspace", colorspace, "srgb", "srgb"); herr != nil {
		return o, herr
	}
	if o.sharpen, herr = oneOf("sharpen", sharpen, "screen", "none", "screen", "print"); herr != nil {
		return o, herr
	}
	if o.metadata, herr = oneOf("metadata", metadata, "all", "all", "no_gps", "none"); herr != nil {
		return o, herr
	}
	if o.onConflict, herr = oneOf("on_conflict", onConflict, "suffix", "suffix", "skip", "replace"); herr != nil {
		return o, herr
	}
	return o, nil
}

// within reports whether p is dir or below it, comparing real paths where they exist.
func within(p, dir string) bool {
	real := func(s string) string {
		s = filepath.Clean(s)
		// Resolve the longest existing prefix, so a dest that does not exist yet still compares.
		rest := ""
		for cur := s; ; {
			if r, err := filepath.EvalSymlinks(cur); err == nil {
				return filepath.Join(r, rest)
			}
			parent := filepath.Dir(cur)
			if parent == cur {
				return s
			}
			rest = filepath.Join(filepath.Base(cur), rest)
			cur = parent
		}
	}
	rp, rd := real(p), real(dir)
	rel, err := filepath.Rel(rd, rp)
	return err == nil && rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator))
}

// makeDest creates the output directory (API.md 6.6: 403 fs_denied, 400 fs_not_dir). With a
// dirMode, the folders it created (not the ones that existed) get that permission.
func makeDest(dest string, dirMode os.FileMode) *server.HTTPError {
	var created []string // innermost first
	if dirMode != 0 {
		for p := dest; ; p = filepath.Dir(p) {
			if _, err := os.Lstat(p); !errors.Is(err, fs.ErrNotExist) {
				break
			}
			created = append(created, p)
			if filepath.Dir(p) == p {
				break
			}
		}
	}
	err := os.MkdirAll(dest, 0o755)
	if err == nil {
		var st os.FileInfo
		if st, err = os.Stat(dest); err == nil && !st.IsDir() {
			err = syscall.ENOTDIR
		}
	}
	switch {
	case err == nil:
		for i := len(created) - 1; i >= 0; i-- {
			if cerr := os.Chmod(created[i], dirMode); cerr != nil {
				return server.NewError(http.StatusForbidden, "fs_denied", "cannot set the permission of "+created[i]+": "+cerr.Error())
			}
		}
		return nil
	case errors.Is(err, fs.ErrPermission):
		return server.NewError(http.StatusForbidden, "fs_denied", "cannot create or write "+dest)
	case errors.Is(err, syscall.ENOTDIR), errors.Is(err, fs.ErrExist):
		return server.NewError(http.StatusBadRequest, "fs_not_dir", dest+" is not a directory")
	}
	return server.NewError(http.StatusForbidden, "fs_denied", "cannot create "+dest+": "+err.Error())
}

// runExport is the export job: one asset after the other, progress per asset. Each asset and its
// edit are read in a short use of the catalog, never held across a render (a restore may swap
// the catalog while the job runs).
func (m *Module) runExport(ctx context.Context, t *jobs.Task, ids []int64, o exportOpts) (any, error) {
	t.SetUnit(jobs.UnitAssets)
	res := &exportResult{Dest: o.dest, Skipped: []pasteSkipped{}, Failed: []exportFailed{}, Files: []string{}}
	total := int64(len(ids))
	t.Infof("export of %d assets to %s", total, o.dest)
	warned := false
	for i, id := range ids {
		if err := ctx.Err(); err != nil {
			return res, err
		}
		var a catalog.Asset
		var edit catalog.Edit
		err := m.useCatalog(func(cat *catalog.Catalog) error {
			var err error
			if a, err = cat.Asset(ctx, id); err != nil {
				return err
			}
			edit, err = cat.GetEdit(ctx, id)
			return err
		})
		if err != nil {
			if ctx.Err() != nil {
				return res, ctx.Err()
			}
			code, msg := exportErrorCode(err)
			res.Failed = append(res.Failed, exportFailed{id, code, msg})
			t.Progress(int64(i+1), total, "")
			continue
		}
		t.Progress(int64(i), total, a.Name)
		if a.DevelopReason != "" {
			res.Skipped = append(res.Skipped, pasteSkipped{id, "unsupported_file"})
			t.Progress(int64(i+1), total, a.Name)
			continue
		}
		name, skip := outputName(o, a.Name)
		if skip {
			res.Skipped = append(res.Skipped, pasteSkipped{id, "dest_exists"})
			t.Progress(int64(i+1), total, a.Name)
			continue
		}
		fallback, err := m.exportOne(ctx, &a, edit.Params, o, name)
		if fallback && !warned {
			warned = true
			t.Warnf("the C core has no exporter yet (WP-A8b): JPEG files are rendered without ICC profile, EXIF or output sharpening")
		}
		if err != nil {
			if ctx.Err() != nil {
				return res, ctx.Err()
			}
			code, msg := exportErrorCode(err)
			t.Errorf("%s (asset %d): %s", a.Name, id, msg)
			res.Failed = append(res.Failed, exportFailed{id, code, msg})
		} else {
			res.Exported++
			if len(res.Files) < 1000 {
				res.Files = append(res.Files, name)
			}
		}
		t.Progress(int64(i+1), total, a.Name)
	}
	t.Infof("exported %d, skipped %d, failed %d", res.Exported, len(res.Skipped), len(res.Failed))
	return res, nil
}

// outputName is the asset name with the format's extension, made unique under on_conflict
// suffix; skip reports an existing file under on_conflict skip.
func outputName(o exportOpts, assetName string) (name string, skip bool) {
	stem := strings.TrimSuffix(assetName, path.Ext(assetName))
	name = stem + o.ext
	exists := func(n string) bool {
		_, err := os.Lstat(filepath.Join(o.dest, n))
		return err == nil
	}
	if !exists(name) {
		return name, false
	}
	switch o.onConflict {
	case "skip":
		return name, true
	case "replace":
		return name, false
	}
	for i := 2; ; i++ {
		n := fmt.Sprintf("%s-%d%s", stem, i, o.ext)
		if !exists(n) {
			return n, false
		}
	}
}

// exportOne writes one file: to a hidden temporary name in dest, then renamed into place.
// fallback reports that the core's exporter was missing and the render path was used.
func (m *Module) exportOne(ctx context.Context, a *catalog.Asset, params []byte, o exportOpts, name string) (fallback bool, err error) {
	src := m.sources.get(m.opts.Source.Key(a), func(ctx context.Context) (Original, error) {
		return m.opts.Source.Acquire(ctx, a)
	})
	defer m.sources.release(src)
	if err := src.wait(ctx); err != nil {
		return false, err
	}
	doc := params
	if doc == nil {
		doc = src.defaults
	}
	p, err := imaging.ParseParams(doc)
	if err != nil {
		return false, err
	}
	tmp, err := os.CreateTemp(o.dest, ".okp-export-*.part")
	if err != nil {
		return false, err
	}
	defer func() {
		if err != nil {
			tmp.Close()
			os.Remove(tmp.Name())
		}
	}()
	bw := bufio.NewWriterSize(tmp, 1<<20)
	eo := imaging.ExportOptions{Format: o.format, MaxWidth: o.longEdge, MaxHeight: o.longEdge, Quality: o.quality,
		Subsampling: o.subsampling, NoEXIF: o.metadata == "none", NoGPS: o.metadata == "no_gps", NoSharpen: o.sharpen == "none"}
	if err = m.pool.acquire(ctx); err != nil {
		return false, err
	}
	err = src.img.Export(ctx, p, eo, bw)
	if errors.Is(err, imaging.ErrNotImplemented) && o.format == imaging.ExportJPEG {
		fallback = true
		if serr := tmp.Truncate(0); serr != nil {
			err = serr
		} else if _, serr := tmp.Seek(0, 0); serr == nil {
			bw.Reset(tmp)
			err = m.exportByRender(ctx, src, p, o, bw)
		}
	}
	m.pool.release()
	if err != nil {
		return fallback, err
	}
	if err = bw.Flush(); err != nil {
		return fallback, err
	}
	if mode := m.opts.ExportFileMode; mode != 0 {
		if err = tmp.Chmod(mode); err != nil {
			return fallback, err
		}
	}
	if err = tmp.Close(); err != nil {
		return fallback, err
	}
	if err = os.Rename(tmp.Name(), filepath.Join(o.dest, name)); err != nil {
		os.Remove(tmp.Name())
		return fallback, err
	}
	return fallback, nil
}

// exportByRender is the JPEG export while okp_export is a stub (WP-A8b): the developed image
// at full size (or fitted inside long_edge), rendered from the coarsest base that covers it
// and encoded with okp_jpeg_encode. No ICC profile, EXIF or output sharpening.
func (m *Module) exportByRender(ctx context.Context, src *sourceEntry, p *imaging.Params, o exportOpts, w *bufio.Writer) error {
	info := src.info
	dw, dh := imaging.DevelopedSize(info.Width, info.Height, info.Orientation, p.Geometry(), false)
	outW, outH := dw, dh
	if o.longEdge > 0 && max(dw, dh) > o.longEdge {
		f := float64(o.longEdge) / float64(max(dw, dh))
		outW, outH = max(int(math.Round(float64(dw)*f)), 1), max(int(math.Round(float64(dh)*f)), 1)
	}
	if outW > imaging.MaxOutDim || outH > imaging.MaxOutDim {
		return &imaging.Error{Code: imaging.CodeLimit, Msg: fmt.Sprintf("%dx%d is larger than the renderer's %d pixel limit", outW, outH, imaging.MaxOutDim)}
	}
	scale := 1
	for _, sc := range []int{8, 4, 2} {
		if dw/sc >= outW && dh/sc >= outH {
			scale = sc
			break
		}
	}
	base, err := src.img.Build(ctx, scale, p.LensFlags())
	if err != nil {
		return err
	}
	defer base.Close()
	px, err := base.RenderPixels(ctx, p, imaging.FullView(outW, outH), imaging.RGB8)
	if err != nil {
		return err
	}
	defer px.Free()
	return px.EncodeJPEG(ctx, imaging.JPEGOptions{Quality: o.quality, Subsampling: o.subsampling}, w)
}

// exportErrorCode maps a per-asset failure to an API code and message (API.md 11).
func exportErrorCode(err error) (string, string) {
	var ro *RootOfflineError
	var nf *catalog.NotFoundError
	var ce *imaging.Error
	switch {
	case errors.As(err, &ro):
		return "root_offline", ro.Error()
	case errors.As(err, &nf):
		return "asset_not_found", "the asset no longer exists"
	case errors.Is(err, errCacheFull):
		return "unavailable", err.Error()
	case errors.Is(err, syscall.ENOSPC):
		return "no_space", "no space left on the destination"
	case errors.As(err, &ce):
		switch ce.Code {
		case imaging.CodeNotImplemented:
			return "not_implemented", ce.Msg
		case imaging.CodeIO:
			return "io_error", ce.Msg
		case imaging.CodeNoMem, imaging.CodeLimit:
			return "unavailable", ce.Msg
		case imaging.CodeParams:
			return "bad_params", ce.Msg
		}
		return "decode_failed", ce.Msg
	}
	var pe *fs.PathError
	if errors.As(err, &pe) {
		return "io_error", pe.Error()
	}
	return "internal_error", err.Error()
}
