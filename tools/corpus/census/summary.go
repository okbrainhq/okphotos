package census

import (
	"fmt"
	"path"
	"sort"
	"strings"
)

// Summary is the aggregate view of a census. It holds counts per camera model
// and per file kind and contains no paths, names, dates or GPS data, so it may
// be quoted in REPORT.md.
type Summary struct {
	Files   int                   `json:"files"`
	Bytes   int64                 `json:"bytes"`
	Kinds   map[string]*KindStat  `json:"kinds"`
	Damaged map[string]int        `json:"damaged"` // "<kind>/<model>/<damage>" -> files
	Models  map[string]*ModelStat `json:"models"`  // raw files by model
	TIFF    map[string]int        `json:"tiff_formats"`
	// RAW+JPEG pairs: same directory, same base name.
	Pairs map[string]int `json:"raw_jpeg_pairs"`
}

// KindStat counts files of one kind.
type KindStat struct {
	Files int   `json:"files"`
	Bytes int64 `json:"bytes"`
}

// ModelStat aggregates the raw files of one camera model.
type ModelStat struct {
	Files        int            `json:"files"`
	Bytes        int64          `json:"bytes"`
	Damaged      map[string]int `json:"damaged"`
	Container    map[string]int `json:"container"`
	DNGVersion   map[string]int `json:"dng_version"`
	Compression  map[string]int `json:"compression"`
	Bits         map[string]int `json:"bits"`
	RawSize      map[string]int `json:"raw_size"`
	CFA          map[string]int `json:"cfa_pattern"`
	ActiveArea   map[string]int `json:"active_area"`
	DefaultCrop  map[string]int `json:"default_crop"`
	UserCrop     map[string]int `json:"default_user_crop"`
	SonyCrop     map[string]int `json:"sony_crop"`
	Black        map[string]int `json:"black_level"`
	White        map[string]int `json:"white_level"`
	Preview      map[string]int `json:"largest_preview"`
	ISO          map[string]int `json:"iso"`
	Focal        map[string]int `json:"focal"`
	Focal35      map[string]int `json:"focal35"`
	Zoom         map[string]int `json:"digital_zoom"`
	Lens         map[string]int `json:"lens"`
	Opcodes      map[string]int `json:"opcodes"`              // "list:opcode" -> files
	OpcodeSets   map[string]int `json:"opcode_param_sets"`    // list -> distinct parameter sets
	SonyLensSets map[string]int `json:"sony_lens_param_sets"` // parameter kind -> distinct sets
	opSeen       map[string]map[string]bool
	lensSeen     map[string]map[string]bool
	ColourTags   map[string]int `json:"colour_tags"`
	SonyLens     map[string]int `json:"sony_lens_status"` // "vig/ca/dist" status triple
	SonyLensUse  map[string]int `json:"sony_lens_usable"` // which parameter sets are non-zero
	SonyWB       map[string]int `json:"sony_wb_source"`
	SonyRawType  map[string]int `json:"sony_raw_file_type"`
	ThumbClipped map[string]int `json:"thumb_clipped"` // buckets of clipped fraction
}

func inc(m map[string]int, k string) { m[k]++ }

func newModel() *ModelStat {
	return &ModelStat{
		Damaged: map[string]int{}, Container: map[string]int{}, DNGVersion: map[string]int{},
		Compression: map[string]int{}, Bits: map[string]int{}, RawSize: map[string]int{}, CFA: map[string]int{},
		ActiveArea: map[string]int{}, DefaultCrop: map[string]int{}, UserCrop: map[string]int{},
		SonyCrop: map[string]int{}, Black: map[string]int{}, White: map[string]int{}, Preview: map[string]int{},
		ISO: map[string]int{}, Focal: map[string]int{}, Focal35: map[string]int{}, Zoom: map[string]int{},
		Lens: map[string]int{}, Opcodes: map[string]int{}, ColourTags: map[string]int{},
		SonyLens: map[string]int{}, SonyLensUse: map[string]int{}, SonyWB: map[string]int{},
		SonyRawType: map[string]int{}, ThumbClipped: map[string]int{},
		OpcodeSets: map[string]int{}, SonyLensSets: map[string]int{},
		opSeen: map[string]map[string]bool{}, lensSeen: map[string]map[string]bool{},
	}
}

