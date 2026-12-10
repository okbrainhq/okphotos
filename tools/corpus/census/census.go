// Package census reads the headers of the files on the sample drive and
// describes each one in a Record. Records carry file paths and stay on the
// local disk (OKPHOTOS_SAMPLES); only Summary output is aggregate.
package census

import (
	"bytes"
	"fmt"
	"image"
	"image/jpeg"
	"math"
	"os"
	"path"
	"strings"

	"okphotos/tools/corpus/tiffscan"
)

// Record describes one file of the drive.
type Record struct {
	Path      string `json:"path"` // relative to the drive root, "/" separated (private, local only)
	Dir       string `json:"dir"`  // relative directory (private, local only)
	Size      int64  `json:"size"`
	Ext       string `json:"ext"`  // lower case, with dot
	Kind      string `json:"kind"` // raw | jpeg | tiff | heic | video | appledouble | other
	Container string `json:"container,omitempty"`
	Make      string `json:"make,omitempty"`
	Model     string `json:"model,omitempty"`
	DNG       string `json:"dng_version,omitempty"`
	Damaged   string `json:"damaged,omitempty"` // "" | empty | truncated | unparseable | noraw
	DamageWhy string `json:"damage_detail,omitempty"`

	Raw      *Raw      `json:"raw,omitempty"`
	Image    *ImageIFD `json:"image,omitempty"` // main image of a TIFF scan
	Previews []Preview `json:"previews,omitempty"`
	Exif     Exif      `json:"exif"`
	Sony     *Sony     `json:"sony,omitempty"`

	// Opcode lists of the raw IFD, by list number (1, 2, 3): names (with the
	// plane count for warps) and a digest of each opcode's parameters.
	Opcodes       map[string][]string `json:"opcodes,omitempty"`
	OpcodeDigests map[string][]string `json:"opcode_digests,omitempty"`

	// Thumbnail statistics from the smallest decodable preview.
	Thumb *Thumb `json:"thumb,omitempty"`

	// Tag numbers seen, per IFD role ("ifd0", "raw", "exif", ...).
	Tags map[string][]uint16 `json:"tags,omitempty"`
}

// Raw describes the raw (CFA) IFD.
type Raw struct {
	Role        string    `json:"ifd"`
	Compression int       `json:"compression"`
	Photometric int       `json:"photometric"`
	BPS         int       `json:"bits"`
	Width       int       `json:"width"`
	Height      int       `json:"height"`
	CFARepeat   []int     `json:"cfa_repeat,omitempty"`
	CFAPattern  []int     `json:"cfa_pattern,omitempty"` // 0=R 1=G 2=B, row-major
	ActiveArea  []int     `json:"active_area,omitempty"` // top, left, bottom, right
	CropOrigin  []float64 `json:"default_crop_origin,omitempty"`
	CropSize    []float64 `json:"default_crop_size,omitempty"`
	UserCrop    []float64 `json:"default_user_crop,omitempty"` // top, left, bottom, right (fractions)
	BlackLevel  []float64 `json:"black_level,omitempty"`
	WhiteLevel  []float64 `json:"white_level,omitempty"`
	DataOffset  int64     `json:"data_offset"`
	DataBytes   int64     `json:"data_bytes"`
	Tiles       int       `json:"tiles,omitempty"`
	Strips      int       `json:"strips,omitempty"`
	ColorMatrix int       `json:"color_matrices,omitempty"` // number of ColorMatrix tags
	ForwardMat  int       `json:"forward_matrices,omitempty"`
	AsShotNeut  bool      `json:"as_shot_neutral,omitempty"`
	BaselineExp *float64  `json:"baseline_exposure,omitempty"`
	Illuminants []int     `json:"illuminants,omitempty"`
}

// ImageIFD describes the main image of a non-raw TIFF.
type ImageIFD struct {
	Width       int   `json:"width"`
	Height      int   `json:"height"`
	BPS         []int `json:"bits"`
	Samples     int   `json:"samples"`
	Compression int   `json:"compression"`
	Photometric int   `json:"photometric"`
	Planar      int   `json:"planar"`
	Predictor   int   `json:"predictor"`
	ICC         bool  `json:"icc"`
	Tiled       bool  `json:"tiled"`
}

