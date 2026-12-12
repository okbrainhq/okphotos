package sqlite

/*
#cgo LDFLAGS: -lsqlite3
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>

// SQLITE_TRANSIENT makes SQLite copy the bytes before the call returns, so Go memory is never
// retained by C. A NULL pointer would bind SQL NULL, so an empty Go string or slice is bound
// from a static empty buffer instead.
static int okp_bind_text(sqlite3_stmt *s, int i, const char *p, int n) {
	return sqlite3_bind_text(s, i, p ? p : "", n, SQLITE_TRANSIENT);
}
static int okp_bind_blob(sqlite3_stmt *s, int i, const void *p, int n) {
	if (!p || n == 0) return sqlite3_bind_zeroblob(s, i, 0);
	return sqlite3_bind_blob(s, i, p, n, SQLITE_TRANSIENT);
}
static int okp_prepare(sqlite3 *db, const char *sql, int n, unsigned int flags,
                       sqlite3_stmt **st, int *used) {
	const char *tail = 0;
	int rc = sqlite3_prepare_v3(db, sql, n, flags, st, &tail);
	*used = tail ? (int)(tail - sql) : n;
	return rc;
}
*/
import "C"

import (
	"container/list"
	"errors"
	"fmt"
	"runtime"
	"strings"
	"sync"
	"unsafe"
)

// Column types reported by Rows.Type.
const (
	TypeInteger = int(C.SQLITE_INTEGER)
	TypeFloat   = int(C.SQLITE_FLOAT)
	TypeText    = int(C.SQLITE_TEXT)
	TypeBlob    = int(C.SQLITE_BLOB)
	TypeNull    = int(C.SQLITE_NULL)
)

// Primary and extended result codes that callers test for.
const (
	CodeBusy       = int(C.SQLITE_BUSY)
	CodeLocked     = int(C.SQLITE_LOCKED)
	CodeInterrupt  = int(C.SQLITE_INTERRUPT)
	CodeConstraint = int(C.SQLITE_CONSTRAINT)
	CodeCorrupt    = int(C.SQLITE_CORRUPT)
	CodeNotADB     = int(C.SQLITE_NOTADB)

	CodeConstraintUnique     = int(C.SQLITE_CONSTRAINT_UNIQUE)
	CodeConstraintPrimaryKey = int(C.SQLITE_CONSTRAINT_PRIMARYKEY)
	CodeConstraintForeignKey = int(C.SQLITE_CONSTRAINT_FOREIGNKEY)
	CodeConstraintCheck      = int(C.SQLITE_CONSTRAINT_CHECK)
	CodeConstraintNotNull    = int(C.SQLITE_CONSTRAINT_NOTNULL)
)

// ErrNoRows is returned by Row.Scan when the query produced no row.
var ErrNoRows = errors.New("sqlite: no rows in result set")

// ErrClosed is returned when a closed connection or database is used.
var ErrClosed = errors.New("sqlite: database is closed")

// Error is a failed SQLite call.
type Error struct {
	Code     int    // primary result code (Code & 0xff)
	Extended int    // extended result code
	Msg      string // sqlite3_errmsg at the time of the failure
	Op       string // the C call that failed
	SQL      string // the statement, when there is one
}

func (e *Error) Error() string {
	s := fmt.Sprintf("sqlite: %s: %s (code %d)", e.Op, e.Msg, e.Extended)
	if e.SQL != "" {
		sql := e.SQL
		if len(sql) > 200 {
			sql = sql[:200] + "…"
		}
		s += " in " + strings.Join(strings.Fields(sql), " ")
	}
	return s
}

// IsConstraint reports whether err is a constraint violation. With an extended code (for
// example CodeConstraintUnique) it reports only that kind.
func IsConstraint(err error, extended ...int) bool {
	var e *Error
	if !errors.As(err, &e) || e.Code != CodeConstraint {
		return false
	}
	if len(extended) == 0 {
		return true
	}
	for _, x := range extended {
		if e.Extended == x {
			return true
		}
	}
	return false
}

