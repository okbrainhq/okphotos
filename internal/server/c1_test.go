package server

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
)

// ---- SSE -----------------------------------------------------------------------------------

type sseEvent struct {
	id, name, data string
	comment        string
}

type sseConn struct {
	res *http.Response
	br  *bufio.Reader
}

func openEvents(t *testing.T, s *Server, opts ...reqOpt) *sseConn {
	t.Helper()
	req, _ := http.NewRequest("GET", "http://127.0.0.1:"+strconv.Itoa(s.Port())+"/api/events", nil)
	for _, o := range opts {
		o(req)
	}
	res, err := http.DefaultTransport.RoundTrip(req)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { res.Body.Close() })
	return &sseConn{res: res, br: bufio.NewReader(res.Body)}
}

// next reads one record (an event or a comment), failing after timeout.
func (c *sseConn) next(t *testing.T, timeout time.Duration) sseEvent {
	t.Helper()
	type result struct {
		ev  sseEvent
		err error
	}
	ch := make(chan result, 1)
	go func() {
		var ev sseEvent
		for {
			line, err := c.br.ReadString('\n')
			if err != nil {
				ch <- result{ev, err}
				return
			}
			line = strings.TrimSuffix(line, "\n")
			switch {
			case line == "":
				if ev.name != "" || ev.comment != "" {
					ch <- result{ev, nil}
					return
				}
			case strings.HasPrefix(line, ":"):
				ev.comment = strings.TrimSpace(line[1:])
			case strings.HasPrefix(line, "id: "):
				ev.id = line[4:]
			case strings.HasPrefix(line, "event: "):
				ev.name = line[7:]
			case strings.HasPrefix(line, "data: "):
				ev.data = line[6:]
			}
		}
	}()
	select {
	case r := <-ch:
		if r.err != nil {
			t.Fatalf("event stream: %v", r.err)
		}
		return r.ev
	case <-time.After(timeout):
		t.Fatal("no event within", timeout)
	}
	return sseEvent{}
}

// nextEvent skips heartbeats.
func (c *sseConn) nextEvent(t *testing.T, timeout time.Duration) sseEvent {
	t.Helper()
	for {
		if ev := c.next(t, timeout); ev.name != "" {
			return ev
		}
	}
}

