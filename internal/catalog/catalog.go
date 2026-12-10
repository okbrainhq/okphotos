package catalog

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"

	"okphotos/internal/sqlite"
)

// Catalog is an open catalog database. It is safe for concurrent use: reads run on a pool of
// read connections (each call sees one snapshot), writes are serialised on one connection.
type Catalog struct {
	db     *sqlite.DB
	now    func() time.Time
	totals totalCache
}

// Options for Open.
type Options struct {
	// SQLite tunes the connection pool; nil gives the defaults.
	SQLite *sqlite.Options
	// Now replaces the clock (tests). Default time.Now.
	Now func() time.Time
}

// Open opens the catalog at path (creating the file and its directory if needed), applies the
// pending migrations and refreshes the query planner statistics when SQLite thinks they are
// stale.
func Open(path string, opt *Options) (*Catalog, error) {
	var o Options
	if opt != nil {
		o = *opt
	}
	if v := sqlite.VersionNumber(); v < sqlite.MinVersionNumber {
		return nil, fmt.Errorf("catalog: SQLite %s is too old (need %d or newer)", sqlite.Version(), sqlite.MinVersionNumber)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return nil, err
	}
	db, err := sqlite.Open(path, o.SQLite)
	if err != nil {
		return nil, err
	}
	c := &Catalog{db: db, now: o.Now}
	if c.now == nil {
		c.now = time.Now
	}
	ctx := context.Background()
	if err := Migrate(ctx, db); err != nil {
		db.Close()
		return nil, err
	}
	if err := c.Optimize(ctx); err != nil {
		db.Close()
		return nil, err
	}
	return c, nil
}

// DB is the underlying database, for packages that add their own queries (B4 planner, B6
// backup, B7 reconcile). Writes must use DB().Write; marks must still go through SetMarks.
func (c *Catalog) DB() *sqlite.DB { return c.db }

// Close refreshes stale planner statistics (best effort) and closes the database.
func (c *Catalog) Close() error {
	_ = c.Optimize(context.Background())
	return c.db.Close()
}

// Optimize runs PRAGMA optimize, which re-analyses tables whose statistics are missing or stale.
// Call it after a large import; Open calls it too.
func (c *Catalog) Optimize(ctx context.Context) error {
	return c.db.Write(ctx, func(conn *sqlite.Conn) error {
		return conn.Exec("PRAGMA analysis_limit=1000; PRAGMA optimize=0x10002;")
	})
}

// Analyze runs a full ANALYZE (the fixture generator uses it; Optimize is enough in normal use).
func (c *Catalog) Analyze(ctx context.Context) error {
	return c.db.Write(ctx, func(conn *sqlite.Conn) error {
		return conn.Exec("PRAGMA analysis_limit=1000; ANALYZE;")
	})
}

// Now is the catalog's clock.
func (c *Catalog) Now() time.Time { return c.now() }

// Tx is a write transaction on the catalog. Methods on Tx run inside it; the transaction
// commits when the function given to Update returns nil.
type Tx struct {
	c    *Catalog
	conn *sqlite.Conn
	now  time.Time
}

// Conn is the write connection, for statements the catalog API does not cover.
func (tx *Tx) Conn() *sqlite.Conn { return tx.conn }

// Now is the time the transaction started; every timestamp written in it uses this value.
func (tx *Tx) Now() time.Time { return tx.now }

// Update runs fn in one write transaction.
func (c *Catalog) Update(ctx context.Context, fn func(tx *Tx) error) error {
	return c.db.Write(ctx, func(conn *sqlite.Conn) error {
		return fn(&Tx{c: c, conn: conn, now: c.now()})
	})
}

// View runs fn on a read connection inside one read transaction (one snapshot).
func (c *Catalog) View(ctx context.Context, fn func(conn *sqlite.Conn) error) error {
	return c.db.Read(ctx, fn)
}

// ---- errors ------------------------------------------------------------------------------

// Sentinel errors. Use errors.Is; the concrete types below carry the details the API needs.
var (
	ErrNotFound = errors.New("catalog: not found")
	ErrConflict = errors.New("catalog: conflict")
	ErrInvalid  = errors.New("catalog: invalid argument")
)

// NotFoundError: an id that does not exist. What is "asset", "folder", "keyword",
// "collection", "filter", "preset". The API turns it into 404 <what>_not_found (with ids for
// assets).
type NotFoundError struct {
	What string
	IDs  []int64
}

func (e *NotFoundError) Error() string {
	if len(e.IDs) == 1 {
		return fmt.Sprintf("catalog: %s %d not found", e.What, e.IDs[0])
	}
	return fmt.Sprintf("catalog: %s not found: %v", e.What, e.IDs)
}
func (e *NotFoundError) Is(target error) bool { return target == ErrNotFound }

// ConflictError: a uniqueness rule or a state rule refused the write. Code is the API error
// code: "folder_exists", "folder_not_empty", "conflict", "edit_conflict". IDs lists the
// assets involved when there are any.
type ConflictError struct {
	Code    string
	Message string
	IDs     []int64
}

