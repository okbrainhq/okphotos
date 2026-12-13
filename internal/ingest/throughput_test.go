package ingest

import (
	"context"
	"fmt"
	"testing"
)

func BenchmarkScanThumbnailLargeList(b *testing.B) {
	ctlPath(b)
	e := newEnv(b)
	data, _ := makeDNG(b, dngOpts{previewW: 2048, previewH: 1360})
	e.write("preview.dng", data)
	s := e.scan("thumbs", HashNever)
	s.items = append(s.items, make([]Item, 9999)...)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := e.in.ScanThumbnail(context.Background(), s, 0); err != nil {
			b.Fatal(err)
		}
	}
}
func BenchmarkScanQuick(b *testing.B) {
	e := newEnv(b)
	for i := 0; i < 1000; i++ {
		e.write(fmt.Sprintf("%05d.jpg", i), []byte{1})
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		e.scan("scan", HashNever)
	}
}