// CFAString renders a 2x2 CFAPattern (0=R 1=G 2=B) as letters.
func CFAString(p []int) string {
	if len(p) == 0 {
		return ""
	}
	var b strings.Builder
	for _, c := range p {
		switch c {
		case 0:
			b.WriteByte('R')
		case 1:
			b.WriteByte('G')
		case 2:
			b.WriteByte('B')
		default:
			b.WriteByte('?')
		}
	}
	return b.String()
}

func ints(v []int) string {
	s := make([]string, len(v))
	for i, x := range v {
		s[i] = fmt.Sprint(x)
	}
	return strings.Join(s, ",")
}

func flts(v []float64) string {
	s := make([]string, len(v))
	for i, x := range v {
		s[i] = fmt.Sprintf("%g", x)
	}
	return strings.Join(s, ",")
}

func i64s(v []int64) string {
	s := make([]string, len(v))
	for i, x := range v {
		s[i] = fmt.Sprint(x)
	}
	return strings.Join(s, ",")
}

func nonZero(v []int64) bool {
	// The first value of each Sony parameter set is the count of values
	// that follow; the parameters are usable when any of them is non-zero.
	if len(v) < 2 {
		return false
	}
	for _, x := range v[1:] {
		if x != 0 {
			return true
		}
	}
	return false
}

func isoBucket(iso int) string {
	if iso <= 0 {
		return "unknown"
	}
	return fmt.Sprint(iso)
}

