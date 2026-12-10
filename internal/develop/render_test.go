package develop

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"image/jpeg"
	"sort"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/imaging"
)

// Frames of every format and scale come back at the requested size, with the contract's
// headers, and an rgba8 frame is byte-identical to a direct render of the same base.
func TestRenderFrames(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(6000, 4000, "")
	o := e.open(id)
	if o.Base == nil || o.Base.Scale != 2 || o.Base.Width != 3000 || o.Base.Height != 2000 {
		t.Fatalf("base %+v", o.Base)
	}
	if o.Size == nil || *o.Size != (sizeJSON{6000, 4000}) || *o.Full != (sizeJSON{6000, 4000}) {
		t.Fatalf("size %+v full %+v", o.Size, o.Full)
	}
	if !o.Caps.Develop || !o.Caps.FullRes || o.Caps.Lens == nil || string(o.Params) != "null" ||
		!bytes.Equal(o.Defaults, imaging.DefaultParams()) {
		t.Fatalf("open %+v", o)
	}
	s := *o.Session

	cases := []struct {
		name   string
		params any
		view   map[string]any
		format string
		scale  int
	}{
		{"preview rgba8", nil, view(0, 0, 1, 1, 1024, 683), "", 2},
		{"preview jpeg", map[string]any{"exposure": 0.5}, view(0, 0, 1, 1, 1500, 1000), "jpeg", 2},
		{"exactly the preview density", nil, view(0, 0, 1, 1, 3000, 2000), "rgba8", 2},
		{"1:1 zoom from scale 1", nil, view(0.4, 0.4, 0.1, 0.1, 600, 400), "rgba8", 1},
		{"zoom jpeg", map[string]any{"rotate": 90}, view(0.5, 0.5, 0.25, 0.25, 1000, 1500), "jpeg", 1},
		{"crop tool view", map[string]any{"crop": map[string]any{"x": 0.25, "y": 0, "w": 0.5, "h": 1, "angle": 0}}, view(0, 0, 1, 1, 900, 600, "no_crop"), "", 2},
		{"tiny", nil, view(0.9, 0.9, 0.1, 0.1, 1, 1), "", 2},
	}
	for i, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			res, body := e.do("POST", "/api/develop/render", renderBody(s, int64(i), c.params, c.view, c.format))
			if res.StatusCode != 200 {
				t.Fatalf("status %d: %s", res.StatusCode, body)
			}
			ow, oh := c.view["out_w"].(int), c.view["out_h"].(int)
			h := res.Header
			if h.Get("X-OKPhotos-Width") != strconv.Itoa(ow) || h.Get("X-OKPhotos-Height") != strconv.Itoa(oh) ||
				h.Get("X-OKPhotos-Seq") != strconv.Itoa(i) || h.Get("X-OKPhotos-Scale") != strconv.Itoa(c.scale) ||
				h.Get("Cache-Control") != "no-store" {
				t.Fatalf("headers %v", h)
			}
			if c.format == "jpeg" {
				if h.Get("Content-Type") != "image/jpeg" || h.Get("X-OKPhotos-Format") != "jpeg" {
					t.Fatalf("headers %v", h)
				}
				img, err := jpeg.Decode(bytes.NewReader(body))
				if err != nil || img.Bounds().Dx() != ow || img.Bounds().Dy() != oh {
					t.Fatalf("jpeg %v %v", img, err)
				}
				return
			}
			if h.Get("Content-Type") != "application/octet-stream" || h.Get("X-OKPhotos-Format") != "rgba8" || len(body) != ow*oh*4 {
				t.Fatalf("rgba8: %v, %d bytes", h, len(body))
			}
			for p := 3; p < len(body); p += 4 {
				if body[p] != 255 {
					t.Fatal("alpha is not 255")
				}
			}
		})
	}

	// The frame equals a render of the same synthetic base done directly through the bridge.
	res, body := e.do("POST", "/api/develop/render", renderBody(s, 100, map[string]any{"contrast": 30}, view(0.1, 0.2, 0.5, 0.5, 700, 500), ""))
	if res.StatusCode != 200 {
		t.Fatalf("%d %s", res.StatusCode, body)
	}
	img, err := e.srv.Core().OpenSynthetic(6000, 4000)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	base, err := img.Build(context.Background(), 2, 0x7)
	if err != nil {
		t.Fatal(err)
	}
	defer base.Close()
	p, _ := imaging.ParseParams([]byte(`{"contrast":30}`))
	want := make([]byte, 700*500*4)
	if err := base.Render(context.Background(), p, imaging.View{X: 0.1, Y: 0.2, W: 0.5, H: 0.5, OutW: 700, OutH: 500}, imaging.RGBA8, want, 2800); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(body, want) {
		t.Fatal("HTTP frame differs from a direct render")
	}

	// The stored edit is what params: null renders.
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", id), map[string]any{"params": map[string]any{"contrast": 30}}, 200, nil)
	res, stored := e.do("POST", "/api/develop/render", renderBody(s, 101, nil, view(0.1, 0.2, 0.5, 0.5, 700, 500), ""))
	if res.StatusCode != 200 || !bytes.Equal(stored, want) {
		t.Fatalf("params null does not render the stored edit (%d)", res.StatusCode)
	}

	// Bases are shared: a second session on an asset of the same size uses the same source.
	id2 := e.asset(6000, 4000, "")
	o2 := e.open(id2)
	e.ok("POST", "/api/develop/render", renderBody(*o2.Session, 0, nil, view(0, 0, 1, 1, 300, 200), ""), 200, nil)
	if st := e.m.Stats(); st.Sources != 1 {
		t.Fatalf("sources %d, want 1 shared", st.Sources)
	}
}

