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
	"net/http"
	"net/url"
	"strings"
	"sync"
	"syscall"
	"time"
	"unicode/utf8"
)

// Share TCP connections across roles and sessions, never through a proxy. No
// total request timeout: run cancels the request on lack of progress.
var diskClient = &http.Client{
	Transport:     &http.Transport{MaxIdleConns: 64, MaxIdleConnsPerHost: 16, IdleConnTimeout: 90 * time.Second, DisableCompression: true},
	CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse },
}

const diskHeader = "X-OKDisk-API"

var errProtocol = fmt.Errorf("%w: invalid OKDisk v1 response", ErrOffline)

func diskError(op string, r io.Reader) error {
	var msg struct{ Error string }
	if readJSON(r, &msg) != nil {
		return errProtocol
	}
	switch msg.Error {
	case "missing":
		return ErrNotExist
	case "offline":
		return ErrOffline
	case "exists":
		return ErrExists
	case "invalid":
		return ErrBadPath
	case "readonly":
		return syscall.EROFS
	case "corrupt":
		return ErrMismatch
	case "io":
		if op == "rename" {
			return ErrRenameFailed
		}
		return syscall.EIO
	default:
		return errProtocol
	}
}

func readJSON(r io.Reader, v any) error {
	b, err := io.ReadAll(io.LimitReader(r, 65537))
	if err != nil || len(b) > 65536 || json.Unmarshal(b, v) != nil {
		return errProtocol
	}
	return nil
}

// Only the existing directory check, marker inspection and explicit init can
// omit the identity. Every other request includes a server-side marker check.
func (c *call) request(op, rel, to string, body io.Reader, size int64) (*http.Response, error) {
	cfg := c.d.cfg
	if rel != "" && !safeName(rel) || to != "" && !safeName(to) {
		return nil, ErrBadPath
	}
	q := url.Values{"root": {cfg.Path.share}}
	if op != "batch" {
		q.Set("path", rel)
	}
	if to != "" {
		q.Set("to", to)
	}
	if !(op == "stat" && rel == "" || op == "file" && rel == MarkerRel || op == "init") {
		q.Set("library", cfg.LibraryID)
		q.Set("role", string(cfg.Role))
	}
	method, want := http.MethodPost, 204
	switch op {
	case "stat", "file", "hash", "walk":
		method, want = http.MethodGet, 200
	case "batch":
		method, want = http.MethodPost, 200
	}
	req, err := http.NewRequestWithContext(c.ctx, method, "http://"+cfg.Path.endpoint+"/_okdisk/v1/"+op+"?"+q.Encode(), body)
	if err != nil {
		return nil, ErrBadPath
	}
	req.ContentLength = size
	req.Header.Set(diskHeader, "1")
	if op == "batch" {
		req.Header.Set("Content-Type", "application/json")
	}
	resp, err := diskClient.Do(req)
	if err != nil {
		if c.ctx.Err() != nil {
			return nil, c.ctx.Err()
		}
		if errors.Is(err, ErrShortWrite) {
			return nil, ErrShortWrite
		}
		return nil, fmt.Errorf("%w: OKDisk %s: %v", ErrOffline, op, err)
	}
	if cerr := c.ctx.Err(); cerr != nil {
		resp.Body.Close()
		return nil, cerr
	}
	c.tick()
	if resp.Header.Get(diskHeader) != "1" || len(resp.Header.Values(diskHeader)) != 1 {
		resp.Body.Close()
		return nil, errProtocol
	}
	if resp.StatusCode != want {
		defer resp.Body.Close()
		if resp.StatusCode/100 == 2 {
			return nil, errProtocol
		}
		err := diskError(op, resp.Body)
		if cerr := c.ctx.Err(); cerr != nil {
			return nil, cerr
		}
		return nil, err
	}
	return resp, nil
}

func (c *call) post(op, rel, to string, body io.Reader, size int64) error {
	resp, err := c.request(op, rel, to, body, size)
	if err != nil {
		return err
	}
	return resp.Body.Close()
}

// Do not release the final bytes to HTTP until EOF is confirmed: Content-Length
// alone would let an overlong source publish a truncated file. Close and Read
// may race on an early server rejection; never keep reading after Put returns.
type upload struct {
	c         *call
	src       io.Reader
	mu        sync.Mutex
	remaining int64
	err       error
	closed    bool
}

