package fsx

import (
	"bufio"
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"mime"
	"net/textproto"
	"net/url"
	"os"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
)

const (
	maxBatchItems       = 128
	maxBatchPayload     = 16 << 20
	maxBatchOverhead    = 2 << 20
	maxBatchPartHeaders = 32 << 10
	maxBatchHeaderLines = 64
	maxBatchLine        = 8 << 10
)

// fsxDir lets package-level helpers unwrap *Dir, *Faulty, and structs embedding them
// without widening the exported Volume interface.
func (d *Dir) fsxDir() *Dir { return d }

func unwrapDir(v Volume) (*Dir, bool) {
	for v != nil {
		if x, ok := v.(interface{ fsxDir() *Dir }); ok {
			d := x.fsxDir()
			return d, d != nil
		}
		u, ok := v.(interface{ Unwrap() Volume })
		if !ok {
			return nil, false
		}
		next := u.Unwrap()
		if next == v {
			return nil, false
		}
		v = next
	}
	return nil, false
}

func isNilVolume(v Volume) bool {
	if v == nil {
		return true
	}
	if x, ok := v.(interface{ fsxDir() *Dir }); ok {
		return x.fsxDir() == nil
	}
	return false
}

// validPreviewRel reports whether rel is an exact shared preview path:
// thumbnails/<ab>/<sha64>.jpg or previews/<ab>/<sha64>.jpg with matching lowercase hex prefix.
func validPreviewRel(rel string) bool {
	if ValidRel(rel) != nil {
		return false
	}
	var rest string
	switch {
	case strings.HasPrefix(rel, "thumbnails/"):
		rest = rel[len("thumbnails/"):]
	case strings.HasPrefix(rel, "previews/"):
		rest = rel[len("previews/"):]
	default:
		return false
	}
	if len(rest) != 2+1+64+4 || rest[2] != '/' || !strings.HasSuffix(rest, ".jpg") {
		return false
	}
	bucket := rest[:2]
	hash := rest[3 : 3+64]
	return isLowerHex(bucket) && isLowerHex(hash) && hash[:2] == bucket
}