// API errors of render, histogram and wb-pick (API.md 6.3, 6.4, 1.4).
func TestRenderErrors(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(800, 600, "")
	s := *e.open(id).Session
	v := view(0, 0, 1, 1, 100, 75)

	obj := e.apiErr("POST", "/api/develop/render", renderBody(s, 1, map[string]any{"exposure": 9}, v, ""), 400, "bad_params")
	if obj["field"] != "exposure" {
		t.Fatalf("field %v", obj["field"])
	}
	obj = e.apiErr("POST", "/api/develop/render", renderBody(s, 1, map[string]any{"wb": map[string]any{"kelvin": 1}}, v, ""), 400, "bad_params")
	if obj["field"] != "wb.kelvin" {
		t.Fatalf("field %v", obj["field"])
	}
	for _, c := range []struct {
		body  any
		param string
	}{
		{renderBody(s, 1, nil, view(0, 0, 1, 1, 0, 75), ""), "view.out_w"},
		{renderBody(s, 1, nil, view(0, 0, 1, 1, 100, 9000), ""), "view.out_h"},
		{renderBody(s, 1, nil, view(0.5, 0, 0.6, 1, 100, 75), ""), "view.w"},
		{renderBody(s, 1, nil, view(0, 0, 1, 0, 100, 75), ""), "view.h"},
		{renderBody(s, 1, nil, view(0, 0, 1, 1, 100, 75, "zoom"), ""), "view.flags"},
		{renderBody(s, 1, nil, map[string]any{"w": 1, "h": 1, "out_w": 10, "out_h": 10, "nope": 1}, ""), "view.nope"},
		{renderBody(s, 1, nil, map[string]any{"w": 1, "h": 1, "out_w": "10", "out_h": 10}, ""), "view.out_w"},
		{renderBody(s, 1, nil, v, "png"), "fmt"},
		{map[string]any{"session": s, "params": nil, "view": v}, "seq"},
		{map[string]any{"session": s, "seq": -1, "view": v}, "seq"},
		{map[string]any{"session": s, "seq": 1.5, "view": v}, "seq"},
		{map[string]any{"seq": 1, "view": v}, "session"},
		{map[string]any{"session": s, "seq": 1}, "view"},
		{map[string]any{"session": s, "seq": 1, "view": v, "extra": true}, "extra"},
		{map[string]any{"session": s, "seq": 1, "view": v, "params": []int{1}}, "params"},
		{map[string]any{"session": s, "seq": 1, "view": v, "fmt": "jpeg", "quality": 0}, "quality"},
	} {
		obj := e.apiErr("POST", "/api/develop/render", c.body, 400, "bad_request")
		if obj["param"] != c.param {
			t.Fatalf("%v: param %v, want %s", c.body, obj["param"], c.param)
		}
	}
	e.apiErr("POST", "/api/develop/render", renderBody("s_nope", 1, nil, v, ""), 404, "session_gone")
	e.apiErr("POST", "/api/develop/histogram", map[string]any{"session": "s_nope", "seq": 1}, 404, "session_gone")
	e.apiErr("POST", "/api/develop/histogram", map[string]any{"session": s}, 400, "bad_request")
	obj = e.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": s, "x": 0.5, "y": 0.5}, 501, "not_implemented")
	if obj["owner"] != "A3" {
		t.Fatalf("wb-pick owner %v", obj["owner"])
	}
	e.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": s, "x": 2, "y": 0.5}, 400, "bad_request")
	e.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": "s_x", "x": 0.5, "y": 0.5}, 404, "session_gone")
	e.apiErr("POST", "/api/develop/open", map[string]any{"id": 999999}, 404, "asset_not_found")
	e.apiErr("POST", "/api/develop/open", map[string]any{}, 400, "bad_request")
	e.apiErr("POST", "/api/develop/open", `{"id": 1`, 400, "invalid_json")

	// An asset that cannot be developed: 200 with develop false and no session.
	bad := e.asset(800, 600, "video")
	var o openResp
	e.ok("POST", "/api/develop/open", map[string]any{"id": bad}, 200, &o)
	if o.Session != nil || o.Caps.Develop || o.Caps.Reason == nil || *o.Caps.Reason != "video" || o.Base != nil ||
		string(o.Defaults) != "null" || o.Caps.Lens != nil || o.Caps.FullRes {
		t.Fatalf("undevelopable open %+v", o)
	}
}