func (u *upload) Close() error { u.mu.Lock(); defer u.mu.Unlock(); u.closed = true; return nil }
func (u *upload) Read(p []byte) (int, error) {
	u.mu.Lock()
	defer u.mu.Unlock()
	if u.closed || u.c.abandoned.Load() {
		return 0, io.ErrClosedPipe
	}
	if u.err != nil {
		return 0, u.err
	}
	if u.remaining == 0 {
		return 0, io.EOF
	}
	if int64(len(p)) > u.remaining {
		p = p[:u.remaining]
	}
	n, err := u.src.Read(p)
	u.remaining -= int64(n)
	if n > 0 {
		u.c.tick()
	}
	if u.remaining == 0 && err == nil {
		err = checkEOF(u.src)
	}
	if err == io.EOF && u.remaining == 0 {
		err = nil
	} else if err == io.EOF || err == io.ErrUnexpectedEOF {
		err = ErrShortWrite
	}
	if err != nil {
		u.err = userError{err}
		return 0, u.err
	}
	return n, nil
}
func checkEOF(src io.Reader) error {
	var b [1]byte
	n, err := io.ReadFull(src, b[:])
	if n != 0 {
		return ErrShortWrite
	}
	if err == io.EOF {
		return nil
	}
	return err
}
func (c *call) putRemote(rel string, src io.Reader, size int64) error {
	return c.uploadRemote("put", rel, src, size)
}

func (c *call) uploadRemote(op, rel string, src io.Reader, size int64) error {
	if size == 0 {
		if err := checkEOF(src); err != nil {
			return userError{err}
		}
		return c.post(op, rel, "", nil, 0)
	}
	u := &upload{c: c, src: src, remaining: size}
	err := c.post(op, rel, "", u, size)
	u.Close()
	if u.err != nil {
		return u.err
	}
	if err == nil && u.remaining != 0 {
		return ErrShortWrite
	}
	return err
}

type diskStat struct {
	Size, Mtime *int64
	Dir         *bool
}

func (c *call) statRemote(rel string) (diskStat, error) {
	var s diskStat
	resp, err := c.request("stat", rel, "", nil, 0)
	if err != nil {
		return s, err
	}
	defer resp.Body.Close()
	if readJSON(resp.Body, &s) != nil || s.Dir == nil || s.Size == nil || *s.Size < 0 || s.Mtime == nil {
		return s, errProtocol
	}
	return s, nil
}
func checkRemoteDir(p RootPath) error {
	ctx, cancel := context.WithTimeout(context.Background(), resolveTimeout)
	defer cancel()
	c := call{ctx: ctx, d: &Dir{cfg: Config{Path: p}}}
	s, err := c.statRemote("")
	if err != nil {
		return &RootPathError{Path: p.p, Reason: ReasonNotFound}
	}
	if !*s.Dir {
		return &RootPathError{Path: p.p, Reason: ReasonNotDir}
	}
	return nil
}

func validSHA(s string) bool { return len(s) == 64 && isLowerHex(s) }
func (c *call) fetchRemote(rel string, dst io.Writer) ([32]byte, int64, error) {
	var sum [32]byte
	resp, err := c.request("file", rel, "", nil, 0)
	if err != nil {
		return sum, 0, err
	}
	defer resp.Body.Close()
	want := resp.Header.Get("X-Content-SHA256")
	if !validSHA(want) || resp.ContentLength < 0 || rel == MarkerRel && resp.ContentLength > maxMarkerSize {
		return sum, 0, errProtocol
	}
	h := sha256.New()
	buf := make([]byte, min(resp.ContentLength, 128<<10)+1)
	var total int64
	for {
		if cerr := c.ctx.Err(); cerr != nil {
			return sum, 0, cerr
		}
		n, err := resp.Body.Read(buf)
		if c.abandoned.Load() {
			return sum, 0, errAbandoned
		}
		if cerr := c.ctx.Err(); cerr != nil {
			return sum, 0, cerr
		}
		if n > 0 {
			c.tick()
			m, werr := dst.Write(buf[:n])
			if werr != nil {
				return sum, 0, userError{werr}
			}
			if m != n {
				return sum, 0, userError{io.ErrShortWrite}
			}
			h.Write(buf[:n])
			total += int64(n)
		}
		if err == io.EOF {
			break
		}
		if err != nil {
			return sum, 0, fmt.Errorf("%w: %v", ErrShortRead, err)
		}
	}
	if total != resp.ContentLength {
		return sum, 0, ErrShortRead
	}
	copy(sum[:], h.Sum(nil))
	if hex.EncodeToString(sum[:]) != want {
		return sum, 0, ErrMismatch
	}
	return sum, total, nil
}