// Preview is one embedded preview image.
type Preview struct {
	Role        string `json:"ifd"`
	Compression int    `json:"compression"`
	Width       int    `json:"width"`
	Height      int    `json:"height"`
	Offset      int64  `json:"offset"`
	Bytes       int64  `json:"bytes"`
}

// Exif holds the shooting parameters the picker uses.
type Exif struct {
	ISO        int       `json:"iso,omitempty"`
	Exposure   float64   `json:"exposure,omitempty"`
	FNumber    float64   `json:"fnumber,omitempty"`
	Focal      float64   `json:"focal,omitempty"`
	Focal35    int       `json:"focal35,omitempty"`
	ZoomRatio  float64   `json:"digital_zoom,omitempty"`
	Bias       float64   `json:"exposure_bias,omitempty"`
	Brightness *float64  `json:"brightness,omitempty"`
	LensModel  string    `json:"lens,omitempty"`
	LensSpec   []float64 `json:"lens_spec,omitempty"`
	Taken      string    `json:"taken,omitempty"` // DateTimeOriginal (private, local only)
}

// Sony holds the Sony raw-IFD tags that matter for the decoder and for lens
// correction (tag names as in ExifTool's Sony tables).
type Sony struct {
	RawFileType    *int    `json:"raw_file_type,omitempty"`   // 0x7000
	VignetteStatus *int    `json:"vignetting_corr,omitempty"` // 0x7031
	Vignette       []int64 `json:"vignetting_params,omitempty"`
	CAStatus       *int    `json:"ca_corr,omitempty"` // 0x7034
	CA             []int64 `json:"ca_params,omitempty"`
	DistStatus     *int    `json:"distortion_corr,omitempty"` // 0x7036
	Distortion     []int64 `json:"distortion_params,omitempty"`
	BlackLevel     []int64 `json:"black_level,omitempty"`    // 0x7310
	WBRGGB         []int64 `json:"wb_rggb_levels,omitempty"` // 0x7313
	WBGRB          []int64 `json:"wb_grb_levels,omitempty"`  // 0x7303
	CropTopLeft    []int64 `json:"crop_top_left,omitempty"`  // 0x74c7
	CropSize       []int64 `json:"crop_size,omitempty"`      // 0x74c8
	ToneCurve      []int64 `json:"tone_curve,omitempty"`     // 0x7010
	SR2Private     bool    `json:"sr2_private,omitempty"`    // 0xc634 present
}

// Thumb holds statistics of a small embedded preview, used to find
// overexposed frames without decoding the raw data.
type Thumb struct {
	Width   int     `json:"width"`
	Height  int     `json:"height"`
	Clipped float64 `json:"clipped"` // fraction of pixels with any channel >= 250
	Mean    float64 `json:"mean"`    // mean luma 0..255
}

// KindOf classifies a file by name.
func KindOf(name string) string {
	if strings.HasPrefix(name, "._") {
		return "appledouble"
	}
	switch strings.ToLower(path.Ext(name)) {
	case ".dng", ".arw":
		return "raw"
	case ".jpg", ".jpeg":
		return "jpeg"
	case ".tif", ".tiff":
		return "tiff"
	case ".heic", ".heif", ".hif":
		return "heic"
	case ".mp4", ".mov", ".mts", ".m4v", ".avi", ".mxf":
		return "video"
	}
	return "other"
}