// ReplacePreview atomically creates or replaces a single preview file on a RolePreviews volume.
// Only exact thumbnails/<ab>/<sha64>.jpg and previews/<ab>/<sha64>.jpg paths (with matching
// two-hex-digit bucket prefix) are accepted. Missing parent directories are created as needed;
// existing files are never deleted before replacement.
func ReplacePreview(ctx context.Context, v Volume, rel string, data []byte) error {
	if isNilVolume(v) {
		return &Error{Op: "replace", Rel: rel, Kind: ErrBadPath, Err: errors.New("nil volume")}
	}
	if v.Role() != RolePreviews {
		return &Error{Op: "replace", Role: v.Role(), Rel: rel, Kind: ErrBadPath, Err: errors.New("replace is only allowed on previews root")}
	}
	if !validPreviewRel(rel) {
		return &Error{Op: "replace", Role: v.Role(), Rel: rel, Kind: ErrBadPath, Err: fmt.Errorf("invalid preview path %q", rel)}
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	d, ok := unwrapDir(v)
	if !ok {
		return &Error{Op: "replace", Role: v.Role(), Rel: rel, Err: errors.ErrUnsupported}
	}
	return d.replacePreview(ctx, rel, data)
}

func (d *Dir) replacePreview(ctx context.Context, rel string, data []byte) error {
	return d.run("replace", rel, callOpts{ctx: ctx, transfer: true, mutate: true}, func(c *call) error {
		if err := c.ctx.Err(); err != nil {
			return err
		}
		if d.Path().IsOKDisk() {
			return c.replaceRemote(rel, data)
		}
		return d.replaceLocal(c, rel, data)
	})
}

func (c *call) replaceRemote(rel string, data []byte) error {
	err := c.uploadRemote("replace", rel, bytes.NewReader(data), int64(len(data)))
	if errors.Is(err, ErrNotExist) {
		if cerr := c.ctx.Err(); cerr != nil {
			return cerr
		}
		dir, _ := splitRel(rel)
		if dir != "" {
			if merr := c.post("mkdir", dir, "", nil, 0); merr != nil && !errors.Is(merr, ErrExists) {
				return merr
			}
			if cerr := c.ctx.Err(); cerr != nil {
				return cerr
			}
			return c.uploadRemote("replace", rel, bytes.NewReader(data), int64(len(data)))
		}
	}
	return err
}

func (d *Dir) replaceLocal(c *call, rel string, data []byte) error {
	dir, _ := splitRel(rel)
	cur := ""
	for _, seg := range splitAll(dir) {
		if err := c.ctx.Err(); err != nil {
			return err
		}
		cur = joinRel(cur, seg)
		p := d.abs(cur)
		if err := c.step("replace.mkdir", p, func(inject) error {
			fi, err := os.Lstat(p)
			if err == nil {
				if !fi.IsDir() {
					return fmt.Errorf("%w: %s exists and is not a directory", ErrBadPath, cur)
				}
				return nil
			}
			if !errors.Is(err, fs.ErrNotExist) {
				return err
			}
			if err := os.Mkdir(p, 0o755); err != nil && !errors.Is(err, fs.ErrExist) {
				return err
			}
			fi, err = os.Lstat(p)
			if err != nil {
				return err
			}
			if !fi.IsDir() {
				return fmt.Errorf("%w: %s exists and is not a directory", ErrBadPath, cur)
			}
			return nil
		}); err != nil {
			return err
		}
	}

	finalAbs := d.abs(rel)
	checkRegularOrAbsent := func(step string) error {
		return c.step(step, finalAbs, func(inject) error {
			fi, err := os.Lstat(finalAbs)
			if errors.Is(err, fs.ErrNotExist) {
				return nil
			}
			if err != nil {
				return err
			}
			if !fi.Mode().IsRegular() {
				return fmt.Errorf("%w: destination is not a regular file", ErrBadPath)
			}
			return nil
		})
	}
	if err := checkRegularOrAbsent("replace.check"); err != nil {
		return err
	}

	partRel := partNameToken(rel, randomToken())
	partAbs := d.abs(partRel)
	var f *os.File
	if err := c.step("replace.create", partAbs, func(inject) error {
		var err error
		f, err = d.openFile(partAbs, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
		return err
	}); err != nil {
		return err
	}
	committed, closed := false, false
	defer func() {
		if committed {
			return
		}
		if !closed {
			f.Close()
		}
		if !c.abandoned.Load() {
			_ = c.step("replace.cleanup", partAbs, func(inject) error { return os.Remove(partAbs) })
		}
	}()

	size := len(data)
	for done := 0; done < size; {
		if err := c.ctx.Err(); err != nil {
			return err
		}
		end := done + BlockSize
		if end > size {
			end = size
		}
		chunk := data[done:end]
		if err := c.step("replace.write", partAbs, func(in inject) error {
			if in.short && len(chunk) > 1 {
				if _, err := f.Write(chunk[:len(chunk)/2]); err != nil {
					return err
				}
				return io.ErrShortWrite
			}
			n, err := f.Write(chunk)
			if err == nil && n < len(chunk) {
				err = io.ErrShortWrite
			}
			return err
		}); err != nil {
			return err
		}
		done = end
	}
	if err := c.step("replace.sync", partAbs, func(inject) error { return syncFile(f) }); err != nil {
		return err
	}
	closed = true
	if err := c.step("replace.close", partAbs, func(inject) error { return f.Close() }); err != nil {
		return err
	}
	if err := c.ctx.Err(); err != nil {
		return err
	}
	if err := checkRegularOrAbsent("replace.recheck"); err != nil {
		return err
	}
	if err := c.checkMarker(true); err != nil {
		return err
	}
	if err := c.step("replace.rename", finalAbs, func(inject) error { return os.Rename(partAbs, finalAbs) }); err != nil {
		return renameFailed(err)
	}
	committed = true
	_ = c.step("replace.syncdir", d.abs(dir), func(inject) error { return syncDir(d.abs(dir)) })
	return nil
}

var errBatchUnsupported = errors.New("fsx: okdisk batch unsupported")

// FetchBatch reads paths from v and delivers each verified file synchronously via deliver
// progressively as it arrives. On OKDisk volumes it streams POST /_okdisk/v1/batch responses
// (in chunks of at most 128 items) and falls back to bounded individual reads when an older
// server reports the batch operation unsupported ("invalid"). Local roots and non-batch
// Volume implementations also use bounded individual reads.
//
// If the stream is interrupted, cancelled, stalled, or violates the wire contract, FetchBatch
// returns a non-nil error while the caller retains any items already delivered.
func FetchBatch(ctx context.Context, v Volume, paths []string, deliver func(index int, data []byte, err error)) error {
	if isNilVolume(v) {
		return &Error{Op: "batch", Kind: ErrBadPath, Err: errors.New("nil volume")}
	}
	if deliver == nil {
		return &Error{Op: "batch", Role: v.Role(), Kind: ErrBadPath, Err: errors.New("no callback")}
	}
	if ctx == nil {
		ctx = context.Background()
	}
	d, hasDir := unwrapDir(v)
	remote := hasDir && d.Path().IsOKDisk()
	for _, rel := range paths {
		if err := ValidRel(rel); err != nil || (remote && !safeName(rel)) {
			return &Error{Op: "batch", Role: v.Role(), Rel: rel, Kind: ErrBadPath, Err: badPath(rel)}
		}
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	if len(paths) == 0 {
		return nil
	}
	if !remote {
		return fetchBatchFallback(ctx, v, d, paths, deliver)
	}
	for offset := 0; offset < len(paths); offset += maxBatchItems {
		if err := ctx.Err(); err != nil {
			return err
		}
		end := min(offset+maxBatchItems, len(paths))
		chunk := paths[offset:end]
		err := d.run("batch", "", callOpts{ctx: ctx, transfer: true}, func(c *call) error {
			return c.fetchBatchRemote(offset, chunk, deliver)
		})
		if errors.Is(err, errBatchUnsupported) {
			return fetchBatchFallback(ctx, v, d, paths[offset:], func(idx int, data []byte, itemErr error) {
				deliver(offset+idx, data, itemErr)
			})
		}
		if err != nil {
			return err
		}
	}
	return nil
}

type batchBodyReader struct {
	c         *call
	r         io.Reader
	remaining int64
}

func (b *batchBodyReader) Read(p []byte) (int, error) {
	if b.c.abandoned.Load() {
		return 0, errAbandoned
	}
	if b.remaining <= 0 {
		var one [1]byte
		n, err := b.r.Read(one[:])
		if n > 0 {
			return 0, errProtocol
		}
		return 0, err
	}
	if int64(len(p)) > b.remaining {
		p = p[:b.remaining]
	}
	n, err := b.r.Read(p)
	if b.c.abandoned.Load() {
		return 0, errAbandoned
	}
	if n > 0 {
		b.c.tick()
		b.remaining -= int64(n)
	}
	return n, err
}

func marshalBatchRequest(chunk []string) ([]byte, error) {
	pathsBody, err := json.Marshal(struct {
		Paths []string `json:"paths"`
	}{Paths: chunk})
	if err != nil {
		return nil, err
	}
	if len(chunk) < 2 {
		return pathsBody, nil
	}
	dir, first := splitRel(chunk[0])
	if dir == "" {
		return pathsBody, nil
	}
	names := make([]string, len(chunk))
	names[0] = first
	for i := 1; i < len(chunk); i++ {
		d, name := splitRel(chunk[i])
		if d != dir {
			return pathsBody, nil
		}
		names[i] = name
	}
	dirBody, err := json.Marshal(struct {
		Directory string   `json:"directory"`
		Names     []string `json:"names"`
	}{Directory: dir, Names: names})
	if err != nil {
		return nil, err
	}
	if len(dirBody) < len(pathsBody) {
		return dirBody, nil
	}
	return pathsBody, nil
}

func (c *call) fetchBatchRemote(offset int, chunk []string, deliver func(index int, data []byte, err error)) error {
	bodyBytes, err := marshalBatchRequest(chunk)
	if err != nil {
		return ErrBadPath
	}
	resp, err := c.request("batch", "", "", bytes.NewReader(bodyBytes), int64(len(bodyBytes)))
	if err != nil {
		if errors.Is(err, ErrBadPath) {
			return errBatchUnsupported
		}
		return err
	}
	defer resp.Body.Close()

	mediaType, params, err := mime.ParseMediaType(resp.Header.Get("Content-Type"))
	boundary := params["boundary"]
	if err != nil || mediaType != "multipart/mixed" || boundary == "" || len(boundary) > 256 || strings.ContainsAny(boundary, "\r\n") {
		return errProtocol
	}
	dashBoundary := "--" + boundary

	br := bufio.NewReaderSize(&batchBodyReader{
		c:         c,
		r:         resp.Body,
		remaining: maxBatchPayload + maxBatchOverhead,
	}, 32<<10)

	// Opening boundary line.
	line, hasLF, rerr := readLineLimit(br, maxBatchLine)
	if rerr != nil {
		if rerr == io.EOF && len(line) > 0 && string(trimLWSP(line)) == dashBoundary+"--" {
			return errProtocol
		}
		return batchReadErr(c, rerr)
	}
	if !hasLF || !bytes.HasSuffix(line, []byte("\r\n")) {
		return errProtocol
	}
	opening := string(trimLWSP(line[:len(line)-2]))
	if opening == dashBoundary+"--" {
		return errProtocol
	}
	if opening != dashBoundary {
		return errProtocol
	}

	seen := make([]bool, len(chunk))
	received := 0
	var totalPayload int64
	var readBuf [32 << 10]byte
	closed := false

	for {
		if err := c.ctx.Err(); err != nil {
			return err
		}
		if c.abandoned.Load() {
			return errAbandoned
		}

		hdr, herr := readPartHeaders(c, br)
		if herr != nil {
			return herr
		}

		idx, ok := parseSingleStrictInt(hdr.Values("X-OKDisk-Index"))
		if !ok || idx < 0 || idx >= len(chunk) || seen[idx] {
			return errProtocol
		}
		wantRel := chunk[idx]
		pathVals := hdr.Values("X-OKDisk-Path")
		if len(pathVals) != 1 || pathVals[0] != url.PathEscape(wantRel) {
			return errProtocol
		}
		partLen, ok := parseSingleStrictInt64(hdr.Values("Content-Length"))
		if !ok || partLen < 0 || partLen > maxBatchPayload || totalPayload+partLen > maxBatchPayload {
			return errProtocol
		}

		errVals := hdr.Values("X-OKDisk-Error")
		shaVals := hdr.Values("X-Content-SHA256")
		var itemErr error
		var wantSHA string
		if len(errVals) > 0 {
			if len(errVals) != 1 || errVals[0] == "" || len(shaVals) != 0 || partLen != 0 {
				return errProtocol
			}
			mapped, ok := batchItemError(errVals[0])
			if !ok {
				return errProtocol
			}
			itemErr = c.d.wrap("batch", wantRel, "", mapped)
		} else {
			if len(shaVals) != 1 || !validSHA(shaVals[0]) {
				return errProtocol
			}
			wantSHA = shaVals[0]
		}

		var data []byte
		if itemErr == nil {
			initCap := min(partLen, 64<<10)
			data = make([]byte, 0, initCap)
			h := sha256.New()
			rem := partLen
			for rem > 0 {
				if err := c.ctx.Err(); err != nil {
					return err
				}
				if c.abandoned.Load() {
					return errAbandoned
				}
				toRead := min(rem, int64(len(readBuf)))
				n, rerr := br.Read(readBuf[:toRead])
				if n > 0 {
					data = append(data, readBuf[:n]...)
					h.Write(readBuf[:n])
					rem -= int64(n)
				}
				if rerr != nil {
					if rerr == io.EOF && rem == 0 {
						break
					}
					return batchReadErr(c, rerr)
				}
			}
			totalPayload += partLen
			if hex.EncodeToString(h.Sum(nil)) != wantSHA {
				return ErrMismatch
			}
		}

		seen[idx] = true
		received++

		// Synchronous progressive delivery; guard against watchdog abandonment and cancellation.
		c.d.mu.Lock()
		if c.abandoned.Load() {
			c.d.mu.Unlock()
			return errAbandoned
		}
		if cerr := c.ctx.Err(); cerr != nil {
			c.d.mu.Unlock()
			return cerr
		}
		c.inCallback = true
		c.d.mu.Unlock()

		deliver(offset+idx, data, itemErr)

		c.d.mu.Lock()
		c.tick()
		c.inCallback = false
		c.d.mu.Unlock()

		if cerr := c.ctx.Err(); cerr != nil {
			return cerr
		}

		// Require \r\n followed by next boundary or closing boundary.
		var crlf [2]byte
		if _, rerr := io.ReadFull(br, crlf[:]); rerr != nil {
			return batchReadErr(c, rerr)
		}
		if crlf[0] != '\r' || crlf[1] != '\n' {
			return errProtocol
		}

		bline, bHasLF, berr := readLineLimit(br, maxBatchLine)
		if berr == io.EOF {
			if len(bline) > 0 && string(trimLWSP(bline)) == dashBoundary+"--" {
				closed = true
				break
			}
			return batchReadErr(c, berr)
		}
		if berr != nil {
			return batchReadErr(c, berr)
		}
		if !bHasLF || !bytes.HasSuffix(bline, []byte("\r\n")) {
			return errProtocol
		}
		delim := string(trimLWSP(bline[:len(bline)-2]))
		if delim == dashBoundary {
			continue
		}
		if delim == dashBoundary+"--" {
			var extra [1]byte
			n, eerr := br.Read(extra[:])
			if n > 0 {
				return errProtocol
			}
			if eerr != nil && eerr != io.EOF {
				return batchReadErr(c, eerr)
			}
			closed = true
			break
		}
		return errProtocol
	}

	if !closed {
		return ErrShortRead
	}
	if received != len(chunk) {
		return errProtocol
	}
	return nil
}

func readPartHeaders(c *call, br *bufio.Reader) (textproto.MIMEHeader, error) {
	hdr := make(textproto.MIMEHeader)
	totalBytes := 0
	lines := 0
	for {
		line, hasLF, err := readLineLimit(br, maxBatchLine)
		if err != nil {
			return nil, batchReadErr(c, err)
		}
		if !hasLF || !bytes.HasSuffix(line, []byte("\r\n")) {
			return nil, errProtocol
		}
		totalBytes += len(line)
		if totalBytes > maxBatchPartHeaders {
			return nil, errProtocol
		}
		line = line[:len(line)-2]
		if len(line) == 0 {
			return hdr, nil
		}
		lines++
		if lines > maxBatchHeaderLines {
			return nil, errProtocol
		}
		colon := bytes.IndexByte(line, ':')
		if colon <= 0 {
			return nil, errProtocol
		}
		key := string(line[:colon])
		if !validHeaderKey(key) {
			return nil, errProtocol
		}
		val := string(trimLWSP(line[colon+1:]))
		if !validHeaderVal(val) {
			return nil, errProtocol
		}
		hdr.Add(key, val)
	}
}

func validHeaderKey(s string) bool {
	for i := 0; i < len(s); i++ {
		c := s[i]
		if c <= ' ' || c >= 0x7f || c == ':' {
			return false
		}
	}
	return s != ""
}

func validHeaderVal(s string) bool {
	for i := 0; i < len(s); i++ {
		c := s[i]
		if (c < 0x20 && c != '\t') || c == 0x7f {
			return false
		}
	}
	return true
}

func readLineLimit(br *bufio.Reader, limit int) ([]byte, bool, error) {
	var out []byte
	for {
		frag, err := br.ReadSlice('\n')
		if len(frag) > 0 {
			if len(out)+len(frag) > limit {
				return nil, false, errProtocol
			}
			out = append(out, frag...)
		}
		if err == nil {
			return out, true, nil
		}
		if err == bufio.ErrBufferFull {
			continue
		}
		return out, false, err
	}
}

func trimLWSP(b []byte) []byte {
	start := 0
	for start < len(b) && (b[start] == ' ' || b[start] == '\t') {
		start++
	}
	end := len(b)
	for end > start && (b[end-1] == ' ' || b[end-1] == '\t') {
		end--
	}
	return b[start:end]
}

func parseSingleStrictInt(vals []string) (int, bool) {
	if len(vals) != 1 || vals[0] == "" {
		return 0, false
	}
	n, err := strconv.Atoi(vals[0])
	if err != nil || n < 0 || strconv.Itoa(n) != vals[0] {
		return 0, false
	}
	return n, true
}

func parseSingleStrictInt64(vals []string) (int64, bool) {
	if len(vals) != 1 || vals[0] == "" {
		return 0, false
	}
	n, err := strconv.ParseInt(vals[0], 10, 64)
	if err != nil || n < 0 || strconv.FormatInt(n, 10) != vals[0] {
		return 0, false
	}
	return n, true
}

func batchItemError(code string) (error, bool) {
	switch code {
	case "missing":
		return ErrNotExist, true
	case "offline":
		return ErrOffline, true
	case "exists":
		return ErrExists, true
	case "invalid":
		return ErrBadPath, true
	case "readonly":
		return syscall.EROFS, true
	case "corrupt":
		return ErrMismatch, true
	case "io":
		return syscall.EIO, true
	case "too_large":
		return fmt.Errorf("too_large: %w", syscall.EFBIG), true
	default:
		if code == "" || len(code) > 64 {
			return nil, false
		}
		for i := 0; i < len(code); i++ {
			ch := code[i]
			if !(ch >= 'a' && ch <= 'z' || ch >= '0' && ch <= '9' || ch == '_' || ch == '-') {
				return nil, false
			}
		}
		return fmt.Errorf("okdisk error: %s", code), true
	}
}

func batchReadErr(c *call, err error) error {
	if c.abandoned.Load() || errors.Is(err, errAbandoned) {
		return errAbandoned
	}
	if cerr := c.ctx.Err(); cerr != nil {
		return cerr
	}
	if errors.Is(err, errProtocol) {
		return errProtocol
	}
	return fmt.Errorf("%w: %v", ErrShortRead, err)
}

type batchFallbackResult struct {
	index int
	data  []byte
	err   error
}

func fetchBatchFallback(ctx context.Context, v Volume, d *Dir, paths []string, deliver func(index int, data []byte, err error)) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	workers := DefaultTransfers
	if d != nil {
		workers = d.TransferLimit()
	}
	if workers < 1 {
		workers = 1
	}
	if workers > len(paths) {
		workers = len(paths)
	}

	// Copy paths so background workers cannot race with caller mutations after early exit.
	rels := append([]string(nil), paths...)
	wctx, wcancel := context.WithCancel(ctx)
	defer wcancel()

	var next atomic.Int64
	results := make(chan batchFallbackResult, workers)
	var wg sync.WaitGroup
	wg.Add(workers)
	for w := 0; w < workers; w++ {
		go func() {
			defer wg.Done()
			for {
				if wctx.Err() != nil {
					return
				}
				i := int(next.Add(1) - 1)
				if i >= len(rels) {
					return
				}
				var buf bytes.Buffer
				var err error
				if d != nil {
					_, _, err = d.fetchCtx(wctx, rels[i], &buf)
				} else {
					_, _, err = v.Fetch(rels[i], &buf)
				}
				var payload []byte
				if err == nil {
					payload = buf.Bytes()
					if payload == nil {
						payload = []byte{}
					}
				}
				select {
				case results <- batchFallbackResult{index: i, data: payload, err: err}:
				case <-wctx.Done():
					return
				}
			}
		}()
	}

	delivered := 0
	var overallErr error
	for delivered < len(rels) {
		select {
		case <-wctx.Done():
			overallErr = wctx.Err()
			goto finish
		case item := <-results:
			if wctx.Err() != nil {
				overallErr = wctx.Err()
				goto finish
			}
			if item.err != nil {
				if errors.Is(item.err, context.Canceled) || errors.Is(item.err, context.DeadlineExceeded) ||
					errors.Is(item.err, ErrOffline) || errors.Is(item.err, ErrStalled) {
					overallErr = item.err
					wcancel()
					goto finish
				}
			}
			deliver(item.index, item.data, item.err)
			delivered++
			if delivered < len(rels) && ctx.Err() != nil {
				overallErr = ctx.Err()
				wcancel()
				goto finish
			}
		}
	}

finish:
	wcancel()
	if overallErr == nil || (d != nil && d.Path().IsOKDisk()) {
		wg.Wait()
	}
	return overallErr
}