// Latest wins: a newer request cancels the slow one in flight, which answers 409 superseded
// quickly and frees its worker; a lower seq is refused at once; an aborted request stops too.
func TestLatestWinsCancel(t *testing.T) {
	e := newEnv(t, Options{Workers: 1})
	id := e.asset(2000, 2000, "")
	o := e.open(id)
	if o.Base.Scale != 1 {
		t.Fatalf("scale %d", o.Base.Scale)
	}
	s := *o.Session
	heavy := map[string]any{"saturation": 30, "vibrance": 40, "contrast": 20, "shadows": 30, "highlights": -20,
		"hsl": map[string]any{"h": []int{10, 0, 0, 20, 0, 0, 0, 0}, "s": []int{0, 0, 0, 0, 0, 0, 0, 0}, "l": []int{0, 0, 0, 0, 0, 0, 0, 0}}}
	big := view(0, 0, 0.5, 0.5, 6144, 6144) // an upscaled 6144 x 6144 frame: seconds of scalar work
	small := view(0, 0, 1, 1, 200, 200)

	// Warm up: the preview base is ready.
	e.ok("POST", "/api/develop/render", renderBody(s, 1, nil, small, ""), 200, nil)

	type answer struct {
		status int
		body   []byte
		at     time.Time
	}
	slow := make(chan answer, 1)
	start := time.Now()
	go func() {
		res, b, err := e.doCtx(context.Background(), "POST", "/api/develop/render", renderBody(s, 10, heavy, big, ""))
		if err != nil {
			slow <- answer{status: -1, body: []byte(err.Error())}
			return
		}
		slow <- answer{res.StatusCode, b, time.Now()}
	}()
	waitFor(t, 10*time.Second, "the slow render to occupy the worker", func() bool { return e.m.Stats().WorkersBusy == 1 })
	time.Sleep(50 * time.Millisecond)

	// A lower seq is refused at once.
	e.apiErr("POST", "/api/develop/render", renderBody(s, 9, nil, small, ""), 409, "superseded")

	sent := time.Now()
	res, body := e.do("POST", "/api/develop/render", renderBody(s, 11, nil, small, ""))
	newer := time.Since(sent)
	a := <-slow
	if a.status != 409 || !bytes.Contains(a.body, []byte(`"superseded"`)) {
		t.Fatalf("slow render answered %d %.200s after %v", a.status, a.body, time.Since(start))
	}
	if res.StatusCode != 200 || len(body) != 200*200*4 {
		t.Fatalf("newer render: %d", res.StatusCode)
	}
	cancelLatency := a.at.Sub(sent)
	t.Logf("slow render superseded %v after the newer request was sent; the newer one took %v with 1 worker", cancelLatency, newer)
	if cancelLatency > time.Second {
		t.Fatalf("cancel took %v", cancelLatency)
	}
	if st := e.m.Stats(); st.WorkersBusy != 0 || st.WorkersPeak != 1 {
		t.Fatalf("workers after: %+v", st)
	}

	// Aborting the HTTP request cancels the render as well.
	ctx, cancel := context.WithCancel(context.Background())
	go func() {
		_, _, _ = e.doCtx(ctx, "POST", "/api/develop/render", renderBody(s, 20, heavy, big, ""))
	}()
	waitFor(t, 10*time.Second, "the aborted render to start", func() bool { return e.m.Stats().WorkersBusy == 1 })
	time.Sleep(30 * time.Millisecond)
	cancel()
	waitFor(t, time.Second, "the aborted render to release its worker", func() bool { return e.m.Stats().WorkersBusy == 0 })

	// Closing the session ends a render in flight with session_gone.
	go func() {
		res, b, err := e.doCtx(context.Background(), "POST", "/api/develop/render", renderBody(s, 30, heavy, big, ""))
		if err != nil {
			slow <- answer{status: -1, body: []byte(err.Error())}
			return
		}
		slow <- answer{res.StatusCode, b, time.Now()}
	}()
	waitFor(t, 10*time.Second, "the render to start", func() bool { return e.m.Stats().WorkersBusy == 1 })
	e.ok("POST", "/api/develop/close", map[string]any{"session": s}, 200, nil)
	if a := <-slow; a.status != 404 || !bytes.Contains(a.body, []byte(`"session_gone"`)) {
		t.Fatalf("render on a closed session: %d %s", a.status, a.body)
	}
}

