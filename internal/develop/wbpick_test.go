package develop

import (
	"context"
	"encoding/json"
	"errors"
	"math"
	"testing"
	"time"

	"okphotos/internal/catalog"
)

type wbPickResp struct {
	WB *struct {
		Mode string   `json:"mode"`
		Temp *float64 `json:"temp"`
		Tint *float64 `json:"tint"`
	} `json:"wb"`
	Reason *string `json:"reason"`
}

func (e *env) wbPick(body map[string]any) wbPickResp {
	e.t.Helper()
	var r wbPickResp
	raw := e.ok("POST", "/api/develop/wb-pick", body, 200, &r)
	// Exactly the two members, both present (one of them null).
	var obj map[string]any
	if err := json.Unmarshal(raw, &obj); err != nil || len(obj) != 2 {
		e.t.Fatalf("wb-pick body %s", raw)
	}
	if _, ok := obj["reason"]; !ok {
		e.t.Fatalf("wb-pick body without reason: %s", raw)
	}
	return r
}

// renderPixel renders the developed point (x, y) of params as one RGBA8 pixel.
func (e *env) renderPixel(s string, seq int64, params any, x, y float64, flags ...string) [3]int {
	e.t.Helper()
	const d = 1e-7
	raw := e.ok("POST", "/api/develop/render", renderBody(s, seq, params, view(x-d, y-d, 2*d, 2*d, 1, 1, flags...), ""), 200, nil)
	if len(raw) != 4 {
		e.t.Fatalf("frame of %d bytes", len(raw))
	}
	return [3]int{int(raw[0]), int(raw[1]), int(raw[2])}
}

// POST /api/develop/wb-pick (API.md 6.4) on the synthetic chart (docs/PIPELINE.md 9): the
// answer, put into params.wb, renders the picked point neutral.
func TestWBPick(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(1200, 900, "")
	s := *e.open(id).Session
	seq := int64(0)

	geometries := []struct {
		name   string
		params map[string]any // geometry of the request; the pick's wb is added for the render
		x, y   float64        // a point on the sky patch of the chart
		flags  []string
	}{
		{"plain", map[string]any{"look": "linear"}, 0.5 + 2.5/12, 0.91, nil},
		{"flipped", map[string]any{"look": "linear", "flip_h": true}, 1 - (0.5 + 2.5/12), 0.91, nil},
		{"rotated", map[string]any{"look": "linear", "rotate": 270}, 0.91, 1 - (0.5 + 2.5/12), nil},
		{"cropped", map[string]any{"look": "linear", "crop": map[string]any{"x": 0.5, "y": 0.5, "w": 0.5, "h": 0.5}}, 2.5 / 6, 0.82, nil},
		{"no_crop", map[string]any{"look": "linear", "crop": map[string]any{"x": 0.5, "y": 0.5, "w": 0.5, "h": 0.5}}, 0.5 + 2.5/12, 0.91, []string{"no_crop"}},
	}
	var first *wbPickResp
	for _, g := range geometries {
		flags := g.flags
		if flags == nil {
			flags = []string{}
		}
		r := e.wbPick(map[string]any{"session": s, "params": g.params, "x": g.x, "y": g.y, "flags": flags})
		if r.Reason != nil || r.WB == nil || r.WB.Mode != "custom" || r.WB.Temp == nil || r.WB.Tint == nil {
			t.Fatalf("%s: %+v", g.name, r)
		}
		temp, tint := *r.WB.Temp, *r.WB.Tint
		if temp < 7000 || temp > 50000 || tint < -150 || tint > 150 {
			t.Fatalf("%s: sky picked as %v / %v", g.name, temp, tint)
		}
		if first == nil {
			first = &r
		} else if *r.WB.Temp != *first.WB.Temp || *r.WB.Tint != *first.WB.Tint {
			t.Fatalf("%s: the same patch gives %v / %v, plain %v / %v", g.name, temp, tint, *first.WB.Temp, *first.WB.Tint)
		}
		// The round trip through render: the point comes out grey.
		params := map[string]any{"wb": map[string]any{"mode": "custom", "temp": temp, "tint": tint}}
		for k, v := range g.params {
			params[k] = v
		}
		seq++
		px := e.renderPixel(s, seq, params, g.x, g.y, g.flags...)
		if abs(px[0]-px[1]) > 1 || abs(px[2]-px[1]) > 1 {
			t.Fatalf("%s: picked %v / %v renders %v", g.name, temp, tint, px)
		}
		// and without the pick it is not grey
		seq++
		if px := e.renderPixel(s, seq, g.params, g.x, g.y, g.flags...); px[2]-px[0] < 30 {
			t.Fatalf("%s: the sky renders %v as shot", g.name, px)
		}
	}

	// Grey gives the chart's as-shot light; params' own wb, sliders and a null params
	// (no stored edit: the image defaults) play no part.
	for _, params := range []any{nil, map[string]any{"exposure": 2, "wb": map[string]any{"mode": "tungsten"}, "saturation": -100}} {
		r := e.wbPick(map[string]any{"session": s, "params": params, "x": 7.5 / 16, "y": 0.56})
		if r.WB == nil || math.Abs(*r.WB.Temp-5500) > 0.05 || math.Abs(*r.WB.Tint) > 1e-3 {
			t.Fatalf("grey %v: %+v", params, r.WB)
		}
	}
	// flags is optional, an empty array is the same.
	e.wbPick(map[string]any{"session": s, "x": 0.5, "y": 0.5, "flags": []string{}})

	// Samples that cannot be used.
	for _, c := range []struct {
		x, y   float64
		reason string
	}{
		{0.97, 0.97, "clipped"},      // the white corner marker
		{0.6, 0.46, "clipped"},       // the highlight ramp above white
		{15.5 / 16, 0.56, "clipped"}, // the white grey step
		{7.5 / 8, 0.15, "too_dark"},  // the black bar
		{0.5 / 16, 0.56, "too_dark"}, // grey step 0
	} {
		r := e.wbPick(map[string]any{"session": s, "x": c.x, "y": c.y})
		if r.WB != nil || r.Reason == nil || *r.Reason != c.reason {
			t.Fatalf("(%v, %v): %+v, want reason %s", c.x, c.y, r, c.reason)
		}
	}
	// A crop angle shows black in the corners: too_dark there.
	r := e.wbPick(map[string]any{"session": s, "params": map[string]any{"crop": map[string]any{"angle": 40}}, "x": 0, "y": 0})
	if r.WB != nil || r.Reason == nil || *r.Reason != "too_dark" {
		t.Fatalf("outside the image: %+v", r)
	}
	// The corners and edges of the image: the sample is clipped to it.
	for _, p := range [][2]float64{{0, 0}, {1, 1}, {1, 0}, {0, 1}, {0.5, 1}} {
		if r := e.wbPick(map[string]any{"session": s, "x": p[0], "y": p[1]}); r.WB == nil && r.Reason == nil {
			t.Fatalf("edge %v: %+v", p, r)
		}
	}
	if st := e.m.Stats(); st.WorkersBusy != 0 {
		t.Fatalf("workers still busy: %+v", st)
	}
}