func TestEventStream(t *testing.T) {
	s := startServerWith(t, func(c *Config) { c.Heartbeat = 100 * time.Millisecond }, nil)
	c := openEvents(t, s, withHeader("Last-Event-ID", "999999"))
	if c.res.StatusCode != 200 || c.res.Header.Get("Content-Type") != "text/event-stream" ||
		c.res.Header.Get("Cache-Control") != "no-store" || c.res.Header.Get("Content-Security-Policy") != CSP {
		t.Fatalf("stream response: %d %v", c.res.StatusCode, c.res.Header)
	}
	hello := c.nextEvent(t, 2*time.Second)
	if hello.name != "hello" {
		t.Fatalf("first event %+v", hello)
	}
	var h struct {
		API        int             `json:"api"`
		ServerTime string          `json:"server_time"`
		Status     Status          `json:"status"`
		Jobs       []jobs.Job      `json:"jobs"`
		Rest       json.RawMessage `json:"-"`
	}
	if err := json.Unmarshal([]byte(hello.data), &h); err != nil {
		t.Fatal(err)
	}
	if h.API != 1 || h.Status.App != "okphotos" || h.Status.Port != s.Port() || h.Jobs == nil || !strings.HasSuffix(h.ServerTime, "Z") {
		t.Fatalf("hello: %s", hello.data)
	}
	helloID, _ := strconv.ParseUint(hello.id, 10, 64)

	// A job's life arrives as job events with increasing ids; the terminal state always arrives.
	release := make(chan struct{})
	job, herr := s.StartJob(jobs.KindBackup, func(ctx context.Context, tk *jobs.Task) (any, error) {
		tk.Progress(1, 2, "one")
		<-release
		return map[string]string{"ok": "yes"}, nil
	})
	if herr != nil {
		t.Fatal(herr)
	}
	ev := c.nextEvent(t, 2*time.Second)
	if ev.name != "job" || !strings.Contains(ev.data, `"id":"`+job.ID+`"`) || !strings.Contains(ev.data, `"state":"running"`) {
		t.Fatalf("job event: %+v", ev)
	}
	if id, _ := strconv.ParseUint(ev.id, 10, 64); id <= helloID {
		t.Fatalf("event id %d not after hello %d", id, helloID)
	}
	close(release)
	for {
		ev = c.nextEvent(t, 2*time.Second)
		if strings.Contains(ev.data, `"state":"done"`) {
			break
		}
	}
	if !strings.Contains(ev.data, `"result":{"ok":"yes"}`) {
		t.Fatalf("terminal event: %s", ev.data)
	}

	// Events published by other packages arrive as-is.
	s.Events().Publish(events.Assets(events.ReasonMarks, []int64{5}, []int64{2}))
	if ev := c.nextEvent(t, time.Second); ev.name != "assets" || ev.data != `{"reason":"marks","ids":[5],"folder_ids":[2]}` {
		t.Fatalf("assets event: %+v", ev)
	}

	// Heartbeat after 100 ms of silence.
	if ev := c.next(t, time.Second); ev.comment != "hb" {
		t.Fatalf("expected a heartbeat, got %+v", ev)
	}

	// A HEAD request and an unknown query parameter do not open a stream.
	res, body := do(t, s, "HEAD", "/api/events")
	if res.StatusCode != 200 || len(body) != 0 || s.Events().Clients() != 1 {
		t.Fatalf("HEAD: %d, %d clients", res.StatusCode, s.Events().Clients())
	}
	res, body = do(t, s, "GET", "/api/events?since=3")
	wantError(t, res, body, 400, "bad_request")

	// Disconnecting removes the client.
	c.res.Body.Close()
	deadline := time.Now().Add(2 * time.Second)
	for s.Events().Clients() != 0 && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	if n := s.Events().Clients(); n != 0 {
		t.Fatalf("%d clients after disconnect", n)
	}
}

// The server's read timeout (for slow request bodies) must not end a long event stream.
func TestEventStreamOutlivesReadTimeout(t *testing.T) {
	old := readTimeout
	readTimeout = 150 * time.Millisecond
	defer func() { readTimeout = old }()
	s := startServerWith(t, func(c *Config) { c.Heartbeat = 50 * time.Millisecond }, nil)
	c := openEvents(t, s)
	c.nextEvent(t, time.Second)
	end := time.Now().Add(500 * time.Millisecond)
	for time.Now().Before(end) {
		if ev := c.next(t, time.Second); ev.comment != "hb" {
			t.Fatalf("unexpected record %+v", ev)
		}
	}
	s.Events().Publish(events.Settings())
	if ev := c.nextEvent(t, time.Second); ev.name != "settings" {
		t.Fatalf("after the read timeout: %+v", ev)
	}
}

func TestEventStreamLimit(t *testing.T) {
	s := startServer(t)
	var conns []*sseConn
	for i := 0; i < events.DefaultMaxClients; i++ {
		c := openEvents(t, s)
		if c.res.StatusCode != 200 {
			t.Fatalf("stream %d: %d", i, c.res.StatusCode)
		}
		c.nextEvent(t, 2*time.Second)
		conns = append(conns, c)
	}
	c := openEvents(t, s)
	body, _ := io.ReadAll(c.res.Body)
	wantError(t, c.res, body, 503, "unavailable")
	conns[0].res.Body.Close()
	deadline := time.Now().Add(2 * time.Second)
	for s.Events().Clients() >= events.DefaultMaxClients && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	if c := openEvents(t, s); c.res.StatusCode != 200 {
		t.Fatalf("after a disconnect: %d", c.res.StatusCode)
	}
}

