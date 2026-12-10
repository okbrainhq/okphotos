package events

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"
)

func quietHub(opts Options) *Hub {
	opts.Logf = func(string, ...any) {}
	return NewHub(opts)
}

// recv waits for queued messages on a client.
func recv(t *testing.T, c *Client, n int, timeout time.Duration) []*Message {
	t.Helper()
	var out []*Message
	deadline := time.After(timeout)
	for len(out) < n {
		select {
		case <-c.Wake():
			out = append(out, c.Take()...)
		case <-deadline:
			t.Fatalf("got %d messages, want %d", len(out), n)
		}
	}
	return out
}

func TestDeliveryAndFraming(t *testing.T) {
	h := quietHub(Options{})
	c, helloID, err := h.Subscribe()
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	h.Publish(Assets(ReasonMarks, []int64{1, 2}, []int64{7}))
	h.Publish(Settings())
	h.Publish(Folders(FoldersCreate))
	msgs := recv(t, c, 3, time.Second)
	last := helloID
	for _, m := range msgs {
		if m.ID <= last {
			t.Fatalf("ids not increasing: %d after %d", m.ID, last)
		}
		last = m.ID
	}
	var buf bytes.Buffer
	if _, err := msgs[0].WriteTo(&buf); err != nil {
		t.Fatal(err)
	}
	want := "id: " + strconv.FormatUint(msgs[0].ID, 10) + "\nevent: assets\ndata: {\"reason\":\"marks\",\"ids\":[1,2],\"folder_ids\":[7]}\n\n"
	if buf.String() != want {
		t.Fatalf("framing:\n%q\nwant\n%q", buf.String(), want)
	}
	if string(msgs[1].Data) != "{}" || msgs[1].Name != NameSettings {
		t.Fatalf("settings event: %s %s", msgs[1].Name, msgs[1].Data)
	}
}

func TestPayloadShapes(t *testing.T) {
	ids := make([]int64, MaxAssetIDs+1)
	path := "/mnt/x"
	cases := []struct {
		e    Event
		want string
	}{
		{Assets(ReasonImport, ids, nil), `{"reason":"import","ids":null,"folder_ids":[]}`},
		{Assets(ReasonTrash, nil, []int64{3}), `{"reason":"trash","ids":null,"folder_ids":[3]}`},
		{Root(RootData{Role: "picked", Path: &path, State: "offline", Since: time.Date(2026, 12, 10, 7, 40, 9, 123, time.FixedZone("x", 3600))}),
			`{"role":"picked","path":"/mnt/x","state":"offline","since":"2026-12-10T06:40:09Z","error":null}`},
		{Develop("s1", "ready", nil, true), `{"session":"s1","state":"ready","error":null,"full_res":true}`},
		{Job("j_00001", map[string]any{"id": "j_00001"}, false), `{"job":{"id":"j_00001"}}`},
		{Batch(BatchData{BatchID: 4, Phase: "copy"}), `{"batch_id":4,"job_id":null,"total":0,"done":0,"failed":0,"running":0,"retrying":0,"blocked":0,"bytes_done":0,"bytes_total":0,"phase":"copy"}`},
		{Backup(BackupData{State: "idle"}), `{"state":"idle","last":null,"next_at":null,"error":null}`},
	}
	for _, c := range cases {
		b, err := json.Marshal(c.e.Data)
		if err != nil || string(b) != c.want {
			t.Errorf("%s: %s (%v)\nwant %s", c.e.Name, b, err, c.want)
		}
		if _, ok := policies[c.e.Name]; !ok {
			t.Errorf("%s has no policy", c.e.Name)
		}
	}
	for _, n := range Names {
		if _, ok := policies[n]; !ok && n != NameHello {
			t.Errorf("event %s has no policy", n)
		}
	}
}

