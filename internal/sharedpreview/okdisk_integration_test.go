package sharedpreview

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"path"
	"strconv"
	"strings"
	"sync"
	"testing"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
)

type okdiskStats struct {
	batchCalls, mkdirCalls, replaceOK, replaceMissing, otherCalls int
	batchSizes                                                    []int
	batchReqBytes, batchRespBytes, batchPayloadBytes              int64
}

type okdiskMock struct {
	lib   string
	srv   *httptest.Server
	mu    sync.Mutex
	dirs  map[string]bool
	files map[string][]byte
	stats okdiskStats
	seq   int
}

func openOKDiskVol(t *testing.T, addr, lib string) *fsx.Dir {
	t.Helper()
	rp, err := fsx.ParseRootPath("okdisk://" + addr + "/Previews")
	if err != nil {
		t.Fatalf("ParseRootPath: %v", err)
	}
	d, err := fsx.Open(fsx.Config{Path: rp, LibraryID: lib, Role: fsx.RolePreviews})
	if err != nil {
		t.Fatalf("fsx.Open: %v", err)
	}
	return d
}

func (m *okdiskMock) resetStats() okdiskStats {
	m.mu.Lock()
	defer m.mu.Unlock()
	st := m.stats
	st.batchSizes = append([]int(nil), m.stats.batchSizes...)
	m.stats = okdiskStats{}
	return st
}

func decodeBatchPaths(raw []byte) ([]string, error) {
	var req struct {
		Paths     []string `json:"paths"`
		Directory string   `json:"directory"`
		Names     []string `json:"names"`
	}
	if err := json.Unmarshal(raw, &req); err != nil {
		return nil, err
	}
	if len(req.Paths) > 0 && req.Directory == "" && len(req.Names) == 0 {
		return req.Paths, nil
	}
	if len(req.Paths) == 0 && req.Directory != "" && len(req.Names) > 0 {
		out := make([]string, len(req.Names))
		for i, name := range req.Names {
			out[i] = req.Directory + "/" + name
		}
		return out, nil
	}
	return nil, errors.New("invalid batch payload")
}

func (m *okdiskMock) serve(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("X-Okdisk-Api", "1")
	fail := func(status int, code string) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(status)
		fmt.Fprintf(w, `{"error":%q}`, code)
	}
	op, q := strings.TrimPrefix(r.URL.Path, "/_okdisk/v1/"), r.URL.Query()
	m.mu.Lock()
	defer m.mu.Unlock()
	if r.Header.Get("X-OKDisk-API") != "1" || q.Get("root") != "Previews" || r.Method != http.MethodPost {
		m.stats.otherCalls++
		fail(400, "invalid")
		return
	}
	if q.Get("library") != m.lib || q.Get("role") != string(fsx.RolePreviews) {
		fail(409, "offline")
		return
	}
	switch op {
	case "mkdir":
		m.stats.mkdirCalls++
		m.dirs[q.Get("path")] = true
		w.WriteHeader(http.StatusNoContent)
	case "replace":
		body, err := io.ReadAll(r.Body)
		if err != nil || r.ContentLength != int64(len(body)) {
			m.stats.otherCalls++
			fail(400, "invalid")
			return
		}
		rel := q.Get("path")
		if !m.dirs[path.Dir(rel)] {
			m.stats.replaceMissing++
			fail(http.StatusNotFound, "missing")
			return
		}
		m.files[rel] = body
		m.stats.replaceOK++
		w.WriteHeader(http.StatusNoContent)
	case "batch":
		raw, err := io.ReadAll(r.Body)
		paths, derr := decodeBatchPaths(raw)
		if q.Has("path") || r.Header.Get("Content-Type") != "application/json" || err != nil || r.ContentLength != int64(len(raw)) || derr != nil {
			m.stats.otherCalls++
			fail(400, "invalid")
			return
		}
		m.seq++
		boundary := fmt.Sprintf("okdisk-mock-%08d", m.seq)
		var buf bytes.Buffer
		var payloadBytes int64
		for i, rel := range paths {
			fmt.Fprintf(&buf, "--%s\r\nX-OKDisk-Index: %d\r\nX-OKDisk-Path: %s\r\n", boundary, i, url.PathEscape(rel))
			if data, ok := m.files[rel]; !ok {
				buf.WriteString("Content-Length: 0\r\nX-OKDisk-Error: missing\r\n\r\n\r\n")
			} else {
				fmt.Fprintf(&buf, "Content-Type: application/octet-stream\r\nContent-Length: %d\r\nX-Content-SHA256: %x\r\n\r\n", len(data), sha256.Sum256(data))
				buf.Write(data)
				buf.WriteString("\r\n")
				payloadBytes += int64(len(data))
			}
		}
		fmt.Fprintf(&buf, "--%s--\r\n", boundary)
		m.stats.batchCalls++
		m.stats.batchSizes = append(m.stats.batchSizes, len(paths))
		m.stats.batchReqBytes += int64(len(raw))
		m.stats.batchRespBytes += int64(buf.Len())
		m.stats.batchPayloadBytes += payloadBytes
		w.Header().Set("X-Okdisk-Count", strconv.Itoa(len(paths)))
		w.Header().Set("Content-Type", "multipart/mixed; boundary="+boundary)
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(buf.Bytes())
	default:
		m.stats.otherCalls++
		fail(400, "invalid")
	}
}

