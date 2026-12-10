package ingest

import (
	"path"
	"strings"
)

// Format is what a file is, decided by its extension (case-insensitive). It is finer than the
// catalog's asset kind: TIFF and HEIC are catalogued as kind "other" with their own
// develop reason.
type Format string

// Formats.
const (
	FormatRAW   Format = "raw"
	FormatJPEG  Format = "jpeg"
	FormatTIFF  Format = "tiff"
	FormatHEIC  Format = "heic"
	FormatVideo Format = "video"
	FormatOther Format = "other"
)

var formatByExt = map[string]Format{}

func init() {
	for f, exts := range map[Format]string{
		// RAW: DNG and Sony ARW have decoders (PLAN 7.1); the others import with their
		// embedded preview when the container parser can read them, without one otherwise.
		FormatRAW:   "dng arw srf sr2 cr2 cr3 crw nef nrw raf orf rw2 rwl pef srw 3fr iiq erf kdc dcr mrw mos x3f",
		FormatJPEG:  "jpg jpeg jpe",
		FormatTIFF:  "tif tiff",
		FormatHEIC:  "heic heif hif avif",
		FormatVideo: "mov mp4 m4v avi mts m2ts mkv 3gp mpg mpeg wmv webm",
	} {
		for _, e := range strings.Fields(exts) {
			formatByExt[e] = f
		}
	}
}

// FormatOf classifies a file name by its extension.
func FormatOf(name string) Format {
	if f, ok := formatByExt[strings.ToLower(strings.TrimPrefix(path.Ext(name), "."))]; ok {
		return f
	}
	return FormatOther
}

// CatalogKind is the asset kind stored in the catalog (raw, jpeg, video, other).
func (f Format) CatalogKind() string {
	switch f {
	case FormatRAW:
		return "raw"
	case FormatJPEG:
		return "jpeg"
	case FormatVideo:
		return "video"
	}
	return "other"
}

// containerParsed reports whether the C container parser reads the format (TIFF-based files):
// only those get the out-of-process first decode and can be detected as truncated.
func (f Format) containerParsed() bool { return f == FormatRAW || f == FormatTIFF }

// developReason is the catalog develop_reason of a file of this format before its metadata is
// known ("" = Develop can open it).
func (f Format) developReason() string {
	switch f {
	case FormatRAW:
		return ""
	case FormatJPEG:
		return "jpeg"
	case FormatTIFF:
		return "tiff"
	case FormatVideo:
		return "video"
	}
	return "other"
}

// inboxExt is the extension of the inbox and originals file names (STORAGE.md 4): lower case
// without the dot, "bin" when empty or not of the form [a-z0-9]{1,16} (internal/cache rule).
func inboxExt(name string) string {
	ext := strings.ToLower(strings.TrimPrefix(path.Ext(name), "."))
	if ext == "" || len(ext) > 16 {
		return "bin"
	}
	for i := 0; i < len(ext); i++ {
		if c := ext[i]; !(c >= 'a' && c <= 'z' || c >= '0' && c <= '9') {
			return "bin"
		}
	}
	return ext
}

// baseName is the name without its extension, for RAW+JPEG pairing and collision suffixes.
func splitExt(name string) (base, ext string) {
	ext = path.Ext(name)
	if ext == name { // ".profile": no base (such names are ignored anyway)
		return name, ""
	}
	return strings.TrimSuffix(name, ext), ext
}