// Many tabs at once, each with its own photo, stay within the worker pool, the base-cache cap
// and the session limit. With twelve tabs, sessions beyond four are closed least recently
// used first and their tabs reopen them (thrashing, as the contract implies); with four tabs
// every render succeeds.
func TestManySessionsWithinLimits(t *testing.T) {
	const capBytes = 64 << 20
	e := newEnv(t, Options{Workers: 2, BaseCacheBytes: capBytes, BaseIdle: time.Hour, ReadyTimeout: 10 * time.Second})
	run := func(tabs int) (statuses map[int]int, scales map[string]int) {
		var ids []int64
		for i := 0; i < tabs; i++ {
			ids = append(ids, e.asset(2400+16*i, 1600+16*i, ""))
		}
		var mu sync.Mutex
		statuses, scales = map[int]int{}, map[string]int{}
		var wg sync.WaitGroup
		for g := 0; g < tabs; g++ {
			wg.Add(1)
			go func(g int) {
				defer wg.Done()
				session := ""
				for j := 0; j < 8; j++ {
					if session == "" {
						var o openResp
						if res, b := e.do("POST", "/api/develop/open", map[string]any{"id": ids[g]}); res.StatusCode != 200 {
							t.Errorf("open: %d %s", res.StatusCode, b)
							return
						} else if err := json.Unmarshal(b, &o); err != nil {
							t.Error(err)
							return
						}
						session = *o.Session
					}
					v := view(0, 0, 1, 1, 640, 427)
					if j%2 == 1 {
						v = view(0.3, 0.3, 0.2, 0.2, 480, 320) // wants scale 1, which does not always fit
					}
					res, b := e.do("POST", "/api/develop/render", renderBody(session, int64(j), nil, v, ""))
					mu.Lock()
					statuses[res.StatusCode]++
					if res.StatusCode == 200 {
						scales[res.Header.Get("X-OKPhotos-Scale")]++
					}
					mu.Unlock()
					switch res.StatusCode {
					case 200:
					case 404: // closed as least recently used: reopen
						session = ""
					default:
						t.Errorf("render: %d %s", res.StatusCode, b)
					}
					if st := e.m.Stats(); st.WorkersBusy > 2 || st.BaseBytes > capBytes || st.Sessions > 4 {
						t.Errorf("limits exceeded: %+v", st)
					}
				}
			}(g)
		}
		wg.Wait()
		return statuses, scales
	}
	statuses, scales := run(12)
	t.Logf("12 tabs: statuses %v, scales %v, stats %+v", statuses, scales, e.m.Stats())
	statuses, scales = run(4)
	t.Logf("4 tabs: statuses %v, scales %v, stats %+v", statuses, scales, e.m.Stats())
	if statuses[200] != 4*8 {
		t.Fatalf("4 tabs: %v", statuses)
	}
	if st := e.m.Stats(); st.WorkersPeak > 2 || st.BaseBytesPeak > capBytes || st.Sessions > 4 {
		t.Fatalf("limits exceeded: %+v", st)
	}
}