// ScanFile reads the headers of one file. abs is the file on disk, rel its
// path relative to the drive root.
func ScanFile(abs, rel string, thumbs bool) Record {
	rec := Record{Path: rel, Dir: path.Dir(rel), Ext: strings.ToLower(path.Ext(rel)), Kind: KindOf(path.Base(rel))}
	fh, err := os.Open(abs)
	if err != nil {
		rec.Damaged, rec.DamageWhy = "unparseable", "open failed"
		return rec
	}
	defer fh.Close()
	st, err := fh.Stat()
	if err != nil {
		rec.Damaged, rec.DamageWhy = "unparseable", "stat failed"
		return rec
	}
	rec.Size = st.Size()
	if rec.Kind == "appledouble" || rec.Kind == "other" || rec.Kind == "video" || rec.Kind == "heic" {
		if rec.Size == 0 && rec.Kind != "appledouble" {
			rec.Damaged = "empty"
		}
		return rec
	}
	if rec.Size == 0 {
		rec.Damaged = "empty"
		return rec
	}
	if rec.Kind == "jpeg" {
		rec.Container = "jpeg"
		if w, h, ok := tiffscan.JPEGSize(fh, 0, rec.Size); ok {
			rec.Image = &ImageIFD{Width: w, Height: h}
		} else {
			rec.Damaged, rec.DamageWhy = "unparseable", "no JPEG frame header"
		}
		return rec
	}
	f, err := tiffscan.Parse(fh, rec.Size)
	if err != nil || f == nil || len(f.IFDs) == 0 {
		rec.Damaged = "unparseable"
		if err != nil {
			rec.DamageWhy = err.Error()
		}
		return rec
	}
	describe(&rec, f)
	if thumbs && rec.Damaged == "" {
		rec.Thumb = thumbStats(f, rec.Previews)
	}
	return rec
}