// IsBusy reports whether err is SQLITE_BUSY or SQLITE_LOCKED.
func IsBusy(err error) bool {
	var e *Error
	return errors.As(err, &e) && (e.Code == CodeBusy || e.Code == CodeLocked)
}

// IsInterrupt reports whether err is SQLITE_INTERRUPT (a cancelled context).
func IsInterrupt(err error) bool {
	var e *Error
	return errors.As(err, &e) && e.Code == CodeInterrupt
}

// Version is the version string of the linked SQLite library.
func Version() string { return C.GoString(C.sqlite3_libversion()) }

// VersionNumber is the linked library's version as 3XXXYYY (3.45.1 is 3045001).
func VersionNumber() int { return int(C.sqlite3_libversion_number()) }

// MinVersionNumber is the oldest SQLite the catalog schema works with (generated columns).
const MinVersionNumber = 3031000

// OpenFlags select how OpenConn opens a file.
type OpenFlags int

const (
	// OpenReadWrite opens an existing file for reading and writing, creating it if missing.
	OpenReadWrite OpenFlags = iota
	// OpenReadOnly opens an existing file read-only.
	OpenReadOnly
	// OpenReadWriteExisting opens an existing file for reading and writing; a missing file is an
	// error.
	OpenReadWriteExisting
)

// Conn is one SQLite connection. It is not safe for concurrent use: a DB hands each Conn to one
// goroutine at a time. A Conn opened with OpenConn belongs to its caller.
type Conn struct {
	db     *C.sqlite3
	path   string
	cache  map[string]*list.Element // SQL text → element holding *Stmt
	lru    *list.List
	maxLRU int
	mu     sync.Mutex // guards db against Interrupt racing with Close
}

// OpenConn opens a single connection with the connection settings used everywhere in OKPhotos:
// foreign keys on, synchronous=FULL, the given busy timeout, extended result codes. It does not
// change the journal mode (DB.Open sets WAL).
func OpenConn(path string, flags OpenFlags, busyTimeoutMS int) (*Conn, error) {
	var f C.int
	switch flags {
	case OpenReadOnly:
		f = C.SQLITE_OPEN_READONLY
	case OpenReadWriteExisting:
		f = C.SQLITE_OPEN_READWRITE
	default:
		f = C.SQLITE_OPEN_READWRITE | C.SQLITE_OPEN_CREATE
	}
	// NOMUTEX: each Conn is used by one goroutine at a time (multi-thread mode). PRIVATECACHE:
	// never shared-cache.
	f |= C.SQLITE_OPEN_NOMUTEX | C.SQLITE_OPEN_PRIVATECACHE | C.SQLITE_OPEN_URI
	name := path
	if strings.HasPrefix(name, "file:") {
		// keep URI as given
	} else {
		name = "file:" + uriEscape(path)
	}
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	var db *C.sqlite3
	rc := C.sqlite3_open_v2(cname, &db, f, nil)
	if rc != C.SQLITE_OK {
		err := &Error{Code: int(rc) & 0xff, Extended: int(rc), Op: "open " + path}
		if db != nil {
			err.Msg = C.GoString(C.sqlite3_errmsg(db))
			C.sqlite3_close_v2(db)
		} else {
			err.Msg = C.GoString(C.sqlite3_errstr(rc))
		}
		return nil, err
	}
	// Apple's SQLite can retain -wal/-shm after the last close. Let SQLite
	// checkpoint and remove its own sidecars, including for backup targets.
	// Never unlink them ourselves: other connections may still be using them.
	if runtime.GOOS == "darwin" && flags != OpenReadOnly {
		var persist C.int
		C.sqlite3_file_control(db, nil, C.SQLITE_FCNTL_PERSIST_WAL, unsafe.Pointer(&persist))
	}
	C.sqlite3_extended_result_codes(db, 1)
	if busyTimeoutMS > 0 {
		C.sqlite3_busy_timeout(db, C.int(busyTimeoutMS))
	}
	c := &Conn{db: db, path: path, cache: map[string]*list.Element{}, lru: list.New(), maxLRU: 256}
	pragmas := "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA temp_store=MEMORY;"
	if flags == OpenReadOnly {
		pragmas = "PRAGMA foreign_keys=ON; PRAGMA temp_store=MEMORY;"
	}
	if err := c.Exec(pragmas); err != nil {
		c.Close()
		return nil, err
	}
	return c, nil
}

