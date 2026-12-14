package ingest

import (
	"context"
	"errors"
	"image"
	"path/filepath"
	"runtime"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/events"
)

// Storer hands a freshly imported asset to the store operation (STORAGE.md 8.1), which copies
// the inbox file to the working root and then adopts it into the cache. WP-B4
// (internal/storage) implements it; WP-C4 wires it. This package never imports
// internal/storage.
//
// Store is called once the asset row exists (tier ”, local_state 'inbox') and its inbox copy is
// complete, fsynced and hash-verified at inboxPath (STATE/inbox/<import_id>/<sha>.<ext>). It
// should return as soon as the operation is durably queued (an ops row); it need not wait for the
// copy to the root. From then on the inbox file belongs to the store operation: import never
// touches it again.
//
// Store MUST be idempotent per asset id: after a crash between Store returning and import
// recording the hand-off, the resumed import calls it again for the same asset and path. An
// error leaves the hand-off pending; the import retries it on its next run and is not marked
// done until every hand-off succeeded.
type Storer interface {
	Store(ctx context.Context, assetID int64, inboxPath string) error
}

// StorerFunc adapts a function to Storer.
type StorerFunc func(ctx context.Context, assetID int64, inboxPath string) error

// Store calls f.
func (f StorerFunc) Store(ctx context.Context, assetID int64, inboxPath string) error {
	return f(ctx, assetID, inboxPath)
}

// Progress is the part of a running job that import reports to. *jobs.Task implements it.
type Progress interface {
	ID() string
	SetUnit(unit string)
	Progress(done, total int64, message string)
	Infof(format string, args ...any)
	Warnf(format string, args ...any)
}

type nopProgress struct{}

func (nopProgress) ID() string                    { return "" }
func (nopProgress) SetUnit(string)                {}
func (nopProgress) Progress(int64, int64, string) {}
func (nopProgress) Infof(string, ...any)          {}
func (nopProgress) Warnf(string, ...any)          {}

// RenderFunc renders an upright preview of a RAW file in the inbox, with a long edge of at most
// maxEdge pixels. It is the hook for rendered previews (WP-A4): see Config.Render.
type RenderFunc func(ctx context.Context, inboxPath string, meta *Meta, maxEdge int) (*image.RGBA, error)

// Config configures an Ingester.
type Config struct {
	Catalog  *catalog.Catalog // required
	Cache    *cache.Cache     // required: thumbnails, previews, embedded JPEGs
	StateDir string           // required: the inbox is StateDir/inbox
	// CacheDir is refused as a source and skipped by scans; default Cache.Dir().
	CacheDir string
	// Roots are the configured storage roots: a source inside the backup root is refused, one
	// inside a tier root is reported (InRoot), and roots below a source are skipped.
	Roots map[fsx.Role]fsx.RootPath
	// Ctl is the path of okphotoctl, which runs the first decode of each RAW/TIFF file in a
	// child process. Empty: those files import without metadata and preview.
	Ctl string
	// DecodeTimeout bounds each child run (default 60 s).
	DecodeTimeout time.Duration
	// Storer receives each new asset (required for Run).
	Storer Storer
	// Events receives import, assets and folders events (default events.Discard).
	Events events.Publisher
	// InboxMinFree is the inbox high-water mark, as the free space to leave on the STATE file
	// system (STORAGE.md 6; 20 GB fallback if unset). Copying pauses while a file would cross it, and
	// resumes as store operations drain the inbox.
	InboxMinFree int64
	// FreeBytes measures free space (default cache.FreeBytes); tests replace it.
	FreeBytes func(path string) (int64, error)
	// PollInterval is how often a paused import re-checks the inbox (default 150 ms).
	PollInterval time.Duration
	// Workers decode and thumbnail files in parallel (default up to 4, or 6 on fast OKDisk hosts).
	Workers int
	// ScanWorkers hash and probe files during a scan (same default as Workers).
	ScanWorkers int
	// Encoder encodes thumbnails and previews (default EncodeC, the core's encoder).
	Encoder Encoder
	// Render: WP-A4 HOOK; the daemon sets CtlRender (render.go) since WP-A4. When set, a RAW whose embedded JPEG
	// is missing or smaller than PreviewSize on its long edge (the RX100 VII embeds only
	// 1616 x 1080) gets its preview and thumbnail rendered by this function instead. It should
	// itself run the decode out of process (okphotoctl render) until the decoder has been fuzzed
	// for long enough. A failure falls back to the embedded JPEG.
	Render RenderFunc
	// TempDir, when set, returns the active runtime temporary directory for transient scratch
	// files (scan thumbnail extraction, describe staging). Empty falls back to existing defaults.
	TempDir func() string
	// OnCommitted, when set, is called after an imported asset commits to the catalog (and for
	// already-inserted assets when an interrupted import resumes). Must not block.
	OnCommitted func(assetID int64)
}

