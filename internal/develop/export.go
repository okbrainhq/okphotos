package develop

import (
	"bufio"
	"context"
	"errors"
	"io/fs"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"syscall"

	"okphotos/internal/cache"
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
	noGPU       bool
	reencode    bool // opt out of automatic camera JPEG extraction
	naming      *exportNaming
}

type exportStats struct {
	gpuTiles uint32
	copied   bool
}

type exportFailed struct {
	ID      int64  `json:"id"`
	Error   string `json:"error"`
	Message string `json:"message"`
}

// exportResult is the job result of API.md 6.6.
type exportResult struct {
	ElapsedMS      int64          `json:"elapsed_ms"`
	GPURequested   bool           `json:"gpu_requested"`
	GPUAccelerated int            `json:"gpu_accelerated"`
	Copied         int            `json:"copied"`
	Dest           string         `json:"dest"`
	Exported       int            `json:"exported"`
	Skipped        []pasteSkipped `json:"skipped"`
	Failed         []exportFailed `json:"failed"`
	Files          []string       `json:"files"`
}

// Probe only on demand: ordinary status requests should not initialize CUDA.
func (m *Module) handleExportGPU(w http.ResponseWriter, _ *http.Request, _ server.Params) {
	server.WriteJSON(w, http.StatusOK, map[string]bool{"available": imaging.ExportGPUAvailable()})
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
		IDs         []int64          `json:"ids"`
		Filter      *string          `json:"filter"`
		Dest        *string          `json:"dest"`
		Format      *string          `json:"format"`
		Quality     *int             `json:"quality"`
		Subsampling *string          `json:"subsampling"`
		LongEdge    *int             `json:"long_edge"`
		Colorspace  *string          `json:"colorspace"`
		Sharpen     *string          `json:"sharpen"`
		Metadata    *string          `json:"metadata"`
		OnConflict  *string          `json:"on_conflict"`
		GPU         *bool            `json:"gpu"`
		Reencode    bool             `json:"reencode"`
		Naming      *exportNamingReq `json:"naming"`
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
	o.reencode = req.Reencode
	o.noGPU = req.GPU != nil && !*req.GPU
	if herr == nil && req.Naming != nil {
		o.naming, herr = parseExportNaming(req.Naming, o.ext)
	}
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
	if dest == nil || hasControlOrNUL(*dest) || !filepath.IsAbs(*dest) {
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

// Print sharpening (API.md 6.6, sharpen "print"): the edit's sharpening, stronger and wider,
// because ink on paper softens what a screen shows crisply.
const (
	printAmount = 1.5 // times the edit's amount, at most 150
	printRadius = 1.5 // times the edit's radius, at most 3 output pixels
)

// renderExport runs only on the ordered consumer. The source is already open.
func (m *Module) renderExport(ctx context.Context, src *sourceEntry, params []byte, o exportOpts, tmp *os.File, stats *exportStats) error {
	doc := params
	if doc == nil {
		doc = src.defaults
	}
	p, err := imaging.ParseParams(doc)
	if err != nil {
		return err
	}
	if o.sharpen == "print" {
		amount, radius := p.Sharpen()
		p.SetSharpen(amount*printAmount, radius*printRadius)
	}
	bw := bufio.NewWriterSize(tmp, 1<<20)
	eo := imaging.ExportOptions{NoGPU: o.noGPU, GPUTiles: &stats.gpuTiles,
		Format: o.format, MaxWidth: o.longEdge, MaxHeight: o.longEdge, Quality: o.quality,
		Subsampling: o.subsampling, NoEXIF: o.metadata == "none", NoGPS: o.metadata == "no_gps", NoSharpen: o.sharpen == "none"}
	if err = m.pool.acquire(ctx); err != nil {
		return err
	}
	defer m.pool.release()
	if err := ctx.Err(); err != nil {
		return err
	}
	// Only an absent edit means untouched. In particular, {"v":1} is an explicit
	// RAW colour edit. Never bypass privacy, resize, crop or orientation requests.
	if params == nil && p.LensFlags() == imaging.CameraJPEG && !o.reencode &&
		o.format == imaging.ExportJPEG && o.longEdge == 0 && o.metadata == "all" && o.sharpen != "print" &&
		src.info.Orientation == 1 && p.Geometry() == (imaging.Geometry{CropW: 1, CropH: 1}) {
		var jpeg []byte
		jpeg, err = src.img.EmbeddedPreview()
		if err == nil {
			_, err = bw.Write(jpeg)
			stats.copied = true
		}
	} else {
		err = src.img.Export(ctx, p, eo, bw)
	}
	if err != nil {
		return err
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	return bw.Flush()
}

// exportErrorCode maps a per-asset failure to an API code and message (API.md 11).
func exportErrorCode(err error) (string, string) {
	var ro *RootOfflineError
	var nf *catalog.NotFoundError
	var ce *imaging.Error
	var ne *exportNameError
	switch {
	case errors.As(err, &ne):
		return "bad_params", ne.msg
	case errors.As(err, &ro):
		return "root_offline", ro.Error()
	case errors.As(err, &nf):
		return "asset_not_found", "the asset no longer exists"
	case errors.Is(err, errCacheFull), errors.Is(err, cache.ErrNoRoom):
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
	var le *os.LinkError
	if errors.As(err, &pe) || errors.As(err, &le) {
		return "io_error", err.Error()
	}
	return "internal_error", err.Error()
}