// Summarize aggregates records.
func Summarize(recs []Record) *Summary {
	s := &Summary{Kinds: map[string]*KindStat{}, Damaged: map[string]int{}, Models: map[string]*ModelStat{},
		TIFF: map[string]int{}, Pairs: map[string]int{}}
	rawByBase := map[string]string{}
	jpegs := map[string]bool{}
	for _, r := range recs {
		s.Files++
		s.Bytes += r.Size
		k := s.Kinds[r.Kind]
		if k == nil {
			k = &KindStat{}
			s.Kinds[r.Kind] = k
		}
		k.Files++
		k.Bytes += r.Size
		if r.Damaged != "" {
			inc(s.Damaged, r.Kind+"/"+r.Model+"/"+r.Damaged)
		}
		base := PairKey(r.Path)
		switch r.Kind {
		case "raw":
			rawByBase[base] = r.Model
		case "jpeg":
			jpegs[base] = true
		case "tiff":
			if r.Image != nil {
				inc(s.TIFF, fmt.Sprintf("model=%s bits=%s samples=%d compression=%d predictor=%d photometric=%d planar=%d tiled=%v icc=%v",
					r.Model, ints(r.Image.BPS), r.Image.Samples, r.Image.Compression, r.Image.Predictor,
					r.Image.Photometric, r.Image.Planar, r.Image.Tiled, r.Image.ICC))
			} else {
				inc(s.TIFF, "unreadable:"+r.Damaged)
			}
		}
		if r.Kind != "raw" {
			continue
		}
		model := r.Model
		if model == "" {
			model = "(no model " + r.Ext + ")"
		}
		m := s.Models[model]
		if m == nil {
			m = newModel()
			s.Models[model] = m
		}
		m.Files++
		m.Bytes += r.Size
		if r.Damaged != "" {
			inc(m.Damaged, r.Damaged)
		}
		if r.Size == 0 {
			continue
		}
		inc(m.Container, r.Container)
		if r.DNG != "" {
			inc(m.DNGVersion, r.DNG)
		}
		if rw := r.Raw; rw != nil {
			inc(m.Compression, fmt.Sprint(rw.Compression))
			inc(m.Bits, fmt.Sprint(rw.BPS))
			inc(m.RawSize, fmt.Sprintf("%dx%d", rw.Width, rw.Height))
			inc(m.CFA, fmt.Sprintf("%s %s", ints(rw.CFARepeat), CFAString(rw.CFAPattern)))
			inc(m.ActiveArea, ints(rw.ActiveArea))
			inc(m.DefaultCrop, flts(rw.CropOrigin)+" "+flts(rw.CropSize))
			inc(m.UserCrop, flts(rw.UserCrop))
			inc(m.Black, flts(rw.BlackLevel))
			inc(m.White, flts(rw.WhiteLevel))
			inc(m.ColourTags, fmt.Sprintf("CM=%d FM=%d AsShotNeutral=%v illum=%s", rw.ColorMatrix, rw.ForwardMat, rw.AsShotNeut, ints(rw.Illuminants)))
		}
		big := ""
		bigPx := 0
		for _, p := range r.Previews {
			if (p.Compression == 6 || p.Compression == 7) && p.Width*p.Height > bigPx {
				bigPx = p.Width * p.Height
				big = fmt.Sprintf("%dx%d", p.Width, p.Height)
			}
		}
		if big == "" {
			big = "none"
		}
		inc(m.Preview, big)
		inc(m.ISO, isoBucket(r.Exif.ISO))
		inc(m.Focal, fmt.Sprintf("%g", r.Exif.Focal))
		inc(m.Focal35, fmt.Sprint(r.Exif.Focal35))
		inc(m.Zoom, fmt.Sprintf("%g", r.Exif.ZoomRatio))
		inc(m.Lens, r.Exif.LensModel)
		if len(r.Opcodes) == 0 {
			inc(m.Opcodes, "none")
		}
		for list, ops := range r.Opcodes {
			inc(m.Opcodes, "OpcodeList"+list+": "+strings.Join(ops, "+"))
		}
		for list, ds := range r.OpcodeDigests {
			seen(m.opSeen, m.OpcodeSets, "OpcodeList"+list, strings.Join(ds, "+"))
		}
		if sn := r.Sony; sn != nil {
			st := func(p *int) string {
				if p == nil {
					return "-"
				}
				return fmt.Sprint(*p)
			}
			inc(m.SonyLens, fmt.Sprintf("vignetting=%s ca=%s distortion=%s", st(sn.VignetteStatus), st(sn.CAStatus), st(sn.DistStatus)))
			inc(m.SonyLensUse, fmt.Sprintf("vignetting=%v(n=%d) ca=%v(n=%d) distortion=%v(n=%d)",
				nonZero(sn.Vignette), first(sn.Vignette), nonZero(sn.CA), first(sn.CA), nonZero(sn.Distortion), first(sn.Distortion)))
			wb := []string{}
			if len(sn.WBRGGB) > 0 {
				wb = append(wb, "0x7313 WB_RGGBLevels")
			}
			if len(sn.WBGRB) > 0 {
				wb = append(wb, "0x7303 WB_GRBLevels")
			}
			if sn.SR2Private {
				wb = append(wb, "SR2Private present")
			}
			inc(m.SonyWB, strings.Join(wb, " + "))
			inc(m.SonyRawType, st(sn.RawFileType))
			if nonZero(sn.Vignette) {
				seen(m.lensSeen, m.SonyLensSets, "vignetting", i64s(sn.Vignette))
			}
			if nonZero(sn.CA) {
				seen(m.lensSeen, m.SonyLensSets, "ca", i64s(sn.CA))
			}
			if nonZero(sn.Distortion) {
				seen(m.lensSeen, m.SonyLensSets, "distortion", i64s(sn.Distortion))
			}
			if len(sn.CropTopLeft) > 0 || len(sn.CropSize) > 0 {
				inc(m.SonyCrop, i64s(sn.CropTopLeft)+" "+i64s(sn.CropSize))
			}
		}
		if t := r.Thumb; t != nil {
			switch {
			case t.Clipped >= 0.20:
				inc(m.ThumbClipped, ">=20%")
			case t.Clipped >= 0.05:
				inc(m.ThumbClipped, "5-20%")
			case t.Clipped >= 0.01:
				inc(m.ThumbClipped, "1-5%")
			default:
				inc(m.ThumbClipped, "<1%")
			}
		}
	}
	for k, model := range rawByBase {
		if jpegs[k] {
			inc(s.Pairs, model)
		}
	}
	return s
}

// seen counts distinct values per key.
func seen(sets map[string]map[string]bool, counts map[string]int, key, val string) {
	if sets[key] == nil {
		sets[key] = map[string]bool{}
	}
	if !sets[key][val] {
		sets[key][val] = true
		counts[key]++
	}
}

func first(v []int64) int64 {
	if len(v) == 0 {
		return 0
	}
	return v[0]
}

// SortedKeys returns the keys of m by descending count, then by key.
func SortedKeys(m map[string]int) []string {
	ks := make([]string, 0, len(m))
	for k := range m {
		ks = append(ks, k)
	}
	sort.Slice(ks, func(i, j int) bool {
		if m[ks[i]] != m[ks[j]] {
			return m[ks[i]] > m[ks[j]]
		}
		return ks[i] < ks[j]
	})
	return ks
}

// PairKey is the key that joins a RAW and a JPEG of the same shot: the
// directory plus the lower-case base name without extension.
func PairKey(p string) string {
	return strings.ToLower(strings.TrimSuffix(p, path.Ext(p)))
}