// A job's progress is limited to 4 events per second, the newest value wins and the terminal
// state is always delivered.
func TestJobThrottle(t *testing.T) {
	h := quietHub(Options{})
	c, _, _ := h.Subscribe()
	defer c.Close()
	h.Publish(Job("j_1", 0, false))
	got := recv(t, c, 1, time.Second) // the first goes out at once
	for i := 1; i < 100; i++ {
		h.Publish(Job("j_1", i, false))
	}
	time.Sleep(400 * time.Millisecond)
	got = append(got, c.Take()...)
	// The newest of the rest when the interval ends.
	if len(got) != 2 || string(got[0].Data) != `{"job":0}` || string(got[1].Data) != `{"job":99}` {
		t.Fatalf("throttled progress: %v", datas(got))
	}
	h.Publish(Job("j_1", 100, false)) // inside a new interval: held
	h.Publish(Job("j_1", "done", true))
	got = recv(t, c, 1, time.Second)
	time.Sleep(300 * time.Millisecond)
	got = append(got, c.Take()...)
	if len(got) != 1 || string(got[0].Data) != `{"job":"done"}` {
		t.Fatalf("final: %v", datas(got))
	}
	// Another job is throttled independently.
	h.Publish(Job("j_2", 1, false))
	if got := recv(t, c, 1, time.Second); string(got[0].Data) != `{"job":1}` {
		t.Fatalf("second job: %v", datas(got))
	}
}

func TestOpRateLimit(t *testing.T) {
	h := quietHub(Options{})
	c, _, _ := h.Subscribe()
	defer c.Close()
	for i := 0; i < 50; i++ {
		h.Publish(Op(i))
	}
	time.Sleep(50 * time.Millisecond)
	if got := c.Take(); len(got) != 10 {
		t.Fatalf("op events in one second: %d, want 10", len(got))
	}
}

func datas(ms []*Message) []string {
	var out []string
	for _, m := range ms {
		out = append(out, m.Name+" "+string(m.Data))
	}
	return out
}

// A client that does not read gets its keyed events coalesced; once its queue overflows it is
// disconnected. Publishers never wait for it.
func TestSlowClientCoalescesThenDisconnects(t *testing.T) {
	h := quietHub(Options{QueueSize: 8})
	slow, _, _ := h.Subscribe()
	defer slow.Close()
	fast, _, _ := h.Subscribe()
	defer fast.Close()
	go func() { // a reader that keeps up with the coalescing part
		for range fast.Wake() {
			fast.Take()
		}
	}()

	// Coalescing: root events keyed by role replace the queued one of the same role.
	for i := 0; i < 20; i++ {
		h.Publish(Root(RootData{Role: "working", State: "offline"}))
		h.Publish(Root(RootData{Role: "picked", State: "online"}))
	}
	q := slow.Take()
	if len(q) != 2 || q[0].ID >= q[1].ID {
		t.Fatalf("coalesced queue: %v", datas(q))
	}

	fast.Close()
	// Overflow: assets events are never coalesced.
	start := time.Now()
	var wg sync.WaitGroup
	for g := 0; g < 4; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 10000; i++ {
				h.Publish(Assets(ReasonMarks, []int64{int64(i)}, nil))
			}
		}()
	}
	wg.Wait()
	if d := time.Since(start); d > 5*time.Second {
		t.Fatalf("publishing 40000 events took %v", d)
	}
	select {
	case <-slow.Done():
	case <-time.After(time.Second):
		t.Fatal("slow client was not disconnected")
	}
	if slow.Reason() != "overflow" {
		t.Fatalf("reason %q", slow.Reason())
	}
	// An overflowed client stops counting against the limit at once.
	if n := h.Clients(); n != 0 {
		t.Fatalf("clients after the overflow: %d", n)
	}
}

