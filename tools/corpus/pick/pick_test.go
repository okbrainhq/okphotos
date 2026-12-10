package pick

import (
	"fmt"
	"reflect"
	"testing"

	"okphotos/tools/corpus/census"
)

// synthetic builds a census of made-up files; no real names are used.
func synthetic() []census.Record {
	var recs []census.Record
	add := func(r census.Record) {
		r.Dir = r.Path[:len(r.Path)-len("/x0000.ext")]
		recs = append(recs, r)
	}
	isos := []int{100, 200, 400, 800, 1600, 3200, 6400, 12800}
	for i := 0; i < 80; i++ {
		dir := fmt.Sprintf("cam/d%d", i%4)
		r := census.Record{Path: fmt.Sprintf("%s/x%04d.dng", dir, i), Size: 100, Ext: ".dng", Kind: "raw",
			Model: "LEICA Q2", Raw: &census.Raw{UserCrop: []float64{0, 0, 1, 1}}}
		r.Exif.ISO = isos[i%len(isos)]
		r.Thumb = &census.Thumb{Clipped: float64(i%10) / 100}
		if i == 7 {
			r.Raw.UserCrop = []float64{0.1, 0.1, 0.9, 0.9}
		}
		add(r)
		if i%10 == 3 {
			add(census.Record{Path: fmt.Sprintf("%s/x%04d.jpg", dir, i), Size: 10, Ext: ".jpg", Kind: "jpeg"})
		}
	}
	for i := 0; i < 40; i++ {
		r := census.Record{Path: fmt.Sprintf("rx/d%d/x%04d.arw", i%3, i), Size: 50, Ext: ".arw", Kind: "raw",
			Model: "DSC-RX100M7", Sony: &census.Sony{Distortion: []int64{11, 5, 4}}}
		r.Exif.ISO = 100 * (1 + i%5)
		r.Exif.Focal = float64(9 + i)
		add(r)
	}
	for i := 0; i < 9; i++ {
		add(census.Record{Path: fmt.Sprintf("cam/dt/t%04d.dng", i), Size: 0, Ext: ".dng", Kind: "raw", Damaged: "empty"})
	}
	add(census.Record{Path: "cam/dt/e0001.arw", Size: 0, Ext: ".arw", Kind: "raw", Damaged: "empty"})
	for i := 0; i < 3; i++ {
		add(census.Record{Path: fmt.Sprintf("cam/dt/u%04d.dng", i), Size: 40, Ext: ".dng", Kind: "raw",
			Model: "LEICA Q2", Damaged: "truncated"})
	}
	for i := 0; i < 5; i++ {
		add(census.Record{Path: fmt.Sprintf("scans/s%d/x%04d.tif", i%2, i), Size: int64(1000 - i), Ext: ".tif", Kind: "tiff"})
	}
	return recs
}

func TestChoose(t *testing.T) {
	recs := synthetic()
	plan := DefaultPlan()
	got := Choose(recs, plan)

	seen := map[string]bool{}
	files := map[string]bool{}
	roles := map[string]int{}
	isoQ2 := map[int]bool{}
	for _, c := range got {
		if seen[c.Record.Path] {
			t.Errorf("file picked twice: %s", c.Record.Path)
		}
		seen[c.Record.Path] = true
		f := c.Group + "/" + c.ID + c.Record.Ext
		if files[f] {
			t.Errorf("two samples map to %s", f)
		}
		files[f] = true
		for _, r := range c.Roles {
			roles[r]++
		}
		if c.Record.Model == "LEICA Q2" && c.Group == "q2" {
			isoQ2[c.Record.Exif.ISO] = true
		}
	}
	if !isoQ2[100] || !isoQ2[12800] {
		t.Errorf("Q2 ISO spread misses an end: %v", isoQ2)
	}
	want := map[string]int{"iso-spread": 7 + 5, "truncated": 3, "zero-length": 2, "raw+jpeg": 6, "tiff-scan": 2,
		"crop-mode": 1, "focal-spread": 5}
	for k, v := range want {
		if roles[k] != v {
			t.Errorf("role %s: got %d want %d (all %v)", k, roles[k], v, roles)
		}
	}
	// Q2: clipped >= 5% in four directories, one per directory, two wanted.
	// RX100: no thumbnails, so none.
	if roles["overexposed"] != 2 {
		t.Errorf("overexposed: %d", roles["overexposed"])
	}
	// Both empty extensions are represented.
	exts := map[string]bool{}
	for _, c := range got {
		if c.Record.Damaged == "empty" {
			exts[c.Record.Ext] = true
		}
	}
	if !exts[".dng"] || !exts[".arw"] {
		t.Errorf("empty files: %v", exts)
	}
	// Pairs share a stem.
	for _, c := range got {
		if c.PairOf != "" && c.PairOf != c.ID {
			t.Errorf("pair stem mismatch %s %s", c.ID, c.PairOf)
		}
	}
	// TIFFs come from different directories.
	tdirs := map[string]bool{}
	for _, c := range got {
		if c.Group == "tiff" {
			tdirs[c.Record.Dir] = true
		}
	}
	if len(tdirs) != 2 {
		t.Errorf("tiff dirs: %v", tdirs)
	}

	// Deterministic.
	again := Choose(synthetic(), plan)
	ids := func(cs []*Choice) []string {
		var s []string
		for _, c := range cs {
			s = append(s, c.ID+"="+c.Record.Path)
		}
		return s
	}
	if !reflect.DeepEqual(ids(got), ids(again)) {
		t.Error("Choose is not deterministic")
	}
}
