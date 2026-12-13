package ingest

import (
	"bytes"
	"context"
	"fmt"
	"io"
	"testing"
)

func TestCopyAheadGrowthAndCancellation(t *testing.T) {
	r := new(runner)
	data := make([]byte, 4<<20)
	for _, size := range []int64{0, 7, 1 << 20, 1<<20 + 1} {
		src := bytes.NewReader(data)
		var progress int64
		var dst bytes.Buffer
		n, re, we := r.copyAhead(context.Background(), &dst, io.Discard, src, size, func(k int64) { progress += k }, func() {})
		if re != nil || we != nil || n != size+1 || int64(len(data)-src.Len()) != n || int64(dst.Len()) != size || progress != size {
			t.Fatalf("size=%d read=%d wrote=%d progress=%d err=%v,%v", size, n, dst.Len(), progress, re, we)
		}
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	n, re, we := r.copyAhead(ctx, io.Discard, io.Discard, bytes.NewReader(data), int64(len(data)), func(int64) {}, cancel)
	if re != context.Canceled || we != nil || n != int64(len(data)/2) {
		t.Fatalf("cancel at half: %d %v %v", n, re, we)
	}
}

type prefixProgress struct {
	nopProgress
	visit func(int64, int64, string)
}

func (p prefixProgress) Progress(n, total int64, msg string) { p.visit(n, total, msg) }
func TestScanPrefixCancelAndRescan(t *testing.T) {
	e := newEnv(t)
	const count = 123
	for i := 0; i < count; i++ {
		e.write(fmt.Sprintf("%03d.jpg", i), []byte{byte(i)})
	}
	for _, stop := range []bool{true, false} {
		s, err := e.in.NewScan(ScanRequest{Source: e.src, DestFolder: "scan"})
		if err != nil {
			t.Fatal(err)
		}
		ctx, cancel := context.WithCancel(context.Background())
		var last int64
		p := prefixProgress{visit: func(n, total int64, msg string) {
			snap := s.Snapshot()
			if n <= last || n > total || total != count || int64(len(snap.Items)) != n || snap.Items[n-1].Name != msg {
				t.Fatalf("prefix %d/%d after %d", n, total, last)
			}
			last = n
			if stop {
				cancel()
			}
		}}
		err = e.in.RunScan(ctx, s, HashAlways, p)
		cancel()
		if stop {
			if err != context.Canceled || s.State() != ScanCancelled || last == 0 || last >= count {
				t.Fatalf("cancel: %v %d", err, last)
			}
		} else if err != nil || last != count || s.State() != ScanDone {
			t.Fatalf("rescan: %v %d", err, last)
		}
	}
}
