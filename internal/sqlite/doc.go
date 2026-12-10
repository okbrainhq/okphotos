// Package sqlite is the thin cgo binding to the system SQLite library, the only non-libc
// runtime dependency of the daemon (PLAN.md 2.1, 4). Owned by WP-B1.
//
// It carries its own "#cgo LDFLAGS: -lsqlite3", so the Makefile needs no change. The catalog
// needs SQLite 3.31 or newer (generated columns; MinVersionNumber), the test fixtures 3.33
// (UPDATE … FROM). Current Linux distributions and macOS 11+ ship newer ones.
//
// # Connections
//
// DB is the database the daemon uses: WAL, synchronous=FULL, foreign keys on, a busy timeout,
// mmap for reads (the catalog is on the local SSD, never on a storage root). It owns one write
// connection and a pool of read connections:
//
//   - Write(ctx, fn) runs fn inside BEGIN IMMEDIATE … COMMIT on the single writer; an error or a
//     panic rolls back. Writes are serialised; do not call Write or Read from inside fn.
//   - Read(ctx, fn) runs fn on a pooled reader inside one read transaction (one snapshot).
//     Readers are opened with PRAGMA query_only, so a write there fails.
//   - ReadConcurrent(ctx, setup, fns...) runs several functions at once on separate readers that
//     see one and the same snapshot (they open while a lock holds off COMMIT), falling back to
//     running them one after another on one reader.
//   - A cancelled ctx interrupts the running statement (sqlite3_interrupt).
//   - Backup(ctx, path) writes a consistent single-file copy with the online backup API while
//     the daemon keeps working (WP-B6); IntegrityCheck and IntegrityCheckFile run
//     PRAGMA integrity_check (restore checks a snapshot before installing it).
//   - Generation() counts committed writes, for small result caches.
//
// Conn is one connection: Exec (a script without arguments, or one statement with bound
// arguments), Query/QueryRow with Rows.Next/Scan and typed column getters, QueryInt64,
// QueryText, Changes, LastInsertRowID. Statements are prepared once and cached per connection.
// Values are always bound (nil, bool, integers, floats, string, []byte and pointers to them);
// SQL text is never built from values. Error carries the SQLite result codes; IsConstraint,
// IsBusy and IsInterrupt classify it.
package sqlite