// uriEscape escapes the characters that have a meaning in a SQLite file: URI.
func uriEscape(p string) string {
	var b strings.Builder
	for i := 0; i < len(p); i++ {
		ch := p[i]
		switch ch {
		case '%', '?', '#':
			fmt.Fprintf(&b, "%%%02X", ch)
		default:
			b.WriteByte(ch)
		}
	}
	return b.String()
}

// Path is the file the connection was opened on.
func (c *Conn) Path() string { return c.path }

// Close finalizes the cached statements and closes the connection. Statements prepared with
// Prepare must be closed first.
func (c *Conn) Close() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.db == nil {
		return nil
	}
	for e := c.lru.Front(); e != nil; e = e.Next() {
		C.sqlite3_finalize(e.Value.(*Stmt).s)
	}
	c.cache, c.lru = nil, nil
	rc := C.sqlite3_close_v2(c.db)
	c.db = nil
	if rc != C.SQLITE_OK {
		return &Error{Code: int(rc) & 0xff, Extended: int(rc), Op: "close", Msg: C.GoString(C.sqlite3_errstr(rc))}
	}
	return nil
}

// Interrupt makes the statement running on the connection, if any, fail with SQLITE_INTERRUPT.
// It is the one method that may be called from another goroutine.
func (c *Conn) Interrupt() {
	c.mu.Lock()
	if c.db != nil {
		C.sqlite3_interrupt(c.db)
	}
	c.mu.Unlock()
}

func (c *Conn) err(op string, rc C.int, sql string) error {
	return &Error{Code: int(rc) & 0xff, Extended: int(rc), Op: op, Msg: C.GoString(C.sqlite3_errmsg(c.db)), SQL: sql}
}

// Changes is the number of rows changed by the most recent INSERT, UPDATE or DELETE.
func (c *Conn) Changes() int64 { return int64(C.sqlite3_changes(c.db)) }

// LastInsertRowID is the rowid of the most recent successful INSERT.
func (c *Conn) LastInsertRowID() int64 { return int64(C.sqlite3_last_insert_rowid(c.db)) }

// InTx reports whether the connection is inside an explicit transaction.
func (c *Conn) InTx() bool { return C.sqlite3_get_autocommit(c.db) == 0 }

// Stmt is a prepared statement.
type Stmt struct {
	c      *Conn
	s      *C.sqlite3_stmt
	sql    string
	ncol   int
	cached bool
	busy   bool
}

func (c *Conn) prepare(sql string, persistent bool) (*Stmt, error) {
	if c.db == nil {
		return nil, ErrClosed
	}
	var flags C.uint
	if persistent {
		flags = C.SQLITE_PREPARE_PERSISTENT
	}
	var s *C.sqlite3_stmt
	var used C.int
	p := (*C.char)(unsafe.Pointer(unsafe.StringData(sql)))
	rc := C.okp_prepare(c.db, p, C.int(len(sql)), flags, &s, &used)
	if rc != C.SQLITE_OK {
		return nil, c.err("prepare", rc, sql)
	}
	if s == nil {
		return nil, &Error{Code: 1, Extended: 1, Op: "prepare", Msg: "empty statement", SQL: sql}
	}
	if rest := strings.TrimSpace(sql[int(used):]); rest != "" && strings.Trim(rest, "; \t\r\n") != "" {
		C.sqlite3_finalize(s)
		return nil, &Error{Code: 1, Extended: 1, Op: "prepare", Msg: "more than one statement (use Exec without arguments for scripts)", SQL: sql}
	}
	return &Stmt{c: c, s: s, sql: sql, ncol: int(C.sqlite3_column_count(s))}, nil
}