func (e *ConflictError) Error() string { return "catalog: " + e.Code + ": " + e.Message }
func (e *ConflictError) Is(target error) bool {
	return target == ErrConflict
}

// ParamError: an argument broke a rule of the API (400 bad_request). Param is the API field
// name ("name", "ids", "parent_id", "after", …).
type ParamError struct {
	Param   string
	Message string
}

func (e *ParamError) Error() string        { return "catalog: " + e.Param + ": " + e.Message }
func (e *ParamError) Is(target error) bool { return target == ErrInvalid }

func paramErr(param, format string, args ...any) error {
	return &ParamError{Param: param, Message: fmt.Sprintf(format, args...)}
}

// ---- helpers -----------------------------------------------------------------------------

// TimeLayout is the stored timestamp format: RFC 3339 UTC, second precision, fixed width.
const TimeLayout = "2006-01-02T15:04:05Z"

// CapturedLayout is the stored format of captured_at (camera wall clock, no zone).
const CapturedLayout = "2006-01-02T15:04:05"

// FormatTime formats t for a timestamp column.
func FormatTime(t time.Time) string { return t.UTC().Format(TimeLayout) }

// ParseTime parses a timestamp column.
func ParseTime(s string) (time.Time, error) { return time.Parse(TimeLayout, s) }

// Fold returns the Unicode simple case folding key of s: two strings are equal under simple
// case folding exactly when their keys are equal (STORAGE.md 5.1, 16 item 5: no
// normalisation). It maps every rune to the smallest rune of its folding orbit.
func Fold(s string) string {
	ascii := true
	for i := 0; i < len(s); i++ {
		if s[i] >= utf8.RuneSelf {
			ascii = false
			break
		}
	}
	if ascii {
		return strings.ToLower(s)
	}
	var b strings.Builder
	b.Grow(len(s))
	for _, r := range s {
		b.WriteRune(foldRune(r))
	}
	return b.String()
}

// foldRune picks a fixed representative of r's simple folding orbit: the smallest rune of the
// orbit, except that an orbit whose smallest rune is an ASCII capital is represented by the
// lower-case letter (so ASCII keys stay readable and match Fold's fast path; 'K', 'k' and the
// Kelvin sign all give 'k').
func foldRune(r rune) rune {
	min := r
	for f := unicode.SimpleFold(r); f != r; f = unicode.SimpleFold(f) {
		if f < min {
			min = f
		}
	}
	if min >= 'A' && min <= 'Z' {
		return min + ('a' - 'A')
	}
	return min
}

func uniqueInt64(ids []int64) []int64 {
	out := append([]int64(nil), ids...)
	sort.Slice(out, func(i, j int) bool { return out[i] < out[j] })
	n := 0
	for i, v := range out {
		if i == 0 || v != out[n-1] {
			out[n] = v
			n++
		}
	}
	return out[:n]
}

// checkName validates a folder or file name (API.md 4.2 name rules).
func checkName(param, name string) error {
	switch {
	case name == "" || len(name) > 255:
		return paramErr(param, "must be 1 to 255 bytes")
	case !utf8.ValidString(name):
		return paramErr(param, "must be valid UTF-8")
	case strings.ContainsRune(name, '/'):
		return paramErr(param, "must not contain '/'")
	case name == "." || name == "..":
		return paramErr(param, "must not be '.' or '..'")
	case strings.HasPrefix(name, "."):
		return paramErr(param, "must not start with '.'")
	case strings.HasPrefix(name, " ") || strings.HasSuffix(name, " "):
		return paramErr(param, "must not start or end with a space")
	}
	for _, r := range name {
		if r < 0x20 || r == 0x7f || (r >= 0x80 && r < 0xa0) {
			return paramErr(param, "must not contain control characters")
		}
	}
	return nil
}

// checkLabelName validates the name of a keyword, collection, saved filter or preset: 1 to 100
// characters after trimming spaces.
func checkLabelName(param, name string) (string, error) {
	name = strings.TrimSpace(name)
	if name == "" || utf8.RuneCountInString(name) > 100 || !utf8.ValidString(name) {
		return "", paramErr(param, "must be 1 to 100 characters")
	}
	for _, r := range name {
		if r < 0x20 || r == 0x7f {
			return "", paramErr(param, "must not contain control characters")
		}
	}
	return name, nil
}

// placeholders returns "?,?,…" with n marks.
func placeholders(n int) string {
	if n <= 0 {
		return ""
	}
	return strings.Repeat("?,", n-1) + "?"
}

func int64Args(ids []int64) []any {
	out := make([]any, len(ids))
	for i, v := range ids {
		out[i] = v
	}
	return out
}

// chunked calls fn with slices of at most n ids (bound-parameter limits).
func chunked(ids []int64, n int, fn func([]int64) error) error {
	for len(ids) > 0 {
		k := n
		if k > len(ids) {
			k = len(ids)
		}
		if err := fn(ids[:k]); err != nil {
			return err
		}
		ids = ids[k:]
	}
	return nil
}