// A browser tab that stops reading must not slow down publishers or other tabs.
func TestSlowStreamDoesNotBlock(t *testing.T) {
	s := startServer(t)
	// A raw connection that sends the request and never reads.
	conn, err := net.Dial("tcp", "127.0.0.1:"+strconv.Itoa(s.Port()))
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	if _, err := io.WriteString(conn, "GET /api/events HTTP/1.1\r\nHost: 127.0.0.1:"+strconv.Itoa(s.Port())+"\r\n\r\n"); err != nil {
		t.Fatal(err)
	}
	fast := openEvents(t, s)
	fast.nextEvent(t, 2*time.Second)
	deadline := time.Now().Add(2 * time.Second)
	for s.Events().Clients() != 2 && time.Now().Before(deadline) {
		time.Sleep(5 * time.Millisecond)
	}
	// The fast tab reads in the background until it sees the marker event.
	gotMarker := make(chan error, 1)
	go func() {
		for {
			line, err := fast.br.ReadString('\n')
			if err != nil {
				gotMarker <- err
				return
			}
			if line == "event: folders\n" {
				gotMarker <- nil
				return
			}
		}
	}()
	big := make([]int64, 400) // ~2 KB per event: the slow socket's buffers fill quickly
	start := time.Now()
	for i := 0; i < 200; i++ {
		for j := 0; j < 50; j++ {
			s.Events().Publish(events.Assets(events.ReasonMarks, big, nil))
		}
		time.Sleep(time.Millisecond)
	}
	if d := time.Since(start); d > 5*time.Second {
		t.Fatalf("publishing took %v", d)
	}
	// The stalled stream is dropped once its queue overflows.
	deadline = time.Now().Add(5 * time.Second)
	for s.Events().Clients() != 1 && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	if n := s.Events().Clients(); n != 1 {
		t.Fatalf("%d clients; the stalled one was not dropped", n)
	}
	s.Events().Publish(events.Folders(events.FoldersCreate))
	select {
	case err := <-gotMarker:
		if err != nil {
			t.Fatalf("fast stream: %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("fast stream did not get the event")
	}
}

// ---- jobs API ------------------------------------------------------------------------------

func TestJobsAPI(t *testing.T) {
	s := startServer(t)
	hdr := withHeader(HeaderName, "1")
	res, body := do(t, s, "GET", "/api/jobs")
	if res.StatusCode != 200 || string(body) != `{"jobs":[]}` {
		t.Fatalf("empty list: %d %s", res.StatusCode, body)
	}
	release := make(chan struct{})
	logged := make(chan struct{})
	job, herr := s.StartJob(jobs.KindStorageApply, func(ctx context.Context, tk *jobs.Task) (any, error) {
		for i := 0; i < 250; i++ {
			tk.Infof("line %d", i)
		}
		close(logged)
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-release:
			return nil, nil
		}
	})
	if herr != nil {
		t.Fatal(herr)
	}
	// Exclusive kinds: 409 job_running naming the running job.
	_, herr = s.StartJob(jobs.KindStorageApply, func(context.Context, *jobs.Task) (any, error) { return nil, nil })
	if herr == nil || herr.Status != 409 || herr.Code != "job_running" || herr.Extra["job_id"] != job.ID {
		t.Fatalf("second apply: %+v", herr)
	}
	<-logged
	other, _ := s.StartJob(jobs.KindExport, func(context.Context, *jobs.Task) (any, error) { return "x", nil })
	_, _ = s.Jobs().Wait(context.Background(), other.ID)

	var list struct{ Jobs []jobs.Job }
	_, body = do(t, s, "GET", "/api/jobs")
	_ = json.Unmarshal(body, &list)
	if len(list.Jobs) != 2 || list.Jobs[0].ID != other.ID {
		t.Fatalf("list (newest first): %s", body)
	}
	_, body = do(t, s, "GET", "/api/jobs?state=running,queued&kind=storage_apply&kind=backup&limit=5")
	_ = json.Unmarshal(body, &list)
	if len(list.Jobs) != 1 || list.Jobs[0].ID != job.ID {
		t.Fatalf("filtered list: %s", body)
	}
	for q, param := range map[string]string{"state=paused": "state", "kind=import,nope": "kind", "state=": "state",
		"limit=0": "limit", "limit=501": "limit", "limit=x": "limit", "offset=1": "offset"} {
		res, body := do(t, s, "GET", "/api/jobs?"+q)
		if obj := wantError(t, res, body, 400, "bad_request"); obj["param"] != param {
			t.Errorf("%s: param %v", q, obj["param"])
		}
	}

	// Detail and log paging: the last 200 lines by default, then from log_after.
	var detail struct {
		Job     jobs.Job
		Log     []jobs.LogLine
		LogNext int `json:"log_next"`
	}
	res, body = do(t, s, "GET", "/api/jobs/"+job.ID)
	if err := json.Unmarshal(body, &detail); err != nil || res.StatusCode != 200 {
		t.Fatalf("detail: %d %s", res.StatusCode, body)
	}
	if detail.Job.ID != job.ID || len(detail.Log) != 200 || detail.Log[0].Msg != "line 50" || detail.LogNext != 250 {
		t.Fatalf("detail: %d lines, first %+v, next %d", len(detail.Log), detail.Log[0], detail.LogNext)
	}
	_, body = do(t, s, "GET", "/api/jobs/"+job.ID+"?log_after=248")
	_ = json.Unmarshal(body, &detail)
	if len(detail.Log) != 2 || detail.LogNext != 250 || detail.Log[1].Level != "info" {
		t.Fatalf("log_after: %s", body)
	}
	_, body = do(t, s, "GET", "/api/jobs/"+job.ID+"?log_after=250")
	if !strings.Contains(string(body), `"log":[]`) {
		t.Fatalf("log at the end: %s", body)
	}
	res, body = do(t, s, "GET", "/api/jobs/"+job.ID+"?log_after=-1")
	wantError(t, res, body, 400, "bad_request")
	for _, id := range []string{"j_99999", "bad.id", strings.Repeat("a", 65)} {
		res, body = do(t, s, "GET", "/api/jobs/"+id)
		wantError(t, res, body, 404, "job_not_found")
		res, body = do(t, s, "POST", "/api/jobs/"+id+"/cancel", hdr)
		wantError(t, res, body, 404, "job_not_found")
	}

	// Cancel: body rules, then the job is returned still running and ends cancelled.
	res, body = do(t, s, "POST", "/api/jobs/"+job.ID+"/cancel", hdr, withJSON(`{"force":true}`))
	if obj := wantError(t, res, body, 400, "bad_request"); obj["param"] != "force" {
		t.Fatalf("unknown body field: %s", body)
	}
	res, body = do(t, s, "POST", "/api/jobs/"+job.ID+"/cancel", hdr, func(r *http.Request) {
		r.Body = io.NopCloser(strings.NewReader("x"))
		r.ContentLength = 1
		r.Header.Set("Content-Type", "text/plain")
	})
	wantError(t, res, body, 415, "unsupported_media_type")
	res, body = do(t, s, "POST", "/api/jobs/"+job.ID+"/cancel", hdr, withJSON(`{}`))
	var cancelled struct{ Job jobs.Job }
	if err := json.Unmarshal(body, &cancelled); err != nil || res.StatusCode != 200 || cancelled.Job.ID != job.ID {
		t.Fatalf("cancel: %d %s", res.StatusCode, body)
	}
	got, _ := s.Jobs().Wait(context.Background(), job.ID)
	if got.State != jobs.Cancelled {
		t.Fatalf("after cancel: %+v", got)
	}
	res, body = do(t, s, "POST", "/api/jobs/"+job.ID+"/cancel", hdr)
	wantError(t, res, body, 409, "job_finished")
	res, body = do(t, s, "POST", "/api/jobs/"+job.ID+"/cancel")
	wantError(t, res, body, 403, "header_required")
	close(release)
}

func TestWriteJobStarted(t *testing.T) {
	s := startServerWith(t, nil, func(s *Server) {
		s.Handle("POST", "/api/backup/run", func(w http.ResponseWriter, r *http.Request, _ Params) {
			if herr := DecodeEmptyBody(r); herr != nil {
				WriteError(w, herr)
				return
			}
			job, herr := s.StartJob(jobs.KindBackup, func(ctx context.Context, _ *jobs.Task) (any, error) {
				<-ctx.Done()
				return nil, ctx.Err()
			})
			if herr != nil {
				WriteError(w, herr)
				return
			}
			WriteJobStarted(w, job, map[string]any{"note": "n"})
		})
		s.SetLibrary(fakeLibrary{})
	})
	res, body := do(t, s, "POST", "/api/backup/run", withHeader(HeaderName, "1"))
	var started map[string]any
	_ = json.Unmarshal(body, &started)
	if res.StatusCode != 202 || started["job_id"] == "" || started["note"] != "n" {
		t.Fatalf("start: %d %s", res.StatusCode, body)
	}
	res, body = do(t, s, "POST", "/api/backup/run", withHeader(HeaderName, "1"))
	if obj := wantError(t, res, body, 409, "job_running"); obj["job_id"] != started["job_id"] {
		t.Fatalf("job_running: %s", body)
	}
}

// ---- registration and the no_library gate -------------------------------------------------

type fakeLibrary struct {
	ready  error
	status *LibraryStatus
}

func (f fakeLibrary) Ready() error { return f.ready }
func (f fakeLibrary) Status(context.Context) (*LibraryStatus, error) {
	return f.status, nil
}

func TestHandleAndLibraryGate(t *testing.T) {
	hits := 0
	s := startServerWith(t, nil, func(s *Server) {
		s.Handle("GET", "/api/folders", func(w http.ResponseWriter, r *http.Request, _ Params) {
			hits++
			WriteJSON(w, 200, map[string]any{"folders": []any{}})
		})
		s.Handle("GET", "/api/assets/{id}", func(w http.ResponseWriter, r *http.Request, p Params) {
			WriteJSON(w, 200, map[string]any{"id": p["id"]})
		})
		s.Handle("GET", "/api/settings", func(w http.ResponseWriter, r *http.Request, _ Params) {
			WriteJSON(w, 200, s.Settings().Get().Settings)
		})
	})
	// No library: endpoints that need a catalog answer 409 no_library without running.
	res, body := do(t, s, "GET", "/api/folders")
	wantError(t, res, body, 409, "no_library")
	if hits != 0 {
		t.Fatal("handler ran without a library")
	}
	// Exempt endpoints run (docs/API.md 1.5), and unregistered ones still say 501.
	res, body = do(t, s, "GET", "/api/settings")
	if res.StatusCode != 200 || !strings.Contains(string(body), `"policy":"manual"`) {
		t.Fatalf("settings: %d %s", res.StatusCode, body)
	}
	res, body = do(t, s, "GET", "/api/assets/facets")
	wantError(t, res, body, 501, "not_implemented")

	if !s.Implemented("GET", "/api/folders") || s.Implemented("GET", "/api/assets/facets") {
		t.Fatal("Implemented")
	}
	path := "/mnt/w"
	last := time.Date(2026, 12, 10, 3, 0, 41, 500, time.UTC)
	s.SetLibrary(fakeLibrary{status: &LibraryStatus{LibraryID: "5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3", Schema: 1, Assets: 3,
		Roots: []RootStatus{{Role: "working", Path: &path, State: "online"}}, LastBackupAt: &last}})
	res, body = do(t, s, "GET", "/api/folders")
	if res.StatusCode != 200 || hits != 1 {
		t.Fatalf("with a library: %d %s", res.StatusCode, body)
	}
	if res, body = do(t, s, "GET", "/api/assets/42"); string(body) != `{"id":"42"}` {
		t.Fatalf("params: %d %s", res.StatusCode, body)
	}
	_, body = do(t, s, "GET", "/api/status")
	if !strings.Contains(string(body), `"library":{"library_id":"5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3","schema":1,"assets":3,"picked":0,"trashed":0,"inbox":{"count":0,"bytes":0},"roots":[{"role":"working","path":"/mnt/w","state":"online"}],"pending_ops":0,"held_demotions":0,"running_jobs":0,"last_backup_at":"2026-12-10T03:00:41Z"}`) {
		t.Fatalf("status with a library: %s", body)
	}
	// A library that is busy (restore) answers for itself.
	s.SetLibrary(fakeLibrary{ready: NewError(503, "unavailable", "a restore is running")})
	res, body = do(t, s, "GET", "/api/folders")
	wantError(t, res, body, 503, "unavailable")
	s.SetLibrary(fakeLibrary{ready: ErrNoLibrary})
	res, body = do(t, s, "GET", "/api/folders")
	wantError(t, res, body, 409, "no_library")
	s.SetLibrary(nil)
	_, body = do(t, s, "GET", "/api/status")
	if !strings.Contains(string(body), `"library":null`) {
		t.Fatalf("status after SetLibrary(nil): %s", body)
	}

	// Programming errors panic at registration.
	mustPanic := func(name string, f func()) {
		t.Helper()
		defer func() {
			if recover() == nil {
				t.Errorf("%s: no panic", name)
			}
		}()
		f()
	}
	h := func(http.ResponseWriter, *http.Request, Params) {}
	mustPanic("after Serve", func() { s.Handle("GET", "/api/keywords", h) })
	s2, err := New(Config{StateDir: t.TempDir(), CacheDir: t.TempDir(), Logger: log.New(io.Discard, "", 0)})
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Shutdown(context.Background())
	mustPanic("unknown pattern", func() { s2.Handle("GET", "/api/whatever", h) })
	mustPanic("pattern spelled differently", func() { s2.Handle("GET", "/api/assets/{asset}", h) })
	mustPanic("wrong method", func() { s2.Handle("POST", "/api/keywords", h) })
	mustPanic("C1 endpoint twice", func() { s2.Handle("GET", "/api/status", h) })
	mustPanic("nil handler", func() { s2.Handle("GET", "/api/keywords", nil) })
	s2.Handle("GET", "/api/keywords", h)
	mustPanic("second registration", func() { s2.Handle("GET", "/api/keywords", h) })
}

// ---- pipeline: body limit, panics, logging ------------------------------------------------

func TestBodyLimitPanicAndLog(t *testing.T) {
	logs := &syncBuffer{}
	s := startServerWith(t, func(c *Config) { c.Logger = log.New(logs, "", 0) }, func(s *Server) {
		s.Handle("POST", "/api/assets/marks", func(w http.ResponseWriter, r *http.Request, _ Params) {
			var v map[string]any
			if herr := DecodeJSONBody(r, &v, false); herr != nil {
				WriteError(w, herr)
				return
			}
			WriteJSON(w, 200, map[string]any{"ok": true})
		})
		s.Handle("GET", "/api/keywords", func(http.ResponseWriter, *http.Request, Params) { panic("kaboom") })
		s.Handle("GET", "/api/collections", func(w http.ResponseWriter, _ *http.Request, _ Params) {
			w.Header().Set("Content-Type", "application/json")
			w.WriteHeader(200)
			_, _ = w.Write([]byte(`{"partial":`))
			panic("half way")
		})
		s.SetLibrary(fakeLibrary{})
	})
	hdr := withHeader(HeaderName, "1")
	big := `{"x":"` + strings.Repeat("a", MaxJSONBody) + `"}`
	res, body := do(t, s, "POST", "/api/assets/marks", hdr, withJSON(big))
	wantError(t, res, body, 413, "too_large")
	// Without a Content-Length (chunked), the limit holds while reading.
	res, body = do(t, s, "POST", "/api/assets/marks", hdr, func(r *http.Request) {
		r.Body = io.NopCloser(strings.NewReader(big))
		r.ContentLength = -1
		r.Header.Set("Content-Type", "application/json")
	})
	wantError(t, res, body, 413, "too_large")
	res, _ = do(t, s, "POST", "/api/assets/marks", hdr, withJSON(`{"ids":[1]}`))
	if res.StatusCode != 200 {
		t.Fatalf("small body: %d", res.StatusCode)
	}

	res, body = do(t, s, "GET", "/api/keywords")
	wantError(t, res, body, 500, "internal_error")
	if strings.Contains(string(body), "kaboom") {
		t.Fatal("panic text leaked into the response")
	}
	// A panic after the response started aborts the connection instead of a truncated 200.
	req, _ := http.NewRequest("GET", "http://127.0.0.1:"+strconv.Itoa(s.Port())+"/api/collections", nil)
	if res, err := http.DefaultTransport.RoundTrip(req); err == nil {
		b, rerr := io.ReadAll(res.Body)
		res.Body.Close()
		if rerr == nil && json.Valid(b) {
			t.Fatalf("aborted response read as complete: %s", b)
		}
	}
	// The server still works.
	if res, _ := do(t, s, "GET", "/api/status"); res.StatusCode != 200 {
		t.Fatal("server broken after panics")
	}
	out := logs.String()
	for _, want := range []string{"panic in GET /api/keywords: kaboom", "GET /api/keywords 500", "POST /api/assets/marks 413",
		"POST /api/assets/marks 200", "panic in GET /api/collections: half way"} {
		if !strings.Contains(out, want) {
			t.Errorf("log lacks %q:\n%s", want, out)
		}
	}
	if strings.Contains(out, "GET /api/status 200") {
		t.Errorf("successful GETs are logged by default:\n%s", out)
	}
}

// Every error code the server packages use is listed in docs/API.md section 11.
func TestErrorCodesInContract(t *testing.T) {
	doc, err := os.ReadFile("../../docs/API.md")
	if err != nil {
		t.Fatal(err)
	}
	text := string(doc)
	start, end := strings.Index(text, "## 11. Error codes"), strings.Index(text, "## 12.")
	known := map[string]bool{}
	for _, m := range regexp.MustCompile("`([a-z_]+)`").FindAllStringSubmatch(text[start:end], -1) {
		known[m[1]] = true
	}
	files, _ := filepath.Glob("*.go")
	sub, _ := filepath.Glob("*/*.go")
	files = append(files, sub...)
	used := regexp.MustCompile(`(?:NewError\([^,]+,\s*|Code:\s*|code\s*=\s*)"([a-z_]+)"`)
	n := 0
	for _, f := range files {
		if strings.HasSuffix(f, "_test.go") {
			continue
		}
		src, _ := os.ReadFile(f)
		for _, m := range used.FindAllStringSubmatch(string(src), -1) {
			n++
			if !known[m[1]] {
				t.Errorf("%s uses error code %q, which docs/API.md section 11 does not list", f, m[1])
			}
		}
	}
	for _, c := range []string{jobs.CodeInterrupted, jobs.CodeCancelled, jobs.CodeInternal} {
		if !known[c] {
			t.Errorf("jobs code %q not in the contract", c)
		}
	}
	if n < 20 {
		t.Fatalf("only %d codes found; the pattern is broken", n)
	}
}

// The listener is 127.0.0.1 only: the port is not reachable on any other address of this host.
func TestNotReachableFromOtherAddresses(t *testing.T) {
	s := startServer(t)
	addrs, err := net.InterfaceAddrs()
	if err != nil {
		t.Skip(err)
	}
	tried := 0
	for _, a := range addrs {
		ipn, ok := a.(*net.IPNet)
		if !ok || ipn.IP.IsLoopback() || ipn.IP.IsLinkLocalUnicast() {
			continue
		}
		tried++
		conn, err := net.DialTimeout("tcp", net.JoinHostPort(ipn.IP.String(), strconv.Itoa(s.Port())), time.Second)
		if err == nil {
			conn.Close()
			t.Errorf("port %d reachable on %s", s.Port(), ipn.IP)
		}
	}
	for _, ip := range []string{"::1"} {
		if conn, err := net.DialTimeout("tcp", net.JoinHostPort(ip, strconv.Itoa(s.Port())), time.Second); err == nil {
			conn.Close()
			t.Errorf("port reachable on %s", ip)
		}
	}
	t.Logf("checked %d non-loopback addresses", tried)
}

// Shutdown ends event streams, interrupts running jobs (persisted as such) and refuses requests.
func TestShutdown(t *testing.T) {
	state := t.TempDir()
	s, err := New(Config{StateDir: state, CacheDir: t.TempDir(), Logger: log.New(io.Discard, "", 0)})
	if err != nil {
		t.Fatal(err)
	}
	if err := s.Listen(); err != nil {
		t.Fatal(err)
	}
	served := make(chan error, 1)
	go func() { served <- s.Serve() }()
	c := openEvents(t, s)
	c.nextEvent(t, 2*time.Second)
	job, _ := s.StartJob(jobs.KindImport, func(ctx context.Context, _ *jobs.Task) (any, error) {
		<-ctx.Done()
		return nil, ctx.Err()
	})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	start := time.Now()
	if err := s.Shutdown(ctx); err != nil {
		t.Fatal(err)
	}
	if d := time.Since(start); d > 2*time.Second {
		t.Fatalf("shutdown took %v (an open event stream must not hold it)", d)
	}
	if err := <-served; err != nil {
		t.Fatal(err)
	}
	if _, err := io.ReadAll(c.br); err != nil && !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("stream end: %v", err)
	}
	j, _ := s.Jobs().Get(job.ID)
	if j.State != jobs.Failed || j.Error == nil || j.Error.Code != "interrupted" {
		t.Fatalf("job after shutdown: %+v", j)
	}
	jm, err := jobs.New(jobs.Options{Dir: filepath.Join(state, "jobs"), Logf: func(string, ...any) {}})
	if err != nil {
		t.Fatal(err)
	}
	if j, _ := jm.Get(job.ID); j.State != jobs.Failed || j.Error.Code != "interrupted" {
		t.Fatalf("persisted job: %+v", j)
	}
	if _, herr := s.StartJob(jobs.KindBackup, nil); herr == nil || herr.Code != "unavailable" {
		t.Fatalf("start after shutdown: %+v", herr)
	}
}

// OnInput sees requests to endpoints with methods other than GET and HEAD (the idle policy of
// docs/API.md 10), not reads, refused requests or unknown paths.
func TestOnInput(t *testing.T) {
	var n atomic.Int32
	s := startServerWith(t, nil, func(s *Server) {
		s.OnInput(func() { n.Add(1) })
	})
	do(t, s, "GET", "/api/status")
	do(t, s, "GET", "/api/jobs")
	h := withHeader("X-OKPhotos", "1")
	do(t, s, "POST", "/api/nowhere", h)
	do(t, s, "POST", "/api/jobs/j_99999/cancel") // refused by the guard
	if got := n.Load(); got != 0 {
		t.Fatalf("reads counted as input: %d", got)
	}
	do(t, s, "POST", "/api/jobs/j_99999/cancel", h)
	do(t, s, "PUT", "/api/settings", h)
	if got := n.Load(); got != 2 {
		t.Fatalf("input count %d, want 2", got)
	}
	s.OnInput(nil)
	do(t, s, "PUT", "/api/settings", h)
	if got := n.Load(); got != 2 {
		t.Fatalf("input after OnInput(nil): %d", got)
	}
}