// Prepare compiles one statement. The caller must Close it.
func (c *Conn) Prepare(sql string) (*Stmt, error) { return c.prepare(sql, false) }

// cached returns a prepared statement for sql from the per-connection LRU cache. A statement that
// is in use (an open Rows) is not handed out twice; a fresh uncached one is prepared instead.
func (c *Conn) cached(sql string) (*Stmt, error) {
	if c.db == nil {
		return nil, ErrClosed
	}
	if e, ok := c.cache[sql]; ok {
		st := e.Value.(*Stmt)
		if !st.busy {
			c.lru.MoveToFront(e)
			return st, nil
		}
		return c.prepare(sql, false)
	}
	st, err := c.prepare(sql, true)
	if err != nil {
		return nil, err
	}
	st.cached = true
	c.cache[sql] = c.lru.PushFront(st)
	for c.lru.Len() > c.maxLRU {
		back := c.lru.Back()
		old := back.Value.(*Stmt)
		if old.busy {
			break
		}
		c.lru.Remove(back)
		delete(c.cache, old.sql)
		C.sqlite3_finalize(old.s)
	}
	return st, nil
}

// Close finalizes a statement made by Prepare. Cached statements are only reset.
func (s *Stmt) Close() error {
	if s.s == nil {
		return nil
	}
	if s.cached {
		s.release()
		return nil
	}
	C.sqlite3_finalize(s.s)
	s.s = nil
	return nil
}

func (s *Stmt) release() {
	C.sqlite3_reset(s.s)
	C.sqlite3_clear_bindings(s.s)
	s.busy = false
	if !s.cached {
		C.sqlite3_finalize(s.s)
		s.s = nil
	}
}

// SQL is the statement text.
func (s *Stmt) SQL() string { return s.sql }

// Bind binds args to the parameters ?1…?N. Supported: nil, bool, int, int8–int64, uint8–uint32,
// uint64 (must fit int64), float32, float64, string, []byte, and pointers to those (nil pointer
// binds NULL).
func (s *Stmt) Bind(args ...any) error {
	if n := int(C.sqlite3_bind_parameter_count(s.s)); n != len(args) {
		return &Error{Code: 25, Extended: 25, Op: "bind", Msg: fmt.Sprintf("statement has %d parameters, got %d arguments", n, len(args)), SQL: s.sql}
	}
	for i, a := range args {
		if err := s.bind(C.int(i+1), a); err != nil {
			return err
		}
	}
	return nil
}

func (s *Stmt) bind(idx C.int, a any) error {
	var rc C.int
	switch v := a.(type) {
	case nil:
		rc = C.sqlite3_bind_null(s.s, idx)
	case int64:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case int:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case int32:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case int16:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case int8:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case uint8:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case uint16:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case uint32:
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case uint64:
		if v > 1<<63-1 {
			return &Error{Code: 25, Extended: 25, Op: "bind", Msg: fmt.Sprintf("argument %d: uint64 %d overflows int64", idx, v), SQL: s.sql}
		}
		rc = C.sqlite3_bind_int64(s.s, idx, C.sqlite3_int64(v))
	case bool:
		var b C.sqlite3_int64
		if v {
			b = 1
		}
		rc = C.sqlite3_bind_int64(s.s, idx, b)
	case float64:
		rc = C.sqlite3_bind_double(s.s, idx, C.double(v))
	case float32:
		rc = C.sqlite3_bind_double(s.s, idx, C.double(v))
	case string:
		rc = C.okp_bind_text(s.s, idx, (*C.char)(unsafe.Pointer(unsafe.StringData(v))), C.int(len(v)))
	case []byte:
		var p unsafe.Pointer
		if len(v) > 0 {
			// The slice may point into memory that also holds Go pointers (a [32]byte field of
			// a struct with strings), which cgo forbids passing; a fresh copy never does.
			b := append([]byte(nil), v...)
			p = unsafe.Pointer(&b[0])
		}
		rc = C.okp_bind_blob(s.s, idx, p, C.int(len(v)))
	case *string:
		if v == nil {
			return s.bind(idx, nil)
		}
		return s.bind(idx, *v)
	case *int64:
		if v == nil {
			return s.bind(idx, nil)
		}
		return s.bind(idx, *v)
	case *int:
		if v == nil {
			return s.bind(idx, nil)
		}
		return s.bind(idx, *v)
	case *float64:
		if v == nil {
			return s.bind(idx, nil)
		}
		return s.bind(idx, *v)
	case *bool:
		if v == nil {
			return s.bind(idx, nil)
		}
		return s.bind(idx, *v)
	default:
		return &Error{Code: 25, Extended: 25, Op: "bind", Msg: fmt.Sprintf("argument %d: unsupported type %T", idx, a), SQL: s.sql}
	}
	if rc != C.SQLITE_OK {
		return s.c.err("bind", rc, s.sql)
	}
	return nil
}