// Hash is for verification only. Fetch (including Fetch to io.Discard during
// Probe) always reads and checks the actual bytes on the client.
func Hash(ctx context.Context, r Root, rel string, localSink io.Writer) ([32]byte, int64, error) {
	d, ok := r.(*Dir)
	if !ok || !d.Path().IsOKDisk() {
		return r.Fetch(rel, localSink)
	}
	var sum [32]byte
	if err := ValidRel(rel); err != nil {
		return sum, 0, d.wrap("hash", rel, "", err)
	}
	var result struct {
		Size   *int64
		SHA256 string
	}
	err := d.run("hash", rel, callOpts{transfer: true, ctx: ctx}, func(c *call) error {
		resp, err := c.request("hash", rel, "", nil, 0)
		if err != nil {
			return err
		}
		defer resp.Body.Close()
		if readJSON(resp.Body, &result) != nil || result.Size == nil || *result.Size < 0 || !validSHA(result.SHA256) {
			return errProtocol
		}
		return nil
	})
	if err != nil {
		return sum, 0, err
	}
	hex.Decode(sum[:], []byte(result.SHA256))
	return sum, *result.Size, nil
}

func (c *call) walkRemote(rel string, fn func(string, int64, time.Time) error) error {
	resp, err := c.request("walk", rel, "", nil, 0)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	scanner := bufio.NewScanner(resp.Body)
	done := false
	for scanner.Scan() {
		c.tick()
		var item struct {
			Path        string
			Size, Mtime *int64
			Done        bool
		}
		if done || !utf8.Valid(scanner.Bytes()) || json.Unmarshal(scanner.Bytes(), &item) != nil {
			return errProtocol
		}
		if item.Done {
			if item.Path != "" || item.Size != nil || item.Mtime != nil {
				return errProtocol
			}
			done = true
			continue
		}
		p := item.Path
		if !safeName(p) || item.Size == nil || *item.Size < 0 || item.Mtime == nil || rel != "" && !strings.HasPrefix(p, rel+"/") {
			return errProtocol
		}
		if rel == "" && (p == MarkerDir || strings.HasPrefix(p, MarkerDir+"/")) {
			continue
		}
		if ValidRel(p) != nil {
			return errProtocol
		}
		// Callbacks may start other transfers. Exclude them from the idle timer.
		c.d.mu.Lock()
		c.inCallback = true
		c.d.mu.Unlock()
		if c.abandoned.Load() {
			return errAbandoned
		}
		err := fn(p, *item.Size, time.Unix(*item.Mtime, 0))
		c.d.mu.Lock()
		c.tick()
		c.inCallback = false
		c.d.mu.Unlock()
		if err != nil {
			return &walkStop{err}
		}
	}
	if scanner.Err() != nil || !done {
		return ErrShortRead
	}
	return nil
}

type walkStop struct{ error }

func initRemote(cfg Config) (*Marker, error) {
	d, err := Open(cfg)
	if err != nil {
		return nil, err
	}
	// Idempotent for the same identity. A concurrent creator wins; inspect
	// again on collision, never retry init as an overwrite.
	inspect := func() (*Marker, error) {
		err := d.Online()
		m := d.State().Marker
		if err != nil && m != nil {
			return m, &Error{Op: "init", Role: cfg.Role, Rel: MarkerRel, Kind: ErrForeignRoot, Err: err}
		}
		return m, err
	}
	if m, err := inspect(); !errors.Is(err, ErrMarkerMissing) {
		return m, err
	}
	m := newMarker(cfg)
	b, err := json.Marshal(m)
	if err != nil {
		return nil, err
	}
	err = d.run("init", MarkerRel, callOpts{transfer: true, noMarker: true}, func(c *call) error { return c.post("init", MarkerRel, "", bytes.NewReader(b), int64(len(b))) })
	if errors.Is(err, ErrExists) {
		d, _ = Open(cfg)
		return inspect()
	}
	if err != nil {
		return nil, err
	}
	return m, nil
}

// An offline response is not proof of a missing marker: only inspection can
// authorize initialization. Drop stale positive cache entries for Online.
func (d *Dir) diskStatus(err error) {
	if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.blocked > 0 {
		return
	}
	if errors.Is(err, ErrOffline) {
		d.checkedAt = time.Time{}
		d.markerErr = nil
		d.setStatusLocked(StatusOffline, err.Error())
	} else if err == nil && d.markerErr == nil {
		d.setStatusLocked(StatusOnline, "")
	}
}