// DefaultInboxMinFree is the default high-water mark: leave 20 GB free.
const DefaultInboxMinFree = 20_000_000_000

// Ingester runs scans and imports. It is safe for concurrent use; at most one import should run
// at a time (the import job kind is exclusive, API.md 1.8).
type Ingester struct {
	cfg         Config
	cat         *catalog.Catalog
	ctl         ctl
	thumbSlots  chan struct{}
	renderSlots chan struct{}
}

// New checks the configuration and returns an Ingester.
func New(cfg Config) (*Ingester, error) {
	if cfg.Catalog == nil || cfg.Cache == nil || cfg.StateDir == "" {
		return nil, errors.New("ingest: Config needs Catalog, Cache and StateDir")
	}
	if cfg.CacheDir == "" {
		cfg.CacheDir = cfg.Cache.Dir()
	}
	cfg.StateDir = filepath.Clean(cfg.StateDir)
	if cfg.DecodeTimeout <= 0 {
		cfg.DecodeTimeout = 60 * time.Second
	}
	if cfg.Events == nil {
		cfg.Events = events.Discard
	}
	if cfg.InboxMinFree <= 0 {
		cfg.InboxMinFree = DefaultInboxMinFree
	}
	if cfg.FreeBytes == nil {
		cfg.FreeBytes = cache.FreeBytes
	}
	if cfg.PollInterval <= 0 {
		cfg.PollInterval = 150 * time.Millisecond
	}
	// Leave headroom for the UI, the catalog and storage. Heavy RAW renders
	// fan out inside the child, unlike the single-file metadata probe.
	cpus := runtime.GOMAXPROCS(0)
	workers := min(4, cpus)
	if cfg.Roots[fsx.RoleWorking].IsOKDisk() && cpus >= 8 {
		workers = min(6, cpus-3)
	}
	if cfg.Workers <= 0 {
		cfg.Workers = workers
	}
	if cfg.ScanWorkers <= 0 {
		cfg.ScanWorkers = workers
	}
	if cfg.Encoder == nil {
		cfg.Encoder = EncodeC
	}
	return &Ingester{cfg: cfg, cat: cfg.Catalog, thumbSlots: make(chan struct{}, min(3, cfg.ScanWorkers)), renderSlots: make(chan struct{}, min(2, cfg.Workers)), ctl: ctl{path: cfg.Ctl, timeout: cfg.DecodeTimeout}}, nil
}

// InboxDir is STATE/inbox.
func (in *Ingester) InboxDir() string { return filepath.Join(in.cfg.StateDir, "inbox") }

// tempDir returns the active runtime temp directory, or fallback when none is configured.
func (in *Ingester) tempDir(fallback string) string {
	if in.cfg.TempDir != nil {
		if d := in.cfg.TempDir(); d != "" {
			return d
		}
	}
	return fallback
}

// InboxPath is the inbox file of an asset: STATE/inbox/<import_id>/<sha>.<ext> (STORAGE.md 4).
// ext is the original's extension in any case, with or without the dot.
func (in *Ingester) InboxPath(importID string, sha [32]byte, name string) string {
	return filepath.Join(in.InboxDir(), importID, shaHex(sha)+"."+inboxExt(name))
}

// Space is the `space` object of a scan: free space for the inbox and whether the files to
// import fit at once (they import anyway, paced by the high-water mark).
type Space struct {
	InboxFree    int64 `json:"inbox_free"`
	InboxMinFree int64 `json:"inbox_min_free"`
	Fits         bool  `json:"fits"`
}

// Space reports the inbox space for a scan of toImport bytes.
func (in *Ingester) Space(toImport int64) (Space, error) {
	free, err := in.cfg.FreeBytes(in.cfg.StateDir)
	if err != nil {
		return Space{}, err
	}
	return Space{InboxFree: free, InboxMinFree: in.cfg.InboxMinFree, Fits: free-toImport >= in.cfg.InboxMinFree}, nil
}

// testHook is called at the named points of an import (kill points for the crash tests).
var testHook func(point string, idx int)

func hook(point string, idx int) {
	if testHook != nil {
		testHook(point, idx)
	}
}

// Only bound the expensive full RAW render; keep ordinary preview decoding independent.
func (in *Ingester) renderPreview(ctx context.Context, path string, meta *Meta) (*image.RGBA, error) {
	select {
	case in.renderSlots <- struct{}{}:
		defer func() { <-in.renderSlots }()
	case <-ctx.Done():
		return nil, ctx.Err()
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	return in.cfg.Render(ctx, path, meta, PreviewSize)
}
