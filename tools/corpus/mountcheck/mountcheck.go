// Package mountcheck refuses access to the sample drive unless it is mounted
// read-only (PLAN.md 10.1, rule 2).
//
// The check reads a mount table (Linux /proc/self/mounts, or the output of
// mount(8) on macOS), finds the mount that holds the drive path (the longest
// mount point that is a prefix of the resolved path) and requires the "ro"
// option on it. Every mount nested below the drive path must be read-only too,
// because a recursive walk would enter it. A path that is not mounted at all
// resolves to its parent file system (usually "/", read-write) and is refused,
// so an empty mount point is never mistaken for the drive.
package mountcheck

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
)

// Entry is one line of a mount table.
type Entry struct {
	Source  string
	Target  string
	FSType  string
	Options []string
	Line    string // the line as read, for reporting
}

// ReadOnly reports whether the options carry "ro" ("read-only" on macOS).
func (e Entry) ReadOnly() bool {
	for _, o := range e.Options {
		if o == "ro" || o == "read-only" || o == "rdonly" {
			return true
		}
	}
	return false
}

// ErrNotReadOnly is returned (wrapped) when the drive is not mounted read-only.
var ErrNotReadOnly = errors.New("drive is not mounted read-only")

// ErrNotMounted is returned (wrapped) when no dedicated mount holds the path.
var ErrNotMounted = errors.New("drive is not mounted")

// unescape decodes the octal escapes (\040 space, \011 tab, \012 newline,
// \134 backslash) used in /proc/self/mounts.
func unescape(s string) string {
	if !strings.Contains(s, `\`) {
		return s
	}
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		if s[i] == '\\' && isOct(s, i+1) {
			v := (s[i+1]-'0')*64 + (s[i+2]-'0')*8 + (s[i+3] - '0')
			b.WriteByte(v)
			i += 3
			continue
		}
		b.WriteByte(s[i])
	}
	return b.String()
}

func isOct(s string, i int) bool {
	if i+3 > len(s) {
		return false
	}
	for j := i; j < i+3; j++ {
		if s[j] < '0' || s[j] > '7' {
			return false
		}
	}
	return true
}

// ParseLinux parses the /proc/self/mounts (fstab) format:
// "source target fstype options dump pass".
func ParseLinux(r io.Reader) ([]Entry, error) {
	var out []Entry
	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 64*1024), 1024*1024)
	for sc.Scan() {
		line := sc.Text()
		f := strings.Fields(line)
		if len(f) < 4 {
			continue
		}
		out = append(out, Entry{
			Source:  unescape(f[0]),
			Target:  unescape(f[1]),
			FSType:  f[2],
			Options: strings.Split(f[3], ","),
			Line:    line,
		})
	}
	return out, sc.Err()
}

// ParseDarwin parses mount(8) output on macOS:
// "/dev/disk4s1 on /Volumes/Name (exfat, local, read-only, noowners)".
func ParseDarwin(r io.Reader) ([]Entry, error) {
	var out []Entry
	sc := bufio.NewScanner(r)
	for sc.Scan() {
		line := sc.Text()
		on := strings.Index(line, " on ")
		paren := strings.LastIndex(line, " (")
		if on < 0 || paren < on || !strings.HasSuffix(line, ")") {
			continue
		}
		opts := strings.Split(line[paren+2:len(line)-1], ",")
		for i := range opts {
			opts[i] = strings.TrimSpace(opts[i])
		}
		e := Entry{Source: line[:on], Target: line[on+4 : paren], Options: opts, Line: line}
		if len(opts) > 0 {
			e.FSType = opts[0]
		}
		out = append(out, e)
	}
	return out, sc.Err()
}

// under reports whether p equals dir or lies below it. Both are clean paths.
func under(p, dir string) bool {
	if dir == "/" {
		return strings.HasPrefix(p, "/")
	}
	return p == dir || strings.HasPrefix(p, dir+"/")
}

// Check finds the mount holding path in entries and returns it if it, and
// every mount nested below path, is read-only. path must already be absolute
// and clean (Resolve does that). The last entry for a target wins, as with
// stacked mounts.
func Check(entries []Entry, path string) (Entry, error) {
	path = filepath.Clean(path)
	best := -1
	for i, e := range entries {
		t := filepath.Clean(e.Target)
		if under(path, t) && (best < 0 || len(t) >= len(filepath.Clean(entries[best].Target))) {
			best = i
		}
	}
	if best < 0 {
		return Entry{}, fmt.Errorf("%w: no mount holds %s", ErrNotMounted, path)
	}
	m := entries[best]
	if filepath.Clean(m.Target) == "/" {
		return m, fmt.Errorf("%w: %s lives on the root file system, not on its own mount", ErrNotMounted, path)
	}
	if !m.ReadOnly() {
		return m, fmt.Errorf("%w: %s is mounted with options %q", ErrNotReadOnly, m.Target, strings.Join(m.Options, ","))
	}
	for _, e := range entries {
		t := filepath.Clean(e.Target)
		if t != filepath.Clean(m.Target) && under(t, path) && !e.ReadOnly() {
			return m, fmt.Errorf("%w: %s is nested below %s and mounted with options %q",
				ErrNotReadOnly, e.Target, path, strings.Join(e.Options, ","))
		}
	}
	return m, nil
}

// Resolve makes path absolute and resolves symlinks, so a link cannot point
// the scanner at a different, writable file system.
func Resolve(path string) (string, error) {
	abs, err := filepath.Abs(path)
	if err != nil {
		return "", err
	}
	r, err := filepath.EvalSymlinks(abs)
	if err != nil {
		return "", err
	}
	return filepath.Clean(r), nil
}

// Table reads the system mount table. tablePath overrides the source (for
// tests or unusual systems); "" means the platform default.
func Table(tablePath string) ([]Entry, error) {
	if tablePath != "" {
		f, err := os.Open(tablePath)
		if err != nil {
			return nil, err
		}
		defer f.Close()
		if runtime.GOOS == "darwin" || strings.HasSuffix(tablePath, ".darwin") {
			return ParseDarwin(f)
		}
		return ParseLinux(f)
	}
	if runtime.GOOS == "darwin" {
		out, err := exec.Command("/sbin/mount").Output()
		if err != nil {
			return nil, err
		}
		return ParseDarwin(strings.NewReader(string(out)))
	}
	f, err := os.Open("/proc/self/mounts")
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return ParseLinux(f)
}

// Require resolves drive, reads the mount table and returns the drive's
// read-only mount entry, or an error that must stop the caller.
func Require(drive, tablePath string) (Entry, error) {
	p, err := Resolve(drive)
	if err != nil {
		return Entry{}, fmt.Errorf("%w: %v", ErrNotMounted, err)
	}
	entries, err := Table(tablePath)
	if err != nil {
		return Entry{}, fmt.Errorf("reading mount table: %w", err)
	}
	return Check(entries, p)
}
