// Package ingest is the import pipeline (PLAN.md 6.14, WP-B5): a read-only scan of any
// directory, hashing, duplicate and collision handling, damaged-file detection, copy to the
// inbox with an inbox high-water mark, an out-of-process first decode, thumbnails and previews,
// the catalog insert, and the hand-off to the store operation. Contract: docs/STORAGE.md
// sections 4, 6, 8.6 and 13; docs/API.md section 7 (this package produces what those endpoints
// carry; WP-C4 writes the handlers).
//
// # API for WP-C4 (HTTP) and WP-D4 (UI)
//
//	in, _ := ingest.New(ingest.Config{Catalog, Cache, StateDir, Roots, Ctl, Storer, Events, InboxMinFree})
//
//	GET  /api/import/sources        in.Sources(ctx) → []Source (card, drive, home, recent)
//	POST /api/import/scan           in.CheckSource(src) for the 4xx errors (ErrNotAbsolute,
//	                                *SourceError wrapping fs.ErrNotExist / fs.ErrPermission,
//	                                ErrNotDir, ErrSourceInLocal → 409 source_in_state);
//	                                s, _ := in.NewScan(req); then in an import_scan job:
//	                                in.RunScan(ctx, s, req.Hash, task)
//	GET  /api/import/scan/{id}      sn := s.Snapshot(); sn.Summary() (counts, ignored, bytes,
//	                                folders); in.Space(toImport); s.InRoot
//	GET  …/scan/{id}/items          sn.Items: Index, Rel, Name, Size, MTime, Kind(), Status,
//	                                Damaged, DuplicateOf, DestName, Import, Preview
//	GET  /img/scan/{id}/{index}     in.ScanThumbnail(ctx, s, index) (ErrNoPreview → 404)
//	POST /api/import                id, err := in.Prepare(ctx, s, exclude) (ErrScanNotReady →
//	                                409 scan_not_ready; *catalog.ParamError "exclude" or
//	                                "dest_folder" → 400); then in an import job:
//	                                res, err := in.Run(ctx, id, task) → the job result
//	daemon start                    in.Pending(ctx): for each id, a new import job running Run
//	job cancel                      Run returns ctx.Err() and the import stays resumable;
//	                                in.Cancel(ctx, id, task) ends it for good (files not copied
//	                                yet are reported as excluded, files in the inbox are finished)
//	diagnostics                     in.Files(ctx, id), in.Result(ctx, id)
//
// The scan keeps no state outside the *Scan (C4 keeps scans for an hour). Run publishes `import`
// events (twice a second at most, through the hub's throttling), `assets` events with reason
// import (batched, at most 500 ids or one second), and `folders` events when folders are
// created. The job unit is files.
//
// # The Storer interface (WP-B4 implements, WP-C4 wires)
//
//	type Storer interface {
//		Store(ctx context.Context, assetID int64, inboxPath string) error
//	}
//
// Called once per asset after its catalog row exists, with the verified inbox copy
// STATE/inbox/<import_id>/<sha>.<ext>. It returns once the store operation is durably queued.
// It must be idempotent per asset (a crash between Store and the recording of the hand-off calls
// it again). From then on the inbox file belongs to the store operation, which removes it from
// the inbox when it adopts it into the cache (cache.Adopt); that is what drains the inbox and
// lets a paused import continue.
//
// # Scan
//
// A recursive walk; directories and files are opened O_RDONLY (Linux adds O_NOATIME when the
// owner allows it, so access times stay unchanged too) and files O_NOFOLLOW; nothing in the
// source is written, renamed, deleted or touched. The one exception to the access-time rule is
// the header probe of RAW and TIFF files: okphotoctl maps them read-only and may update their
// access time on a file system mounted with atime (not on a read-only mount). Names
// starting with '.' are ignored and counted; symlinks and special files are skipped; directories
// below the source that are a storage root, STATE or CACHE are skipped. Each file gets a Format
// by extension (raw, jpeg, tiff, heic, video, other). RAW and TIFF files get a header probe
// (okphotoctl meta in a child process) that detects truncation; a source inside a tier root is
// not probed. With HashAlways (or HashAuto below AutoHashLimit, 4 GB) every file is hashed and
// duplicates are found by content; otherwise the scan recognises files imported before by
// source path, size and mtime, and the import finds the remaining duplicates by the hash it
// takes while copying. Statuses follow the contract's precedence (empty → duplicate →
// truncated → collision → new); collision names get -2, -3, … before the extension; a RAW and a
// JPEG with the same final base name in the same destination folder are paired as a stack. Source
// names are cleaned into valid catalog names (control characters → '_', surrounding spaces
// trimmed). Files at the top of the source need a destination folder (Prepare refuses
// dest_folder "" for them: the catalog has no top-level files).
//
// # Resume design
//
// Prepare writes the plan in the catalog (migration 0002_ingest.sql: tables imports and
// import_files, one row per scanned file). Run advances each file through
// pending → copied → inserted → stored, each step recorded in the catalog transaction that
// records its result:
//
//   - copy: inbox/<id>/tmp/<idx>.part while hashing; fsync; the size and mtime must match the
//     scan (and the hash, when the scan took one); duplicates of the library or of an earlier
//     file of the import are recorded and the copy discarded; otherwise the row becomes
//     "copied" with the hash BEFORE the rename to inbox/<id>/<sha>.<ext> and the directory
//     fsync. So no inbox file ever exists without a row naming it.
//   - catalogue: first decode, renditions, then one transaction inserts the asset (and its
//     folders) and marks the row "inserted" with the asset id. A name taken since the plan gets
//     the next suffix; a hash already in the library makes the row a duplicate.
//   - hand-off: Storer.Store, then the row becomes "stored".
//
// On every Run: tmp/ is emptied; a "copied" row whose inbox file is missing (the kill came
// between the row and the rename) goes back to pending; any inbox file no copied, inserted or
// stored row names is removed. Then the files already in the inbox are finished first and the
// pending ones copied. A kill at any point therefore costs at most the copy in flight, never
// produces a second asset (the asset insert and the row update are one transaction, and the
// hash is unique), and leaves no orphan. Finally RAW+JPEG pairs are stacked (idempotent), and
// the import is marked done. A second import of the same directory finds every file a
// duplicate and copies nothing.
//
// # Back-pressure
//
// Before each copy, the copier checks that the STATE file system keeps InboxMinFree bytes free
// after the file (settings cache.inbox_min_free_bytes; 20 GB fallback if not configured). If not, it waits (the
// `import` event says inbox_paused) and re-checks every PollInterval as the store operations
// drain the inbox. When the inbox is empty and the file still does not fit, the file fails with
// no_space instead of waiting forever. One copier reads the source sequentially (cards and USB
// drives read best that way) with 4 MB read-ahead buffers, so the source read overlaps hashing
// and writing; a finisher goroutine makes each file durable and names it (fsync, row, rename,
// directory fsync) while the copier reads the next one; decoding and thumbnails run on
// Config.Workers goroutines (default 4).
//
// # First decode, thumbnails and previews
//
// RAW and TIFF files are parsed by okphotoctl (meta, then preview --out) in a child process with
// a timeout (DecodeTimeout, default 60 s). A crash (death by signal) or a timeout imports the
// file without metadata and preview, records decode_crash or decode_timeout in the file's
// state, logs it, and sets develop_reason unsupported_raw for a RAW. The extracted embedded
// JPEG is stored unchanged in the cache (embedded/, served by /img/embedded). JPEG originals
// are read in process by a bounds-checked EXIF reader (exif.go).
//
// Renditions: the core's JPEG decoder (okp_jpeg_decode through imaging.DecodeJPEG; baseline and
// extended sequential Huffman JPEG, docs/PIPELINE.md 13.1) decodes the embedded JPEG (or the
// JPEG original) at the smallest of 1/1, 1/2, 1/4 and 1/8 size that still has PreviewSize pixels
// on its long edge, scaling in the DCT domain: the 8368 x 5584 preview of a Q2 file comes out at
// 2092 x 1396 and the 47 MP picture is never made. Frames above 200 megapixels are refused. A
// pure-Go area-average resize (resize.go; after a scaled decode the factor is below 2, three
// taps per axis) takes the result to the preview size; the EXIF orientation is applied; the
// core's encoder (okp_jpeg_encode through imaging.EncodeJPEG) writes a preview fitting 2048 px
// (quality 90) and a thumbnail fitting 384 px made from the preview (quality 85), stored as
// thumbs/ and previews/ with rev 0. Scan thumbnails (scanthumb.go) decode the same way, at the
// scale that covers 384 px.
//
// Fallback: a JPEG the core does not decode (progressive, arithmetic coded, 12-bit, CMYK, three
// components stored as RGB, a frame in several scans) or reports as damaged goes through Go's
// image/jpeg at full size and the area resize on its Y'CbCr planes, as every file did before the
// core had a decoder; sizes and orientation are the same on both paths
// (TestRenditionsScaledDecodeMatchesGoPath, TestRenditionsFallBackToGo). None of the 59 JPEG
// streams of the sample set needs it: every embedded preview and JPEG original there is 4:2:2
// baseline without restart intervals (TestSamplesJPEGDecoder, which also compares the previews
// of both paths with a Lanczos reference: the scaled path is +0.1 dB on the Q2, +3.3 dB on the
// A7 IV, -1.3 dB on the A7C II (53.7 against 55.0 dB: rounding, see PIPELINE.md 13.1), and
// within IDCT rounding of image/jpeg (61 dB) where nothing is reduced, the RX100 VII; the test
// bounds a loss at 1.5 dB).
//
// Measured on the sample set (TestSamplesRenditionTiming: medians of 5, one thread, the machine
// quiet at a load average of 1.2 to 1.6), the import's path and the image/jpeg path it replaced:
//
//	embedded JPEG          core decode    resize, orient,   encode C / Go         whole       image/jpeg path:
//	                                      thumbnail resize  (preview + thumbnail) rendition   decode, resize, whole
//	Q2      8368 x 5584    22 ms at 1/4   26 ms             16 ms / 31 ms          66 ms      219 ms, 105 ms, 348 ms
//	A7C II  7008 x 4672    36 ms at 1/2   38 ms             16 ms / 33 ms          75 ms      171 ms,  93 ms, 268 ms
//	A7 IV   6224 x 4672    45 ms at 1/2   36 ms             23 ms / 43 ms         107 ms      169 ms,  90 ms, 300 ms
//	RX100   1616 x 1080     7 ms at 1/1   11 ms             13 ms / 25 ms          29 ms       14 ms,  31 ms,  58 ms
//
// The C encoder is about twice as fast as image/jpeg, so it is the default (Config.Encoder;
// EncodeGo is the alternative). A Q2 photo therefore costs about 0.07 s of one core, inside the
// 250 ms per photo of PLAN 7.7. The budget's benchmark (BenchmarkRenditionsQ2: a synthetic
// 47 MP JPEG with 35 MB of entropy-coded data, far more than a camera preview's 1-3 MB) takes
// 159-179 ms, of which the core's decode is about 80 ms, against 640-670 ms through image/jpeg
// (BenchmarkRenditionsQ2ImageJPEG, same machine state); `make bench-gate` enforces it. The
// decoder runs on the worker's own thread: the import renders Config.Workers photos in
// parallel, and no camera of the sample set writes restart markers that would let one photo
// be split.
//
// Whole imports (TestSamplesImport, TestImportDriveSlice; SSD scratch library, a store
// stand-in that re-hashes and adopts each inbox file):
//
//	local sample set, 49 files, 2.1 GB, idle machine          7.5 files/s, 320 MB/s
//	drive slice, 1,568 files, 90 GB, machine shared (load 10) 3.2-3.5 files/s, 180-230 MB/s
//
// On the shared machine the decode workers were CPU-starved (block profile: workers runnable,
// about 2 cores obtained); the drive itself reads at about 800 MB/s.
//
// WP-A4 HOOK: Config.Render. When set, a RAW whose embedded JPEG is missing or smaller than
// 2048 px on its long edge (the RX100 VII embeds 1616 x 1080) gets rendered renditions instead.
// TIFF scans have no embedded JPEG: okphotoctl renders one from the pixels (`export --max-width
// 2048 --max-height 2048 --no-sharpen --metadata none`, docs/PIPELINE.md 19.6; upright, colour
// converted from the scan's ICC profile) in the same child process with the same timeout, and the
// thumbnail and preview are made from it as from an embedded JPEG. Nothing is stored as the
// asset's embedded JPEG. HEIC, video and other files are stored without a preview.
//
// # Platforms
//
// Linux and macOS, standard library only. Only Linux is tested; the macOS parts (sources from
// /Volumes, opening without O_NOATIME) are written but untested.
package ingest