// step runs the statement one step. It returns true when a row is available.
func (s *Stmt) step() (bool, error) {
	rc := C.sqlite3_step(s.s)
	switch rc {
	case C.SQLITE_ROW:
		return true, nil
	case C.SQLITE_DONE:
		return false, nil
	default:
		return false, s.c.err("step", rc, s.sql)
	}
}

// Exec runs sql. Without arguments it may be a script of several statements (sqlite3_exec);
// with arguments it must be exactly one statement, which is cached.
func (c *Conn) Exec(sql string, args ...any) error {
	if c.db == nil {
		return ErrClosed
	}
	if len(args) == 0 && strings.Count(sql, ";") > 0 && !singleStatement(sql) {
		csql := C.CString(sql)
		defer C.free(unsafe.Pointer(csql))
		var msg *C.char
		rc := C.sqlite3_exec(c.db, csql, nil, nil, &msg)
		if rc != C.SQLITE_OK {
			e := &Error{Code: int(rc) & 0xff, Extended: int(C.sqlite3_extended_errcode(c.db)), Op: "exec", SQL: sql}
			if msg != nil {
				e.Msg = C.GoString(msg)
				C.sqlite3_free(unsafe.Pointer(msg))
			}
			return e
		}
		return nil
	}
	st, err := c.cached(sql)
	if err != nil {
		return err
	}
	st.busy = true
	defer st.release()
	if err := st.Bind(args...); err != nil {
		return err
	}
	for {
		row, err := st.step()
		if err != nil {
			return err
		}
		if !row {
			return nil
		}
	}
}

// singleStatement reports whether sql holds one statement followed only by semicolons and
// space. It is a cheap check: a ';' inside a string literal makes it return false, and Exec then
// takes the script path, which is still correct.
func singleStatement(sql string) bool {
	i := strings.IndexByte(sql, ';')
	return i < 0 || strings.Trim(sql[i:], "; \t\r\n") == ""
}

// ExecChanges runs one statement and returns the number of rows it changed.
func (c *Conn) ExecChanges(sql string, args ...any) (int64, error) {
	if err := c.Exec(sql, args...); err != nil {
		return 0, err
	}
	return c.Changes(), nil
}

// Rows iterates over a query result. Always Close it (Next returning false closes it too).
type Rows struct {
	st     *Stmt
	err    error
	closed bool
}

// Query runs a single-statement query. Errors are reported by Rows.Err (and Rows.Next returning
// false), so the usual loop is:
//
//	rows := c.Query(sql, args...)
//	defer rows.Close()
//	for rows.Next() { … rows.Scan(…) … }
//	if err := rows.Err(); err != nil { … }
func (c *Conn) Query(sql string, args ...any) *Rows {
	st, err := c.cached(sql)
	if err != nil {
		return &Rows{err: err, closed: true}
	}
	st.busy = true
	if err := st.Bind(args...); err != nil {
		st.release()
		return &Rows{err: err, closed: true}
	}
	return &Rows{st: st}
}