func TestHistogram(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(3000, 2000, "")
	s := *e.open(id).Session
	var h struct {
		Seq    int64    `json:"seq"`
		Bins   int      `json:"bins"`
		Pixels int64    `json:"pixels"`
		R      []uint32 `json:"r"`
		G      []uint32 `json:"g"`
		B      []uint32 `json:"b"`
		Luma   []uint32 `json:"luma"`
	}
	e.ok("POST", "/api/develop/histogram", map[string]any{"session": s, "seq": 5, "params": map[string]any{"exposure": 1}}, 200, &h)
	if h.Seq != 5 || h.Bins != 256 || len(h.R) != 256 || len(h.Luma) != 256 || h.Pixels == 0 {
		t.Fatalf("histogram %+v", h)
	}
	for _, row := range [][]uint32{h.R, h.G, h.B, h.Luma} {
		var n int64
		for _, c := range row {
			n += int64(c)
		}
		if n != h.Pixels {
			t.Fatalf("row sums to %d, pixels %d", n, h.Pixels)
		}
	}
	// Brighter params move the luma mass up.
	var dark struct{ Luma []uint32 }
	e.ok("POST", "/api/develop/histogram", map[string]any{"session": s, "seq": 6, "params": map[string]any{"exposure": -2}}, 200, &dark)
	if mean(dark.Luma) >= mean(h.Luma) {
		t.Fatalf("exposure -2 mean %v >= exposure +1 mean %v", mean(dark.Luma), mean(h.Luma))
	}
	// Separate counter from render: render seq 1 is fine after histogram seq 6.
	e.ok("POST", "/api/develop/render", renderBody(s, 1, nil, view(0, 0, 1, 1, 30, 20), ""), 200, nil)
	e.apiErr("POST", "/api/develop/histogram", map[string]any{"session": s, "seq": 4}, 409, "superseded")
	e.apiErr("POST", "/api/develop/histogram", map[string]any{"session": s, "seq": 7, "params": map[string]any{"rotate": 45}}, 400, "bad_params")
}

func mean(h []uint32) float64 {
	var n, s float64
	for i, c := range h {
		n += float64(c)
		s += float64(i) * float64(c)
	}
	return s / n
}

// Sessions: one per asset, close, LRU beyond four, idle close, develop events.
func TestSessionLifecycle(t *testing.T) {
	e := newEnv(t, Options{SessionIdle: 300 * time.Millisecond})
	sub, _, err := e.srv.Events().Subscribe()
	if err != nil {
		t.Fatal(err)
	}
	defer sub.Close()
	var ids []int64
	for i := 0; i < 5; i++ {
		ids = append(ids, e.asset(640+16*i, 480, ""))
	}
	a := e.open(ids[0])
	if again := e.open(ids[0]); *again.Session != *a.Session {
		t.Fatal("a second open made a second session")
	}
	// develop events: fetching ... ready for the session.
	waitFor(t, 5*time.Second, "a ready develop event", func() bool {
		for _, msg := range sub.Take() {
			if msg.Name == "develop" && bytes.Contains(msg.Data, []byte(*a.Session)) && bytes.Contains(msg.Data, []byte(`"state":"ready"`)) {
				return true
			}
		}
		return false
	})
	e.ok("POST", "/api/develop/close", map[string]any{"session": *a.Session}, 200, nil)
	e.ok("POST", "/api/develop/close", map[string]any{"session": "s_unknown"}, 200, nil)
	e.apiErr("POST", "/api/develop/render", renderBody(*a.Session, 1, nil, view(0, 0, 1, 1, 10, 10), ""), 404, "session_gone")

	var sessions []string
	for _, id := range ids {
		sessions = append(sessions, *e.open(id).Session)
		time.Sleep(2 * time.Millisecond)
	}
	if n := e.m.Stats().Sessions; n != 4 {
		t.Fatalf("%d sessions open, want 4", n)
	}
	e.apiErr("POST", "/api/develop/render", renderBody(sessions[0], 1, nil, view(0, 0, 1, 1, 10, 10), ""), 404, "session_gone")
	e.ok("POST", "/api/develop/render", renderBody(sessions[4], 1, nil, view(0, 0, 1, 1, 10, 10), ""), 200, nil)

	// Idle sessions close by themselves.
	waitFor(t, 5*time.Second, "idle sessions to close", func() bool { return e.m.Stats().Sessions == 0 })
	e.apiErr("POST", "/api/develop/render", renderBody(sessions[4], 2, nil, view(0, 0, 1, 1, 10, 10), ""), 404, "session_gone")
}