func describe(rec *Record, f *tiffscan.File) {
	str := func(tag uint16) string {
		if e, _, ok := f.Get(tag, nil); ok {
			return strings.TrimSpace(f.String(e))
		}
		return ""
	}
	rec.Make, rec.Model = str(tiffscan.TagMake), str(tiffscan.TagModel)
	if e, _, ok := f.Get(tiffscan.TagDNGVersion, nil); ok {
		if v, err := f.Uints(e); err == nil && len(v) == 4 {
			rec.DNG = fmt.Sprintf("%d.%d.%d.%d", v[0], v[1], v[2], v[3])
		}
	}
	switch {
	case rec.DNG != "":
		rec.Container = "dng"
	case rec.Ext == ".arw":
		rec.Container = "arw"
	default:
		rec.Container = "tiff"
	}

	// Tags seen per IFD role; the raw IFD is renamed "raw".
	rec.Tags = map[string][]uint16{}
	var rawIFD *tiffscan.IFD
	for _, d := range f.IFDs {
		ph := f.Uint(d, tiffscan.TagPhotometric, 0)
		if f.Uint(d, tiffscan.TagNewSubFileType, 0) == 0 && (ph == 32803 || ph == 34892) && rawIFD == nil {
			rawIFD = d
		}
	}
	for _, d := range f.IFDs {
		role := d.Role
		if d == rawIFD {
			role = "raw"
		} else if strings.HasSuffix(role, ".exif") {
			role = "exif"
		}
		rec.Tags[role] = append(rec.Tags[role], d.Order...)
	}

	// Exif.
	if e, _, ok := f.Get(tiffscan.TagISO, nil); ok {
		if v, err := f.Uints(e); err == nil && len(v) > 0 {
			rec.Exif.ISO = int(v[0])
		}
	}
	if rec.Exif.ISO == 0 || rec.Exif.ISO == 65535 {
		for _, t := range []uint16{tiffscan.TagRecExposureIndex, tiffscan.TagISOSpeed} {
			if e, _, ok := f.Get(t, nil); ok {
				if v, err := f.Uints(e); err == nil && len(v) > 0 && v[0] > 0 {
					rec.Exif.ISO = int(v[0])
					break
				}
			}
		}
	}
	flt := func(tag uint16) (float64, bool) {
		if e, _, ok := f.Get(tag, nil); ok {
			if v, err := f.Floats(e); err == nil && len(v) > 0 && !math.IsNaN(v[0]) && !math.IsInf(v[0], 0) {
				return v[0], true
			}
		}
		return 0, false
	}
	rec.Exif.Exposure, _ = flt(tiffscan.TagExposureTime)
	rec.Exif.FNumber, _ = flt(tiffscan.TagFNumber)
	rec.Exif.Focal, _ = flt(tiffscan.TagFocalLength)
	if v, ok := flt(tiffscan.TagFocal35); ok {
		rec.Exif.Focal35 = int(v)
	}
	rec.Exif.ZoomRatio, _ = flt(tiffscan.TagDigitalZoomRatio)
	rec.Exif.Bias, _ = flt(tiffscan.TagExposureBias)
	if v, ok := flt(tiffscan.TagBrightness); ok {
		rec.Exif.Brightness = &v
	}
	rec.Exif.LensModel = str(tiffscan.TagLensModel)
	if e, _, ok := f.Get(0xA432, nil); ok {
		rec.Exif.LensSpec, _ = f.Floats(e)
	}
	rec.Exif.Taken = str(tiffscan.TagDateTimeOriginal)

	// Damage: any referenced range past the end of the file.
	ext, errs := f.Extents()
	for _, x := range ext {
		if x.Offset < 0 || x.Length < 0 || x.Offset+x.Length > f.Size {
			rec.Damaged = "truncated"
			rec.DamageWhy = fmt.Sprintf("%s %s data ends at %d, file is %d bytes", x.Role, x.Kind, x.Offset+x.Length, f.Size)
			break
		}
	}
	if rec.Damaged == "" && len(f.PastEOF) > 0 {
		rec.Damaged, rec.DamageWhy = "truncated", f.PastEOF[0]
	}
	if rec.Damaged == "" && len(errs) > 0 {
		rec.Damaged, rec.DamageWhy = "truncated", errs[0]
	}

	// Previews: every non-raw IFD holding a JPEG, or an uncompressed RGB image.
	for _, d := range f.IFDs {
		if d == rawIFD || strings.HasSuffix(d.Role, ".exif") {
			continue
		}
		comp := int(f.Uint(d, tiffscan.TagCompression, 1))
		w, h := int(f.Uint(d, tiffscan.TagImageWidth, 0)), int(f.Uint(d, tiffscan.TagImageLength, 0))
		var off, n int64
		if e, ok := d.Entries[tiffscan.TagJPEGIFOffset]; ok {
			o, _ := f.Uints(e)
			c, _ := f.Uints(d.Entries[tiffscan.TagJPEGIFByteCount])
			if len(o) > 0 && len(c) > 0 {
				off, n = int64(o[0]), int64(c[0])
			}
		} else if e, ok := d.Entries[tiffscan.TagStripOffsets]; ok {
			o, _ := f.Uints(e)
			c, _ := f.Uints(d.Entries[tiffscan.TagStripByteCounts])
			if len(o) == 1 && len(c) == 1 {
				off, n = int64(o[0]), int64(c[0])
			}
		}
		if n == 0 || off+n > f.Size {
			continue
		}
		if rec.Container == "tiff" && d.Role == "ifd0" {
			continue // the scan itself, not a preview
		}
		if comp == 6 || comp == 7 {
			if jw, jh, ok := tiffscan.JPEGSize(f, off, n); ok {
				w, h = jw, jh
			}
		}
		if w == 0 || h == 0 {
			continue
		}
		rec.Previews = append(rec.Previews, Preview{Role: d.Role, Compression: comp, Width: w, Height: h, Offset: off, Bytes: n})
	}

	if rec.Container == "tiff" {
		d := f.IFDs[0]
		im := &ImageIFD{
			Width: int(f.Uint(d, tiffscan.TagImageWidth, 0)), Height: int(f.Uint(d, tiffscan.TagImageLength, 0)),
			Samples: int(f.Uint(d, tiffscan.TagSamplesPerPixel, 1)), Compression: int(f.Uint(d, tiffscan.TagCompression, 1)),
			Photometric: int(f.Uint(d, tiffscan.TagPhotometric, 0)), Planar: int(f.Uint(d, tiffscan.TagPlanarConfig, 1)),
			Predictor: int(f.Uint(d, 0x013D, 1)),
		}
		_, im.ICC = d.Entries[0x8773]
		if e, ok := d.Entries[tiffscan.TagBitsPerSample]; ok {
			v, _ := f.Uints(e)
			for _, x := range v {
				im.BPS = append(im.BPS, int(x))
			}
		}
		_, im.Tiled = d.Entries[tiffscan.TagTileOffsets]
		rec.Image = im
	}

	if rec.Kind == "raw" && rawIFD == nil {
		if rec.Damaged == "" {
			rec.Damaged, rec.DamageWhy = "noraw", "no CFA or LinearRaw IFD"
		}
		return
	}
	if rawIFD == nil {
		return
	}
	d := rawIFD
	ints := func(tag uint16) []int {
		e, ok := d.Entries[tag]
		if !ok {
			return nil
		}
		v, err := f.Uints(e)
		if err != nil {
			return nil
		}
		out := make([]int, len(v))
		for i, x := range v {
			out[i] = int(x)
		}
		return out
	}
	floats := func(tag uint16) []float64 {
		e, ok := d.Entries[tag]
		if !ok {
			return nil
		}
		v, _ := f.Floats(e)
		return v
	}
	r := &Raw{
		Role:        d.Role,
		Compression: int(f.Uint(d, tiffscan.TagCompression, 1)),
		Photometric: int(f.Uint(d, tiffscan.TagPhotometric, 0)),
		BPS:         int(f.Uint(d, tiffscan.TagBitsPerSample, 0)),
		Width:       int(f.Uint(d, tiffscan.TagImageWidth, 0)),
		Height:      int(f.Uint(d, tiffscan.TagImageLength, 0)),
		CFARepeat:   ints(tiffscan.TagCFARepeatPattern),
		CFAPattern:  ints(tiffscan.TagCFAPattern),
		ActiveArea:  ints(tiffscan.TagActiveArea),
		CropOrigin:  floats(tiffscan.TagDefaultCropOrig),
		CropSize:    floats(tiffscan.TagDefaultCropSize),
		UserCrop:    floats(tiffscan.TagDefaultUserCrop),
		BlackLevel:  floats(tiffscan.TagBlackLevel),
		WhiteLevel:  floats(tiffscan.TagWhiteLevel),
	}
	for _, x := range ext {
		if x.Role == d.Role {
			if r.DataOffset == 0 || x.Offset < r.DataOffset {
				r.DataOffset = x.Offset
			}
			r.DataBytes += x.Length
			if x.Kind == "tiles" {
				r.Tiles++
			} else {
				r.Strips++
			}
		}
	}
	// Colour tags may sit in IFD0 (DNG) rather than in the raw IFD.
	for _, t := range []uint16{tiffscan.TagColorMatrix1, tiffscan.TagColorMatrix2} {
		if _, _, ok := f.Get(t, nil); ok {
			r.ColorMatrix++
		}
	}
	for _, t := range []uint16{tiffscan.TagForwardMatrix1, tiffscan.TagForwardMatrix2} {
		if _, _, ok := f.Get(t, nil); ok {
			r.ForwardMat++
		}
	}
	_, _, r.AsShotNeut = f.Get(tiffscan.TagAsShotNeutral, nil)
	if e, _, ok := f.Get(tiffscan.TagBaselineExposure, nil); ok {
		if v, err := f.Floats(e); err == nil && len(v) > 0 {
			r.BaselineExp = &v[0]
		}
	}
	for _, t := range []uint16{tiffscan.TagCalibIllum1, tiffscan.TagCalibIllum2} {
		if e, _, ok := f.Get(t, nil); ok {
			if v, err := f.Uints(e); err == nil && len(v) > 0 {
				r.Illuminants = append(r.Illuminants, int(v[0]))
			}
		}
	}
	rec.Raw = r

	// DNG opcode lists (in the raw IFD per DNG 1.6, but look everywhere).
	for i, t := range []uint16{tiffscan.TagOpcodeList1, tiffscan.TagOpcodeList2, tiffscan.TagOpcodeList3} {
		e, _, ok := f.Get(t, nil)
		if !ok {
			continue
		}
		if rec.Opcodes == nil {
			rec.Opcodes = map[string][]string{}
		}
		key := fmt.Sprintf("%d", i+1)
		b, err := f.Raw(e)
		if err != nil {
			rec.Opcodes[key] = []string{"unreadable"}
			continue
		}
		ops, err := tiffscan.ParseOpcodes(b)
		names, digests := []string{}, []string{}
		for _, o := range ops {
			n := o.Name
			if o.Planes > 0 {
				n = fmt.Sprintf("%s(planes=%d)", n, o.Planes)
			}
			if o.Flags&1 != 0 {
				n += "[optional]"
			}
			names = append(names, n)
			digests = append(digests, o.Digest)
		}
		if rec.OpcodeDigests == nil {
			rec.OpcodeDigests = map[string][]string{}
		}
		rec.OpcodeDigests[key] = digests
		if err != nil {
			names = append(names, "malformed")
		}
		rec.Opcodes[key] = names
	}

	if strings.EqualFold(rec.Make, "SONY") || rec.Container == "arw" {
		s := &Sony{}
		one := func(tag uint16) *int {
			if e, ok := d.Entries[tag]; ok {
				if v, err := f.Ints(e); err == nil && len(v) > 0 {
					x := int(v[0])
					return &x
				}
			}
			return nil
		}
		arr := func(tag uint16) []int64 {
			if e, ok := d.Entries[tag]; ok {
				v, _ := f.Ints(e)
				return v
			}
			return nil
		}
		s.RawFileType = one(0x7000)
		s.VignetteStatus, s.Vignette = one(0x7031), arr(0x7032)
		s.CAStatus, s.CA = one(0x7034), arr(0x7035)
		s.DistStatus, s.Distortion = one(0x7036), arr(0x7037)
		s.BlackLevel, s.WBRGGB, s.WBGRB = arr(0x7310), arr(0x7313), arr(0x7303)
		s.CropTopLeft, s.CropSize = arr(0x74C7), arr(0x74C8)
		s.ToneCurve = arr(0x7010)
		_, _, s.SR2Private = f.Get(tiffscan.TagDNGPrivateData, nil)
		rec.Sony = s
	}
}

