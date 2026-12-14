package fsx

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"net"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"
)

// RootPath is the absolute directory path of a storage root. It is opaque on purpose: no method
// returns the path as a string that can be handed to os, io/ioutil or filepath.Walk, so code
// outside fsx cannot build a file name under a root (see the package documentation and the lint
// test). It enters the program through UnmarshalText / UnmarshalJSON (config file, API body,
// command-line flag via flag.TextVar) and leaves it through MarshalText / MarshalJSON (config
// file, API response). Tests may use ParseRootPath.
//
// The zero value means "no path configured".
type RootPath struct {
	p               string // original URI or clean absolute local path
	endpoint, share string // nonempty only for OKDisk
}

// ParseRootPath makes a RootPath from an absolute path or OKDisk URI. It is lexical only: no system call is
// made, so a hung mount cannot block configuration loading. Outside fsx it may be called only
// from tests; the lint test enforces that.
func ParseRootPath(s string) (RootPath, error) {
	if strings.HasPrefix(s, "okdisk://") {
		return parseOKDisk(s)
	}
	if s == "" {
		return RootPath{}, &RootPathError{Path: s, Reason: ReasonNotAbsolute}
	}
	if strings.ContainsRune(s, 0) || !filepath.IsAbs(s) {
		return RootPath{}, &RootPathError{Path: s, Reason: ReasonNotAbsolute}
	}
	return RootPath{p: filepath.Clean(s)}, nil
}

// ValidRootLocation applies the stricter config/API rule: never clean user input.
func ValidRootLocation(s string) bool {
	r, err := ParseRootPath(s)
	return err == nil && r.p == s
}

func (r RootPath) IsOKDisk() bool { return r.endpoint != "" }

func parseOKDisk(s string) (RootPath, error) {
	bad := &RootPathError{Path: s, Reason: ReasonNotAbsolute}
	u, err := url.Parse(s)
	if err != nil || u.User != nil || u.Hostname() == "" || strings.HasSuffix(u.Host, ":") || strings.ContainsAny(s, "?#\\") || strings.Contains(strings.ToLower(s), "%2f") {
		return RootPath{}, bad
	}
	host := strings.ToLower(u.Hostname())
	if strings.HasPrefix(u.Host, "[") {
		ip := net.ParseIP(host)
		if ip == nil || !strings.Contains(host, ":") {
			return RootPath{}, bad
		}
		host = ip.String()
	} else {
		for _, label := range strings.Split(host, ".") {
			if label == "" || len(label) > 63 || label[0] == '-' || label[len(label)-1] == '-' {
				return RootPath{}, bad
			}
			for _, c := range label {
				if !(c >= 'a' && c <= 'z' || c >= '0' && c <= '9' || c == '-') {
					return RootPath{}, bad
				}
			}
		}
	}
	port := u.Port()
	if port == "" {
		port = "8773"
	}
	n, err := strconv.ParseUint(port, 10, 16)
	if err != nil || n == 0 {
		return RootPath{}, bad
	}
	share := strings.TrimPrefix(u.Path, "/")
	if !safeName(share) {
		return RootPath{}, bad
	}
	return RootPath{p: s, endpoint: net.JoinHostPort(host, strconv.Itoa(int(n))), share: share}, nil
}