func abs(v int) int {
	if v < 0 {
		return -v
	}
	return v
}

// wb-pick errors are those of render (API.md 6.3) except superseded.
func TestWBPickErrors(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(800, 600, "")
	s := *e.open(id).Session
	for _, c := range []struct {
		body  any
		param string
	}{
		{map[string]any{"x": 0.5, "y": 0.5}, "session"},
		{map[string]any{"session": s, "y": 0.5}, "x"},
		{map[string]any{"session": s, "x": 0.5}, "y"},
		{map[string]any{"session": s, "x": -0.1, "y": 0.5}, "x"},
		{map[string]any{"session": s, "x": 0.5, "y": 1.5}, "y"},
		{map[string]any{"session": s, "x": "0.5", "y": 0.5}, "x"},
		{map[string]any{"session": s, "x": 0.5, "y": 0.5, "flags": []string{"zoom"}}, "flags"},
		{map[string]any{"session": s, "x": 0.5, "y": 0.5, "seq": 1}, "seq"},
		{map[string]any{"session": s, "x": 0.5, "y": 0.5, "params": []int{1}}, "params"},
	} {
		obj := e.apiErr("POST", "/api/develop/wb-pick", c.body, 400, "bad_request")
		if obj["param"] != c.param {
			t.Fatalf("%v: param %v, want %s", c.body, obj["param"], c.param)
		}
	}
	obj := e.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": s, "x": 0.5, "y": 0.5, "params": map[string]any{"rotate": 45}}, 400, "bad_params")
	if obj["field"] != "rotate" {
		t.Fatalf("field %v", obj["field"])
	}
	e.apiErr("POST", "/api/develop/wb-pick", `{"session": "`+s+`", "x": 0.5`, 400, "invalid_json")
	e.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": "s_nope", "x": 0.5, "y": 0.5}, 404, "session_gone")
	e.ok("POST", "/api/develop/close", map[string]any{"session": s}, 200, nil)
	e.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": s, "x": 0.5, "y": 0.5}, 404, "session_gone")
}

// A source that never delivers: the pick waits for the base like render, then 503 not_ready;
// closing the session meanwhile ends the wait with 404 session_gone. A source that fails gives
// 422 decode_failed.
type stuckSource struct{ fail bool }

func (stuckSource) Key(a *catalog.Asset) string { return "stuck:" + a.SHA() }

func (s stuckSource) Acquire(ctx context.Context, _ *catalog.Asset) (Original, error) {
	if s.fail {
		return Original{}, errors.New("the original cannot be read")
	}
	<-ctx.Done()
	return Original{}, ctx.Err()
}

func TestWBPickWaitsForTheBase(t *testing.T) {
	e := newEnv(t, Options{Source: stuckSource{}, ReadyTimeout: 300 * time.Millisecond, OpenWait: 50 * time.Millisecond})
	s := *e.open(e.asset(800, 600, "")).Session
	start := time.Now()
	e.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": s, "x": 0.5, "y": 0.5}, 503, "not_ready")
	if d := time.Since(start); d < 250*time.Millisecond {
		t.Fatalf("not_ready after %v, want the ReadyTimeout", d)
	}

	e2 := newEnv(t, Options{Source: stuckSource{}, ReadyTimeout: 30 * time.Second, OpenWait: 50 * time.Millisecond})
	s2 := *e2.open(e2.asset(800, 600, "")).Session
	go func() {
		time.Sleep(200 * time.Millisecond)
		e2.ok("POST", "/api/develop/close", map[string]any{"session": s2}, 200, nil)
	}()
	e2.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": s2, "x": 0.5, "y": 0.5}, 404, "session_gone")

	e3 := newEnv(t, Options{Source: stuckSource{fail: true}, OpenWait: 50 * time.Millisecond})
	s3 := *e3.open(e3.asset(800, 600, "")).Session
	obj := e3.apiErr("POST", "/api/develop/wb-pick", map[string]any{"session": s3, "x": 0.5, "y": 0.5}, 422, "decode_failed")
	if obj["message"] == "" {
		t.Fatalf("decode_failed without the message: %v", obj)
	}
}
