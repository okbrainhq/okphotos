package cache

import (
	"errors"
	"fmt"
	"path"
	"strconv"
	"strings"
)

// Kind is one class of cache entry. Each has its own directory, cap and LRU order.
type Kind int

const (
	Thumbs    Kind = iota // thumbs/ab/cd/<sha>-<rev>.jpg, 384 px. Never evicted.
	Previews              // previews/ab/cd/<sha>-<rev>.jpg, 2048 px rendered. LRU.
	Embedded              // embedded/ab/cd/<sha>.jpg, camera-embedded preview. LRU.
	Originals             // originals/ab/cd/<sha>.<ext>, content hashes to <sha>. LRU, capped.
	Proxies               // proxies/ab/cd/<sha>.okpx, demosaiced linear proxy. LRU.
	numKinds
)

// Kinds lists every kind in directory order.
var Kinds = []Kind{Thumbs, Previews, Embedded, Originals, Proxies}

var kindNames = [numKinds]string{"thumbs", "previews", "embedded", "originals", "proxies"}

// String returns the directory name of the kind ("thumbs", "originals", ...).
func (k Kind) String() string {
	if k < 0 || k >= numKinds {
		return "kind(" + strconv.Itoa(int(k)) + ")"
	}
	return kindNames[k]
}

// ParseKind is the inverse of String.
func ParseKind(s string) (Kind, error) {
	for i, n := range kindNames {
		if n == s {
			return Kind(i), nil
		}
	}
	return 0, fmt.Errorf("cache: unknown kind %q", s)
}

// Evictable reports whether LRU eviction applies to the kind. Thumbnails are never evicted.
func (k Kind) Evictable() bool { return k != Thumbs && k.valid() }

func (k Kind) valid() bool  { return k >= 0 && k < numKinds }
func (k Kind) hasRev() bool { return k == Thumbs || k == Previews }
func (k Kind) hasExt() bool { return k == Originals }
func (k Kind) suffix() string {
	switch k {
	case Thumbs, Previews, Embedded:
		return ".jpg"
	case Proxies:
		return ".okpx"
	}
	return ""
}

// Key identifies an entry within a kind.
//
//   - SHA is the asset's SHA-256 as 64 hex characters (upper case is folded to lower).
//   - Rev is the asset's edit_rev; used by Thumbs and Previews only, must be 0 for other kinds.
//   - Ext is the original's extension; used by Originals only ("DNG", ".dng" and "dng" are the
//     same; empty means "bin"), must be empty for other kinds.
type Key struct {
	SHA string
	Rev int64
	Ext string
}

// ErrBadKey is wrapped by every key validation error.
var ErrBadKey = errors.New("cache: invalid key")

func badKey(format string, a ...any) error {
	return fmt.Errorf("%w: %s", ErrBadKey, fmt.Sprintf(format, a...))
}

// normalize validates key for kind and returns it in canonical form.
func (k Kind) normalize(key Key) (Key, error) {
	if !k.valid() {
		return key, badKey("unknown kind %d", int(k))
	}
	key.SHA = strings.ToLower(key.SHA)
	if !isHex(key.SHA, 64) {
		return key, badKey("sha %q is not 64 hex characters", key.SHA)
	}
	if k.hasRev() {
		if key.Rev < 0 {
			return key, badKey("negative rev %d", key.Rev)
		}
	} else if key.Rev != 0 {
		return key, badKey("%s entries have no rev", k)
	}
	if k.hasExt() {
		key.Ext = NormExt(key.Ext)
		if !validExt(key.Ext) {
			return key, badKey("extension %q", key.Ext)
		}
	} else if key.Ext != "" {
		return key, badKey("%s entries have no extension", k)
	}
	return key, nil
}

// NormExt turns a file extension into the form used in originals/: without the dot, lower
// case, and "bin" when empty (STORAGE.md 4).
func NormExt(ext string) string {
	ext = strings.ToLower(strings.TrimPrefix(ext, "."))
	if ext == "" {
		return "bin"
	}
	return ext
}

func validExt(ext string) bool {
	if len(ext) == 0 || len(ext) > 16 {
		return false
	}
	for i := 0; i < len(ext); i++ {
		c := ext[i]
		if !(c >= 'a' && c <= 'z' || c >= '0' && c <= '9') {
			return false
		}
	}
	return true
}

func isHex(s string, n int) bool {
	if len(s) != n {
		return false
	}
	for i := 0; i < len(s); i++ {
		c := s[i]
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return false
		}
	}
	return true
}

// Name returns the file name of the entry (no directories), for example
// "9f86d081…-3.jpg" for a thumbnail or "9f86d081….dng" for an original.
func (k Kind) Name(key Key) (string, error) {
	key, err := k.normalize(key)
	if err != nil {
		return "", err
	}
	return k.name(key), nil
}

func (k Kind) name(key Key) string {
	switch {
	case k.hasRev():
		return key.SHA + "-" + strconv.FormatInt(key.Rev, 10) + k.suffix()
	case k.hasExt():
		return key.SHA + "." + key.Ext
	}
	return key.SHA + k.suffix()
}

// RelPath returns the entry's path relative to the cache directory, with forward slashes:
// "<kind>/ab/cd/<name>".
func (k Kind) RelPath(key Key) (string, error) {
	name, err := k.Name(key)
	if err != nil {
		return "", err
	}
	return relPath(k, name), nil
}

func relPath(k Kind, name string) string {
	return path.Join(k.String(), name[0:2], name[2:4], name)
}

// ParseName is the inverse of Name. It accepts only canonical names.
func (k Kind) ParseName(name string) (Key, error) {
	if !k.valid() {
		return Key{}, badKey("unknown kind %d", int(k))
	}
	if len(name) < 65 {
		return Key{}, badKey("name %q", name)
	}
	key := Key{SHA: name[:64]}
	rest := name[64:]
	switch {
	case k.hasRev():
		if !strings.HasPrefix(rest, "-") || !strings.HasSuffix(rest, k.suffix()) {
			return Key{}, badKey("name %q", name)
		}
		digits := strings.TrimSuffix(rest[1:], k.suffix())
		rev, err := strconv.ParseInt(digits, 10, 64)
		if err != nil || rev < 0 || strconv.FormatInt(rev, 10) != digits {
			return Key{}, badKey("name %q", name)
		}
		key.Rev = rev
	case k.hasExt():
		if !strings.HasPrefix(rest, ".") {
			return Key{}, badKey("name %q", name)
		}
		key.Ext = rest[1:]
	default:
		if rest != k.suffix() {
			return Key{}, badKey("name %q", name)
		}
	}
	norm, err := k.normalize(key)
	if err != nil || k.name(norm) != name {
		return Key{}, badKey("name %q", name)
	}
	return norm, nil
}