func TestMaxClientsAndClose(t *testing.T) {
	h := quietHub(Options{MaxClients: 2})
	a, _, err1 := h.Subscribe()
	b, _, err2 := h.Subscribe()
	if err1 != nil || err2 != nil {
		t.Fatal(err1, err2)
	}
	if _, _, err := h.Subscribe(); !errors.Is(err, ErrTooManyClients) {
		t.Fatalf("third: %v", err)
	}
	a.Close()
	a.Close() // idempotent
	c, _, err := h.Subscribe()
	if err != nil {
		t.Fatalf("after a close: %v", err)
	}
	h.Publish(Plan(PlanData{PlanID: "p"}))
	h.Publish(Plan(PlanData{PlanID: "q"})) // held by the 1 s throttle
	h.Close()
	for _, cl := range []*Client{b, c} {
		select {
		case <-cl.Done():
		default:
			t.Fatal("client not closed by Close")
		}
	}
	if _, _, err := h.Subscribe(); !errors.Is(err, ErrClosed) {
		t.Fatalf("subscribe after close: %v", err)
	}
	h.Publish(Settings())               // no panic, no effect
	time.Sleep(1100 * time.Millisecond) // the held plan event must not fire into a closed hub
}

type bufWriter struct {
	mu      sync.Mutex
	buf     bytes.Buffer
	flushes int
	fail    bool
}

func (w *bufWriter) Write(b []byte) (int, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.fail {
		return 0, errors.New("broken pipe")
	}
	return w.buf.Write(b)
}

func (w *bufWriter) Flush() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	w.flushes++
	return nil
}

func (w *bufWriter) String() string {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.buf.String()
}

func TestStreamHelloHeartbeatAndEnd(t *testing.T) {
	h := quietHub(Options{})
	c, id, _ := h.Subscribe()
	defer c.Close()
	hello, err := Hello(id, HelloData{API: 1, ServerTime: time.Date(2026, 12, 10, 1, 2, 3, 4, time.UTC), Status: map[string]any{"app": "okphotos"}, Jobs: []any{}})
	if err != nil {
		t.Fatal(err)
	}
	w := &bufWriter{}
	ctx, cancel := context.WithCancel(context.Background())
	ended := make(chan error, 1)
	go func() { ended <- c.Stream(ctx, w, hello, 50*time.Millisecond) }()
	time.Sleep(130 * time.Millisecond)
	h.Publish(Folders(FoldersCounts))
	time.Sleep(30 * time.Millisecond)
	cancel()
	if err := <-ended; !errors.Is(err, context.Canceled) {
		t.Fatalf("stream ended with %v", err)
	}
	out := w.String()
	wantHello := "id: " + strconv.FormatUint(id, 10) + "\nevent: hello\ndata: {\"api\":1,\"server_time\":\"2026-12-10T01:02:03Z\",\"status\":{\"app\":\"okphotos\"},\"jobs\":[]}\n\n"
	if !strings.HasPrefix(out, "retry: 2000\n\n"+wantHello) {
		t.Fatalf("stream start:\n%s", out)
	}
	if n := strings.Count(out, ": hb\n\n"); n < 2 {
		t.Fatalf("%d heartbeats in 130 ms at 50 ms:\n%s", n, out)
	}
	if !strings.Contains(out, "event: folders\ndata: {\"reason\":\"counts\"}\n\n") {
		t.Fatalf("event missing:\n%s", out)
	}
	// Every record is well formed.
	sc := bufio.NewScanner(strings.NewReader(out))
	for sc.Scan() {
		line := sc.Text()
		if line != "" && !strings.HasPrefix(line, "id: ") && !strings.HasPrefix(line, "event: ") &&
			!strings.HasPrefix(line, "data: {") && line != ": hb" && line != "retry: 2000" {
			t.Fatalf("unexpected line %q", line)
		}
	}

	// The hub ending the client ends the stream; a write error ends it too.
	c2, id2, _ := h.Subscribe()
	hello2, _ := Hello(id2, HelloData{API: 1})
	go func() { ended <- c2.Stream(context.Background(), &bufWriter{}, hello2, time.Hour) }()
	time.Sleep(20 * time.Millisecond)
	c2.Close()
	if err := <-ended; err != nil {
		t.Fatalf("stream after Close: %v", err)
	}
	c3, id3, _ := h.Subscribe()
	defer c3.Close()
	hello3, _ := Hello(id3, HelloData{API: 1})
	if err := c3.Stream(context.Background(), &bufWriter{fail: true}, hello3, time.Hour); err == nil {
		t.Fatal("write error not reported")
	}
}