// Next advances to the next row.
func (r *Rows) Next() bool {
	if r.closed {
		return false
	}
	ok, err := r.st.step()
	if err != nil {
		r.err = err
	}
	if !ok {
		r.Close()
	}
	return ok
}

// Err is the first error met by Query or Next.
func (r *Rows) Err() error { return r.err }

// Close releases the statement. It is safe to call more than once.
func (r *Rows) Close() error {
	if !r.closed {
		r.closed = true
		r.st.release()
	}
	return r.err
}

// Columns is the number of result columns.
func (r *Rows) Columns() int {
	if r.st == nil {
		return 0
	}
	return r.st.ncol
}

// ColumnName is the name of result column i.
func (r *Rows) ColumnName(i int) string {
	return C.GoString(C.sqlite3_column_name(r.st.s, C.int(i)))
}

// Type is the storage class of column i in the current row (TypeInteger, …, TypeNull).
func (r *Rows) Type(i int) int { return int(C.sqlite3_column_type(r.st.s, C.int(i))) }

// IsNull reports whether column i of the current row is NULL.
func (r *Rows) IsNull(i int) bool { return r.Type(i) == TypeNull }

// Int64 is column i as an integer (NULL is 0).
func (r *Rows) Int64(i int) int64 { return int64(C.sqlite3_column_int64(r.st.s, C.int(i))) }

// Int is column i as an int (NULL is 0).
func (r *Rows) Int(i int) int { return int(C.sqlite3_column_int64(r.st.s, C.int(i))) }

// Float is column i as a float64 (NULL is 0).
func (r *Rows) Float(i int) float64 { return float64(C.sqlite3_column_double(r.st.s, C.int(i))) }

// Text is column i as a string (NULL is "").
func (r *Rows) Text(i int) string {
	p := C.sqlite3_column_text(r.st.s, C.int(i))
	n := C.sqlite3_column_bytes(r.st.s, C.int(i))
	if p == nil || n == 0 {
		return ""
	}
	return C.GoStringN((*C.char)(unsafe.Pointer(p)), n)
}

// Blob is column i as a new byte slice (NULL is nil, an empty blob is an empty slice).
func (r *Rows) Blob(i int) []byte {
	p := C.sqlite3_column_blob(r.st.s, C.int(i))
	n := C.sqlite3_column_bytes(r.st.s, C.int(i))
	if p == nil {
		if r.Type(i) == TypeNull {
			return nil
		}
		return []byte{}
	}
	return C.GoBytes(p, n)
}

// Value is column i as nil, int64, float64, string or []byte.
func (r *Rows) Value(i int) any {
	switch r.Type(i) {
	case TypeInteger:
		return r.Int64(i)
	case TypeFloat:
		return r.Float(i)
	case TypeText:
		return r.Text(i)
	case TypeBlob:
		return r.Blob(i)
	default:
		return nil
	}
}

// Scan copies the columns of the current row into dst. Supported destinations: *int, *int64,
// *float64, *bool, *string, *[]byte, *any, and **int64, **string, **float64 (nil for NULL).
// A NULL scanned into a non-pointer destination gives its zero value.
func (r *Rows) Scan(dst ...any) error {
	if r.st == nil || r.closed {
		return errors.New("sqlite: Scan without a current row")
	}
	if len(dst) > r.st.ncol {
		return fmt.Errorf("sqlite: Scan of %d values from %d columns", len(dst), r.st.ncol)
	}
	for i, d := range dst {
		switch p := d.(type) {
		case *int64:
			*p = r.Int64(i)
		case *int:
			*p = r.Int(i)
		case *float64:
			*p = r.Float(i)
		case *bool:
			*p = r.Int64(i) != 0
		case *string:
			*p = r.Text(i)
		case *[]byte:
			*p = r.Blob(i)
		case *any:
			*p = r.Value(i)
		case **int64:
			if r.IsNull(i) {
				*p = nil
			} else {
				v := r.Int64(i)
				*p = &v
			}
		case **string:
			if r.IsNull(i) {
				*p = nil
			} else {
				v := r.Text(i)
				*p = &v
			}
		case **float64:
			if r.IsNull(i) {
				*p = nil
			} else {
				v := r.Float(i)
				*p = &v
			}
		case nil:
			// skip the column
		default:
			return fmt.Errorf("sqlite: Scan: unsupported destination %T for column %d", d, i)
		}
	}
	return nil
}