// thumbStats decodes the smallest preview at least 120 px wide (JPEG only)
// and measures clipping and mean luma.
func thumbStats(f *tiffscan.File, ps []Preview) *Thumb {
	best := -1
	for i, p := range ps {
		if (p.Compression != 6 && p.Compression != 7) || p.Width < 120 || p.Bytes > 4<<20 {
			continue
		}
		if best < 0 || p.Width*p.Height < ps[best].Width*ps[best].Height {
			best = i
		}
	}
	if best < 0 {
		return nil
	}
	p := ps[best]
	buf := make([]byte, p.Bytes)
	if _, err := f.ReadAt(buf, p.Offset); err != nil {
		return nil
	}
	img, err := jpeg.Decode(bytes.NewReader(buf))
	if err != nil {
		return nil
	}
	return stats(img)
}

func stats(img image.Image) *Thumb {
	b := img.Bounds()
	var clipped, n int
	var sum float64
	for y := b.Min.Y; y < b.Max.Y; y++ {
		for x := b.Min.X; x < b.Max.X; x++ {
			r, g, bl, _ := img.At(x, y).RGBA()
			r8, g8, b8 := r>>8, g>>8, bl>>8
			if r8 >= 250 || g8 >= 250 || b8 >= 250 {
				clipped++
			}
			sum += 0.2126*float64(r8) + 0.7152*float64(g8) + 0.0722*float64(b8)
			n++
		}
	}
	if n == 0 {
		return nil
	}
	return &Thumb{Width: b.Dx(), Height: b.Dy(), Clipped: float64(clipped) / float64(n), Mean: sum / float64(n)}
}