// The chart endpoint renders on the module's pool and keeps its base cached.
func TestChartThroughModule(t *testing.T) {
	e := newEnv(t, Options{})
	res, body := e.do("GET", "/api/dev/chart?w=320&h=200&exposure=-1", nil)
	if res.StatusCode != 200 || len(body) != 320*200*4 || res.Header.Get("X-OKPhotos-Width") != "320" {
		t.Fatalf("chart %d %d", res.StatusCode, len(body))
	}
	if st := e.m.Stats(); st.Bases != 1 {
		t.Fatalf("chart base not cached: %+v", st)
	}
	direct, _, _, err := e.srv.Core().RenderChart(320, 200, []byte(`{"v":1,"look":"linear","exposure":-1.0000}`))
	if err != nil || !bytes.Equal(direct, body) {
		t.Fatalf("chart differs from a direct render (%v)", err)
	}
	e.apiErr("GET", "/api/dev/chart?w=8", nil, 400, "bad_request")
}

// Render latency through HTTP on the synthetic base of a 47 MP photo (PLAN 7.7): a 2048-wide
// frame from the scale-4 preview base, rgba8 and jpeg. Logged, not gated (A6 brings SIMD and
// threads).
func TestLatency2048(t *testing.T) {
	if testing.Short() {
		t.Skip("latency report")
	}
	var mu sync.Mutex
	var timings []RenderTiming
	e := newEnv(t, Options{OnRender: func(rt RenderTiming) {
		mu.Lock()
		timings = append(timings, rt)
		mu.Unlock()
	}})
	id := e.asset(8368, 5584, "")
	opened := time.Now()
	s := *e.open(id).Session
	v := view(0, 0, 1, 1, 2048, 1367)
	e.ok("POST", "/api/develop/render", renderBody(s, 0, nil, v, ""), 200, nil)
	t.Logf("open to first 2048 frame (synthetic preview base, scale 4): %v", time.Since(opened))
	for _, params := range []struct {
		name string
		p    any
	}{
		{"defaults", nil},
		{"slider change (exposure, contrast, vibrance)", map[string]any{"exposure": 0.3, "contrast": 15, "vibrance": 20}},
	} {
		for _, format := range []string{"rgba8", "jpeg"} {
			mu.Lock()
			timings = timings[:0]
			mu.Unlock()
			var wall []time.Duration
			for i := 0; i < 12; i++ {
				start := time.Now()
				res, body := e.do("POST", "/api/develop/render", renderBody(s, time.Now().UnixNano(), params.p, v, format))
				if res.StatusCode != 200 {
					t.Fatalf("%d %s", res.StatusCode, body)
				}
				wall = append(wall, time.Since(start))
			}
			mu.Lock()
			ts := append([]RenderTiming(nil), timings[2:]...)
			mu.Unlock()
			wall = wall[2:]
			med := func(f func(RenderTiming) time.Duration) time.Duration {
				d := make([]time.Duration, len(ts))
				for i, x := range ts {
					d[i] = f(x)
				}
				return median(d)
			}
			t.Logf("2048x1367 %s, %s: render %v, encode %v, server total %v, HTTP round trip %v (median of %d; scale %d, %d bytes)",
				format, params.name, med(func(x RenderTiming) time.Duration { return x.Render }),
				med(func(x RenderTiming) time.Duration { return x.Encode }), med(func(x RenderTiming) time.Duration { return x.Total }),
				median(wall), len(wall), ts[0].Scale, ts[0].Bytes)
		}
	}
}

func median(d []time.Duration) time.Duration {
	s := append([]time.Duration(nil), d...)
	sort.Slice(s, func(i, j int) bool { return s[i] < s[j] })
	return s[len(s)/2]
}

// TestWBAsShotPassThrough: capabilities.wb_as_shot carries the metadata's numbers unrounded and
// byte for byte (docs/API.md: custom with exactly these values renders as as_shot), and is null
// when the file records none (the synthetic chart).
func TestWBAsShotPassThrough(t *testing.T) {
	meta := []byte(`{"profile":"leica_q2","wb_as_shot":{"temp":5413.91943,"tint":-3.12500012},"preview":null}`)
	wb := parseWBAsShot(meta)
	if wb == nil {
		t.Fatal("wb_as_shot not read")
	}
	out, err := json.Marshal(capsJSON{Develop: true, WBAsShot: wb})
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(out), `"wb_as_shot":{"temp":5413.91943,"tint":-3.12500012}`) {
		t.Errorf("wb_as_shot changed on the way: %s", out)
	}
	for _, m := range []string{`{"wb_as_shot":null}`, `{}`, `{"wb_as_shot":{"temp":5000}}`, `not json`} {
		if wb := parseWBAsShot([]byte(m)); wb != nil {
			t.Errorf("%s: got %+v, want nil", m, wb)
		}
	}
}