// Validate decoded paths as-is, before any filesystem or URL cleaning.
func safeName(s string) bool {
	return utf8.ValidString(s) && !strings.Contains(s, `\`) && strings.IndexFunc(s, unicode.IsControl) < 0 && fs.ValidPath(s) && s != "."
}

// IsZero reports whether no path is set.
func (r RootPath) IsZero() bool { return r.p == "" }

// Equal reports whether two root paths are lexically equal.
func (r RootPath) Equal(o RootPath) bool {
	return r.p == o.p || r.IsOKDisk() && r.endpoint == o.endpoint && r.share == o.share
}

// String is for logs and error messages only. Its form, fsx.RootPath("/a/b"), is deliberately
// not a usable file name.
func (r RootPath) String() string { return "fsx.RootPath(" + strconv.Quote(r.p) + ")" }

// MarshalText returns the path. Outside fsx it is called only by encoding/json and friends;
// the lint test forbids calling it directly.
func (r RootPath) MarshalText() ([]byte, error) { return []byte(r.p), nil }

// UnmarshalText parses an absolute path. The empty text gives the zero value (unset).
func (r *RootPath) UnmarshalText(b []byte) error {
	if len(b) == 0 {
		*r = RootPath{}
		return nil
	}
	p, err := ParseRootPath(string(b))
	if err != nil {
		return err
	}
	*r = p
	return nil
}

// Contains reports whether the local path p is the root itself or lies inside it. The
// comparison is made on cleaned paths, and again after resolving symbolic links where that is
// possible. Use it to refuse STATE or CACHE inside a root, and to notice that an import source
// lies inside a tier root (then offer add-in-place, which goes through fsx).
func (r RootPath) Contains(p string) bool {
	if r.IsOKDisk() || strings.HasPrefix(p, "okdisk://") {
		o, err := ParseRootPath(p)
		return err == nil && r.IsOKDisk() && r.endpoint == o.endpoint && within(r.share, o.share)
	}
	if r.p == "" || p == "" {
		return false
	}
	abs, err := filepath.Abs(p)
	if err != nil {
		return false
	}
	if within(r.p, abs) {
		return true
	}
	rr, ok1 := resolve(r.p)
	ra, ok2 := resolve(abs)
	if ok1 || ok2 {
		return within(rr, ra)
	}
	return false
}

// Rel returns p relative to the root as a forward-slash rel, when p lies strictly inside it.
func (r RootPath) Rel(p string) (string, bool) {
	if r.IsOKDisk() || strings.HasPrefix(p, "okdisk://") {
		o, err := ParseRootPath(p)
		if err == nil && r.IsOKDisk() && r.endpoint == o.endpoint && strings.HasPrefix(o.share, r.share+"/") {
			rel := o.share[len(r.share)+1:]
			if ValidRel(rel) == nil {
				return rel, true
			}
		}
		return "", false
	}
	if r.p == "" {
		return "", false
	}
	abs, err := filepath.Abs(p)
	if err != nil {
		return "", false
	}
	for _, pair := range [][2]string{{r.p, abs}, {resolveOr(r.p), resolveOr(abs)}} {
		if pair[0] != pair[1] && within(pair[0], pair[1]) {
			rel, err := filepath.Rel(pair[0], pair[1])
			if err == nil && ValidRel(filepath.ToSlash(rel)) == nil {
				return filepath.ToSlash(rel), true
			}
		}
	}
	return "", false
}

// within reports whether child is parent or below it. Both must be clean and absolute.
func within(parent, child string) bool {
	if parent == child {
		return true
	}
	if parent == string(filepath.Separator) {
		return strings.HasPrefix(child, parent)
	}
	return strings.HasPrefix(child, parent+string(filepath.Separator))
}

// resolveTimeout bounds symlink resolution, which touches the file system and could hang on a
// dead mount.
const resolveTimeout = 5 * time.Second

// resolve evaluates symbolic links in p. For a path that does not exist yet it resolves the
// longest existing prefix. ok is false when nothing could be resolved in time.
func resolve(p string) (string, bool) {
	type res struct {
		s  string
		ok bool
	}
	ch := make(chan res, 1)
	go func() {
		rest := ""
		cur := p
		for {
			if r, err := filepath.EvalSymlinks(cur); err == nil {
				ch <- res{filepath.Join(r, rest), true}
				return
			}
			parent := filepath.Dir(cur)
			if parent == cur {
				ch <- res{p, false}
				return
			}
			rest = filepath.Join(filepath.Base(cur), rest)
			cur = parent
		}
	}()
	ctx, cancel := context.WithTimeout(context.Background(), resolveTimeout)
	defer cancel()
	select {
	case r := <-ch:
		return r.s, r.ok
	case <-ctx.Done():
		return p, false
	}
}

func resolveOr(p string) string { r, _ := resolve(p); return r }

// Reasons of a RootPathError; the same words as `root_invalid` in docs/API.md 8.1.
const (
	ReasonNotAbsolute = "not_absolute"
	ReasonNotFound    = "not_found"
	ReasonNotDir      = "not_dir"
	ReasonNotWritable = "not_writable"
	ReasonOverlap     = "overlap"
	ReasonInsideState = "inside_state"
)

// RootPathError says why a root path configuration is refused.
type RootPathError struct {
	Role   Role
	Path   string
	Reason string
	Other  Role // for overlap: the other role
}

func (e *RootPathError) Error() string {
	s := "fsx: root path"
	if e.Role != "" {
		s += " for " + string(e.Role)
	}
	s += ": " + e.Reason
	if e.Other != "" {
		s += " with " + string(e.Other)
	}
	return s
}

// CheckRoots checks a configuration of root paths (STORAGE.md 3.2): every pair is different
// and neither contains the other, and no local path (STATE, CACHE) is inside a root or
// contains one. Zero RootPaths are unset and skipped. The comparison is made on cleaned paths
// and again after resolving symbolic links.
func CheckRoots(roots map[Role]RootPath, local ...string) error {
	roles := make([]Role, 0, len(roots))
	for _, r := range Roles {
		if p, ok := roots[r]; ok && !p.IsZero() {
			roles = append(roles, r)
		}
	}
	for i, a := range roles {
		for _, b := range roles[i+1:] {
			pa, pb := roots[a], roots[b]
			if pa.Contains(pb.p) || pb.Contains(pa.p) {
				return &RootPathError{Role: b, Path: pb.p, Reason: ReasonOverlap, Other: a}
			}
		}
	}
	for _, r := range roles {
		p := roots[r]
		for _, l := range local {
			if l == "" {
				continue
			}
			if p.Contains(l) {
				return &RootPathError{Role: r, Path: p.p, Reason: ReasonInsideState}
			}
			if la, err := filepath.Abs(l); err == nil {
				lr := RootPath{p: filepath.Clean(la)}
				if lr.Contains(p.p) {
					return &RootPathError{Role: r, Path: p.p, Reason: ReasonInsideState}
				}
			}
		}
	}
	return nil
}

// CheckRootDirReadable checks that the path is an existing, readable directory (reasons
// not_found, not_dir). Used for read-only backup inspection/configuration where write access is
// not required to list or restore snapshots.
func CheckRootDirReadable(p RootPath) error {
	if err := CheckRootDir(p); err != nil {
		var pe *RootPathError
		if errors.As(err, &pe) && pe.Reason == ReasonNotWritable {
			if !p.IsOKDisk() {
				if f, rerr := os.Open(p.p); rerr != nil {
					return &RootPathError{Path: p.p, Reason: ReasonNotWritable}
				} else {
					f.Close()
				}
			}
			return nil
		}
		return err
	}
	return nil
}

// CheckRootDir checks that the path is an existing, writable directory (reasons not_found,
// not_dir, not_writable). It makes a stat and an access check, bounded by a timeout.
func CheckRootDir(p RootPath) error {
	if p.IsOKDisk() {
		return checkRemoteDir(p)
	}
	if p.IsZero() {
		return &RootPathError{Reason: ReasonNotAbsolute}
	}
	ch := make(chan error, 1)
	go func() {
		fi, err := os.Stat(p.p)
		switch {
		case err != nil:
			ch <- &RootPathError{Path: p.p, Reason: ReasonNotFound}
		case !fi.IsDir():
			ch <- &RootPathError{Path: p.p, Reason: ReasonNotDir}
		case !writable(p.p):
			ch <- &RootPathError{Path: p.p, Reason: ReasonNotWritable}
		default:
			ch <- nil
		}
	}()
	select {
	case err := <-ch:
		return err
	case <-time.After(resolveTimeout):
		return &RootPathError{Path: p.p, Reason: ReasonNotFound}
	}
}

// ---- relative paths ---------------------------------------------------------------------

// MarkerDir is the directory of the marker, the trash and the probe inside every root.
const MarkerDir = ".okphotos"

// MarkerRel is the marker file.
const MarkerRel = MarkerDir + "/root.json"

// TrashDir is the trash directory inside a tier root (STORAGE.md 8.4).
const TrashDir = MarkerDir + "/trash"

const probePrefix = MarkerDir + "/probe-"

// ValidRel checks a relative path (STORAGE.md 1 and 5.1): forward slashes, not absolute, no
// empty, "." or ".." segment, no NUL, valid UTF-8, and nothing under .okphotos/ except the
// trash (and the probe directory, which fsx manages itself).
func ValidRel(rel string) error {
	if rel == "" || strings.HasPrefix(rel, "/") || strings.HasSuffix(rel, "/") ||
		strings.ContainsRune(rel, 0) || !utf8.ValidString(rel) {
		return badPath(rel)
	}
	for _, seg := range strings.Split(rel, "/") {
		if seg == "" || seg == "." || seg == ".." {
			return badPath(rel)
		}
	}
	if rel == MarkerDir || strings.HasPrefix(rel, MarkerDir+"/") {
		if rel == TrashDir || strings.HasPrefix(rel, TrashDir+"/") || strings.HasPrefix(rel, probePrefix) {
			return nil
		}
		return badPath(rel)
	}
	return nil
}

func badPath(rel string) error {
	return fmt.Errorf("%w: %q", ErrBadPath, rel)
}

// splitRel returns the parent rel ("" for the root) and the base name.
func splitRel(rel string) (dir, name string) {
	i := strings.LastIndexByte(rel, '/')
	if i < 0 {
		return "", rel
	}
	return rel[:i], rel[i+1:]
}

func joinRel(dir, name string) string {
	if dir == "" {
		return name
	}
	return dir + "/" + name
}

// ---- temp names ---------------------------------------------------------------------------

const partInfix = ".part-"

// PartName is the temp name of a Put of rel owned by operation op: `<dir>/.<name>.part-<op>`.
func PartName(rel string, op int64) string { return partNameToken(rel, strconv.FormatInt(op, 10)) }

func partNameToken(rel, tok string) string {
	dir, name := splitRel(rel)
	return joinRel(dir, "."+name+partInfix+tok)
}

// ParsePartName recognises a temp name. It returns the final rel the write was for and its
// token: the decimal ops.id (op >= 0, byOp true) or "x" + 8 hex digits (byOp false).
func ParsePartName(rel string) (final string, op int64, byOp bool, ok bool) {
	dir, name := splitRel(rel)
	if !strings.HasPrefix(name, ".") {
		return "", 0, false, false
	}
	i := strings.LastIndex(name, partInfix)
	if i <= 1 {
		return "", 0, false, false
	}
	base, tok := name[1:i], name[i+len(partInfix):]
	if base == "" || tok == "" {
		return "", 0, false, false
	}
	final = joinRel(dir, base)
	if n, err := strconv.ParseInt(tok, 10, 64); err == nil && n >= 0 && strconv.FormatInt(n, 10) == tok {
		return final, n, true, true
	}
	if len(tok) == 9 && tok[0] == 'x' && isLowerHex(tok[1:]) {
		return final, 0, false, true
	}
	return "", 0, false, false
}

// IsPartName reports whether rel is a temp name of a Put.
func IsPartName(rel string) bool { _, _, _, ok := ParsePartName(rel); return ok }

func isLowerHex(s string) bool {
	for i := 0; i < len(s); i++ {
		c := s[i]
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return false
		}
	}
	return s != ""
}

// ---- trash --------------------------------------------------------------------------------

// TrashPath is `.okphotos/trash/<YYYY-MM-DD>/<rel>`, the UTC date of created (STORAGE.md 8.4).
func TrashPath(rel string, created time.Time) string {
	return TrashDir + "/" + created.UTC().Format("2006-01-02") + "/" + rel
}

// TrashClashPath is TrashPath with `.<op>` appended, for when the trash name is taken.
func TrashClashPath(rel string, created time.Time, op int64) string {
	return TrashPath(rel, created) + "." + strconv.FormatInt(op, 10)
}

// IsTrashPath reports whether rel is inside the trash.
func IsTrashPath(rel string) bool { return strings.HasPrefix(rel, TrashDir+"/") }

// ---- names ----------------------------------------------------------------------------------

// SameName reports whether two file names are equal under Unicode simple case folding
// (STORAGE.md 5.1 and 16.5). No normalisation: NFC and NFD forms are different names.
func SameName(a, b string) bool { return strings.EqualFold(a, b) }

// FoldName returns a key such that FoldName(a) == FoldName(b) exactly when SameName(a, b).
// Each rune is replaced by the smallest rune of its simple case folding orbit. The catalog
// can index it to enforce the same rule on (folder_id, name).
func FoldName(s string) string {
	var b strings.Builder
	b.Grow(len(s))
	for _, r := range s {
		min := r
		for f := unicode.SimpleFold(r); f != r; f = unicode.SimpleFold(f) {
			if f < min {
				min = f
			}
		}
		b.WriteRune(min)
	}
	return b.String()
}

// cleanRelForWalk accepts "" (the whole root) as well as a valid rel.
func cleanRelForWalk(rel string) error {
	if rel == "" {
		return nil
	}
	return ValidRel(rel)
}
