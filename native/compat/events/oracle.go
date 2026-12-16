//go:build ignore

// oracle.go - the Go side of native/compat/events: reads the cases written by cases.c and
// answers each with the bytes the real Go daemon packages produce (encoding/json,
// internal/jobs, internal/server/events). run.sh diffs the answers with the C wire layer's.
// Not part of the module's packages (build tag); run with: go run native/compat/events/oracle.go
//
// One case per line, tab-separated, "-" for absent; byte strings are hex:
//
//	S hex                         json.Marshal(string)
//	R hex                         json.Marshal(json.RawMessage) or ERR
//	J id kind state done total unit msg created started finished code emsg result refs
//	L unix_ms level msg           json.Marshal(jobs.LogLine)
//	E name args...                json.Marshal(constructor(...).Data); id lists "1.2.3", "=" empty
//	                              (T: the arguments of one event are separated by commas)
//	H api unix status jobs        the hello data
//	T events...                   a whole stream (retry, hello, frames) of a new hub
//
// "go run oracle.go load DIR" instead prints {"jobs":[...]} of a Go jobs.Manager that loaded the
// job history in DIR (run.sh checks the native records load in Go as in C, and the reverse).
package main

import (
	"bufio"
	"context"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
)

func unhex(s string) string {
	b, err := hex.DecodeString(s)
	if err != nil {
		panic(err)
	}
	return string(b)
}

func i64(s string) int64 {
	v, err := strconv.ParseInt(s, 10, 64)
	if err != nil {
		panic(err)
	}
	return v
}

func ts(s string) *time.Time {
	if s == "-" {
		return nil
	}
	t := time.Unix(i64(s), 0).UTC()
	return &t
}

func optStr(s string) *string {
	if s == "-" {
		return nil
	}
	v := unhex(s)
	return &v
}

func ids(s string) []int64 {
	if s == "-" {
		return nil
	}
	out := []int64{}
	if s == "" || s == "=" {
		return out
	}
	for _, p := range strings.Split(s, ".") {
		out = append(out, i64(p))
	}
	return out
}

func marshal(v any) string {
	b, err := json.Marshal(v)
	if err != nil {
		return "ERR " + err.Error()
	}
	return string(b)
}

func job(f []string) jobs.Job {
	j := jobs.Job{ID: f[0], Kind: jobs.Kind(f[1]), State: jobs.State(f[2]),
		Progress:  jobs.Progress{Done: i64(f[3]), Total: i64(f[4]), Unit: f[5], Message: unhex(f[6])},
		CreatedAt: *ts(f[7]), StartedAt: ts(f[8]), FinishedAt: ts(f[9])}
	if f[10] != "-" {
		j.Error = &jobs.ErrorInfo{Code: f[10], Message: unhex(f[11])}
	}
	if f[12] != "-" {
		j.Result = json.RawMessage(unhex(f[12]))
	}
	if f[13] != "-" {
		d := json.NewDecoder(strings.NewReader(unhex(f[13])))
		d.UseNumber()
		var m map[string]any
		if err := d.Decode(&m); err != nil {
			panic(err)
		}
		j.Refs = m
	}
	return j
}