func mustNewOKDiskEngine(t *testing.T, m *okdiskMock, ssd *cache.Cache, fb Renderer, cat *fakeCatalog) *Engine {
	t.Helper()
	vol := openOKDiskVol(t, m.srv.Listener.Addr().String(), m.lib)
	cfg := Config{Cache: ssd, Fallback: fb, Volume: func() fsx.Volume { return vol }, FetchBatch: fsx.FetchBatch, ReplacePreview: fsx.ReplacePreview}
	if cat != nil {
		cfg.Lookup = cat.Lookup
	}
	eng, err := New(context.Background(), cfg)
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	t.Cleanup(func() { _ = eng.Close() })
	return eng
}

func assertRenderMatches(t *testing.T, eng *Engine, kind cache.Kind, a catalog.Asset) {
	t.Helper()
	h, err := eng.Render(context.Background(), kind, a)
	if err != nil {
		t.Fatalf("Render %s %d rev %d: %v", kind, a.ID, a.EditRev, err)
	}
	got, err := readHandleBytes(h)
	h.Release()
	if err != nil || !bytes.Equal(got, assetJPEG(t, a, kind)) {
		t.Fatalf("asset %d %s rev %d content mismatch (err=%v)", a.ID, kind, a.EditRev, err)
	}
}

func TestOKDiskSharedPreviewIntegration(t *testing.T) {
	ctx := context.Background()
	mock := &okdiskMock{lib: fsx.NewLibraryID(), dirs: map[string]bool{}, files: map[string][]byte{}}
	mock.srv = httptest.NewServer(http.HandlerFunc(mock.serve))
	defer mock.srv.Close()
	const numAssets = 104
	assets := make([]catalog.Asset, numAssets)
	for i := range assets {
		assets[i] = makeAsset(int64(i+1), "raw", 0)
	}
	cat := newFakeCatalog(assets...)

	// 1. Populate stable thumbnails/previews via Ensure (404 missing -> mkdir -> 204 replace).
	wCache := openTestCache(t, nil)
	writer := mustNewOKDiskEngine(t, mock, wCache, &fakeRenderer{t: t, cache: wCache}, cat)
	for _, a := range assets {
		if err := writer.Ensure(ctx, a); err != nil {
			t.Fatalf("Ensure %d: %v", a.ID, err)
		}
	}
	if pop := mock.resetStats(); pop.mkdirCalls == 0 || pop.replaceMissing != pop.mkdirCalls || pop.replaceOK != numAssets*2 || pop.otherCalls != 0 {
		t.Fatalf("populate stats: %+v", pop)
	}

	// 2. Fresh client + cache: warm & view 100+ small images, verify batching, exact bytes, 0 original fetches.
	rCache := openTestCache(t, nil)
	rFB := &fakeRenderer{t: t, cache: rCache}
	reader := mustNewOKDiskEngine(t, mock, rCache, rFB, cat)
	reader.Warm(ctx, assets[:DefaultMaxWarmAssets])
	reader.Warm(ctx, assets[DefaultMaxWarmAssets:])
	for _, a := range assets {
		assertRenderMatches(t, reader, cache.Thumbs, a)
	}
	warm := mock.resetStats()
	t.Logf("warm+view %d thumbs: batches=%d sizes=%v req_bytes=%d resp_bytes=%d payload_bytes=%d",
		numAssets, warm.batchCalls, warm.batchSizes, warm.batchReqBytes, warm.batchRespBytes, warm.batchPayloadBytes)
	if warm.batchCalls != 4 || warm.otherCalls != 0 || rFB.callCount() != 0 {
		t.Fatalf("warm stats=%+v fallback=%d", warm, rFB.callCount())
	}

	// 3. Edit overwrite with no stale reads before or after Ensure.
	edited := assets[0]
	edited.EditRev = 1
	cat.set(edited)
	noFB := mustNewOKDiskEngine(t, mock, openTestCache(t, nil), nil, nil)
	if _, err := noFB.Render(ctx, cache.Thumbs, edited); !errors.Is(err, ErrNoFallback) {
		t.Fatalf("stale rev 0 should be rejected for rev 1, got %v", err)
	}
	_ = mock.resetStats()

	if err := writer.Ensure(ctx, edited); err != nil {
		t.Fatalf("Ensure edited: %v", err)
	}
	if ed := mock.resetStats(); ed.mkdirCalls != 0 || ed.replaceMissing != 0 || ed.replaceOK != 2 {
		t.Fatalf("edit overwrite stats: %+v", ed)
	}
	assertRenderMatches(t, reader, cache.Thumbs, edited)
	assertRenderMatches(t, reader, cache.Previews, edited)
	if rFB.callCount() != 0 {
		t.Fatalf("expected 0 original fetches after edit, got %d", rFB.callCount())
	}
	if _, err := noFB.Render(ctx, cache.Thumbs, assets[0]); !errors.Is(err, ErrNoFallback) {
		t.Fatalf("rev 1 should be rejected when requesting old rev 0, got %v", err)
	}
}