// Row is the result of QueryRow.
type Row struct{ rows *Rows }

// QueryRow runs a query and keeps its first row for Scan.
func (c *Conn) QueryRow(sql string, args ...any) *Row { return &Row{rows: c.Query(sql, args...)} }

// Scan copies the first row into dst and closes the query. It returns ErrNoRows when there is
// none.
func (r *Row) Scan(dst ...any) error {
	defer r.rows.Close()
	if !r.rows.Next() {
		if err := r.rows.Err(); err != nil {
			return err
		}
		return ErrNoRows
	}
	if err := r.rows.Scan(dst...); err != nil {
		return err
	}
	return r.rows.Close()
}

// QueryInt64 returns the single integer result of a query (ErrNoRows when there is no row).
func (c *Conn) QueryInt64(sql string, args ...any) (int64, error) {
	var v int64
	err := c.QueryRow(sql, args...).Scan(&v)
	return v, err
}

// QueryText returns the single text result of a query (ErrNoRows when there is no row).
func (c *Conn) QueryText(sql string, args ...any) (string, error) {
	var v string
	err := c.QueryRow(sql, args...).Scan(&v)
	return v, err
}

// IntegrityCheck runs PRAGMA integrity_check and returns nil when it reports "ok"; otherwise an
// error listing the first problems it found.
func (c *Conn) IntegrityCheck() error {
	rows := c.Query("PRAGMA integrity_check(20)")
	defer rows.Close()
	var msgs []string
	for rows.Next() {
		msgs = append(msgs, rows.Text(0))
	}
	if err := rows.Err(); err != nil {
		return err
	}
	if len(msgs) == 1 && msgs[0] == "ok" {
		return nil
	}
	if len(msgs) == 0 {
		msgs = []string{"no result"}
	}
	return &IntegrityError{Problems: msgs}
}

// IntegrityError lists what PRAGMA integrity_check reported.
type IntegrityError struct{ Problems []string }

func (e *IntegrityError) Error() string {
	return "sqlite: integrity check failed: " + strings.Join(e.Problems, "; ")
}

// backupTo copies the whole main database of c into dst with the online backup API, in steps
// of pages pages; between steps it calls check, which can stop the copy by returning an error.
func (c *Conn) backupTo(dst *Conn, pages int, check func() error) error {
	main := C.CString("main")
	defer C.free(unsafe.Pointer(main))
	b := C.sqlite3_backup_init(dst.db, main, c.db, main)
	if b == nil {
		return dst.err("backup_init", C.sqlite3_errcode(dst.db), "")
	}
	var stepErr error
	for {
		rc := C.sqlite3_backup_step(b, C.int(pages))
		if rc == C.SQLITE_DONE {
			break
		}
		if rc != C.SQLITE_OK && rc != C.SQLITE_BUSY && rc != C.SQLITE_LOCKED {
			stepErr = &Error{Code: int(rc) & 0xff, Extended: int(rc), Op: "backup_step", Msg: C.GoString(C.sqlite3_errstr(rc))}
			break
		}
		if check != nil {
			if err := check(); err != nil {
				stepErr = err
				break
			}
		}
	}
	rc := C.sqlite3_backup_finish(b)
	if stepErr != nil {
		return stepErr
	}
	if rc != C.SQLITE_OK {
		return dst.err("backup_finish", rc, "")
	}
	return nil
}