func event(f []string) events.Event {
	switch f[0] {
	case "op":
		return events.Op(json.RawMessage(unhex(f[1])))
	case "batch":
		return events.Batch(events.BatchData{BatchID: i64(f[1]), JobID: optStr(f[2]), Total: i64(f[3]), Done: i64(f[4]),
			Failed: i64(f[5]), Running: i64(f[6]), Retrying: i64(f[7]), Blocked: i64(f[8]), BytesDone: i64(f[9]),
			BytesTotal: i64(f[10]), Phase: f[11]})
	case "plan":
		return events.Plan(events.PlanData{PlanID: unhex(f[1]), Counts: events.PlanCounts{Promote: i64(f[2]), Demote: i64(f[3]),
			Move: i64(f[4]), SidecarPut: i64(f[5]), Trash: i64(f[6])}, HeldDemotions: i64(f[7]), Bytes: i64(f[8])})
	case "root":
		return events.Root(events.RootData{Role: f[1], Path: optStr(f[2]), State: f[3], Since: *ts(f[4]), Error: optStr(f[5])})
	case "cache":
		return events.Cache(json.RawMessage(unhex(f[1])))
	case "backup":
		d := events.BackupData{State: f[1], NextAt: ts(f[3])}
		if f[2] != "-" {
			d.Last = json.RawMessage(unhex(f[2]))
		}
		if f[4] != "-" {
			d.Error = &events.ErrorData{Error: f[4], Message: unhex(f[5])}
		}
		return events.Backup(d)
	case "import":
		return events.Import(events.ImportData{ImportID: unhex(f[1]), JobID: unhex(f[2]), Phase: f[3], FilesDone: i64(f[4]),
			FilesTotal: i64(f[5]), BytesDone: i64(f[6]), BytesTotal: i64(f[7]), Stored: i64(f[8]), InboxPaused: f[9] == "1"})
	case "assets":
		return events.Assets(f[1], ids(f[2]), ids(f[3]))
	case "folders":
		return events.Folders(f[1])
	case "develop":
		return events.Develop(unhex(f[1]), f[2], optStr(f[3]), f[4] == "1")
	case "settings":
		return events.Settings()
	case "job":
		j := job(f[1:])
		return events.Job(j.ID, j, j.State.Terminal())
	}
	panic("unknown event " + f[0])
}

type buf struct {
	mu sync.Mutex
	b  strings.Builder
}

func (w *buf) Write(p []byte) (int, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.b.Write(p)
}
func (w *buf) Flush() error { return nil }
func (w *buf) String() string {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.b.String()
}

// stream: a new hub, one subscriber, the events published, then the stream's bytes.
func stream(evs [][]string, status string, now int64) string {
	h := events.NewHub(events.Options{})
	c, hid, err := h.Subscribe()
	if err != nil {
		panic(err)
	}
	for _, f := range evs {
		h.Publish(event(f))
	}
	hello, err := events.Hello(hid, events.HelloData{API: 1, ServerTime: time.Unix(now, 0), Status: json.RawMessage(status), Jobs: []jobs.Job{}})
	if err != nil {
		panic(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 300*time.Millisecond)
	defer cancel()
	w := &buf{}
	_ = c.Stream(ctx, w, hello, time.Hour)
	c.Close()
	h.Close()
	return w.String()
}

func main() {
	if len(os.Args) == 3 && os.Args[1] == "load" {
		m, err := jobs.New(jobs.Options{Dir: os.Args[2], Logf: func(string, ...any) {}})
		if err != nil {
			panic(err)
		}
		fmt.Println(marshal(map[string]any{"jobs": m.List(jobs.Filter{Limit: 500})}))
		return
	}
	in := bufio.NewScanner(os.Stdin)
	in.Buffer(make([]byte, 1<<20), 64<<20)
	out := bufio.NewWriter(os.Stdout)
	defer out.Flush()
	for in.Scan() {
		f := strings.Split(in.Text(), "\t")
		var r string
		switch f[0] {
		case "S":
			r = marshal(unhex(f[1]))
		case "R":
			b, err := json.Marshal(json.RawMessage(unhex(f[1])))
			if err != nil {
				r = "ERR"
			} else {
				r = string(b)
			}
		case "J":
			r = marshal(job(f[1:]))
		case "L":
			ms := i64(f[1])
			r = marshal(jobs.LogLine{T: time.UnixMilli(ms).UTC().Truncate(time.Millisecond), Level: f[2], Msg: unhex(f[3])})
		case "E":
			r = marshal(event(f[1:]).Data)
		case "H":
			m, err := events.Hello(1, events.HelloData{API: int(i64(f[1])), ServerTime: time.Unix(i64(f[2]), 0),
				Status: json.RawMessage(unhex(f[3])), Jobs: json.RawMessage(unhex(f[4]))})
			if err != nil {
				r = "ERR"
			} else {
				r = string(m.Data)
			}
		case "T":
			var evs [][]string
			for _, e := range f[3:] {
				evs = append(evs, strings.Split(e, ","))
			}
			r = stream(evs, unhex(f[1]), i64(f[2]))
		default:
			panic("unknown case " + f[0])
		}
		fmt.Fprintf(out, "%s\n", hex.EncodeToString([]byte(r)))
	}
	if err := in.Err(); err != nil {
		panic(err)
	}
}