func TestOKDiskBatchWireReplaySample(t *testing.T) {
	lib := fsx.NewLibraryID()
	const boundary = "okdisk-9fb362c83c727a17ad00427e7f4f18e6"
	sampleBody := strings.Join([]string{
		"--" + boundary, "X-OKDisk-Index: 0", "X-OKDisk-Path: thumbnails%2Fab%2Ftiny.jpg",
		"Content-Type: application/octet-stream", "Content-Length: 4",
		"X-Content-SHA256: 8950abfda7b727630760dd35bcf5c3daa7631aff223a90f7728c0d2521dde10c", "", "tiny",
		"--" + boundary, "X-OKDisk-Index: 1", "X-OKDisk-Path: thumbnails%2Fab%2Fabsent.jpg",
		"Content-Length: 0", "X-OKDisk-Error: missing", "", "",
		"--" + boundary + "--", "",
	}, "\r\n")

	wantPaths := []string{"thumbnails/ab/tiny.jpg", "thumbnails/ab/absent.jpg"}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		q := r.URL.Query()
		raw, err := io.ReadAll(r.Body)
		gotPaths, derr := decodeBatchPaths(raw)
		if r.Method != http.MethodPost || r.URL.Path != "/_okdisk/v1/batch" ||
			r.Header.Get("X-OKDisk-API") != "1" || r.Header.Get("Content-Type") != "application/json" ||
			q.Get("root") != "Previews" || q.Get("library") != lib || q.Get("role") != string(fsx.RolePreviews) || q.Has("path") ||
			err != nil || derr != nil || len(gotPaths) != 2 || gotPaths[0] != wantPaths[0] || gotPaths[1] != wantPaths[1] {
			t.Errorf("unexpected replay request: %s %s raw=%q err=%v/%v", r.Method, r.URL, raw, err, derr)
		}
		w.Header().Set("X-Okdisk-Api", "1")
		w.Header().Set("X-Okdisk-Count", "2")
		w.Header().Set("Content-Type", "multipart/mixed; boundary="+boundary)
		w.WriteHeader(http.StatusOK)
		_, _ = io.WriteString(w, sampleBody)
	}))
	defer srv.Close()

	vol := openOKDiskVol(t, srv.Listener.Addr().String(), lib)
	gotData, gotErr, seen := make([][]byte, 2), make([]error, 2), make([]int, 2)
	if err := fsx.FetchBatch(context.Background(), vol, wantPaths, func(idx int, data []byte, derr error) {
		seen[idx]++
		gotData[idx], gotErr[idx] = append([]byte(nil), data...), derr
	}); err != nil {
		t.Fatalf("FetchBatch replay: %v", err)
	}
	if seen[0] != 1 || gotErr[0] != nil || string(gotData[0]) != "tiny" || seen[1] != 1 || len(gotData[1]) != 0 || !errors.Is(gotErr[1], fsx.ErrNotExist) {
		t.Fatalf("replay mismatch: seen=%v data=%q/%q err=%v/%v", seen, gotData[0], gotData[1], gotErr[0], gotErr[1])
	}
}
