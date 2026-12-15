package sqlite

import (
	"context"
	"errors"
	"fmt"
	"os"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
)

// Options tune DB. The zero value gives the defaults.
type Options struct {
	// MaxReaders is the number of read connections kept open (default: GOMAXPROCS, at least 4,
	// at most 16).
	MaxReaders int
	// BusyTimeout bounds how long a statement waits for a lock held by another process
	// (default 5 s). Inside one process the single writer never waits on itself.
	BusyTimeout time.Duration
	// MmapSize is PRAGMA mmap_size for every connection (default 1 GiB; negative disables).
	// The catalog lives on the local SSD (STORAGE.md 4), never on a storage root.
	MmapSize int64
	// CacheKiB is PRAGMA cache_size for every connection, in KiB (default 32 MiB).
	CacheKiB int
}

// DB is a SQLite database in WAL mode with one write connection and a pool of read connections.
//
// Discipline: all writes go through Write, which serialises them on the single write
// connection inside BEGIN IMMEDIATE … COMMIT. Readers run through Read, each inside its own
// read transaction, so a reader sees one consistent snapshot and never blocks or is blocked by
// the writer (WAL). Read connections are opened with PRAGMA query_only, so a write attempted
// through Read fails instead of bypassing the writer.
type DB struct {
	path    string
	opt     Options
	writer  *Conn
	wsem    chan struct{} // capacity 1: the write lock
	readers chan *Conn    // idle read connections
	rsem    chan struct{} // capacity MaxReaders: open read connections
	mu      sync.Mutex
	closed  bool
	all     []*Conn
	active  sync.WaitGroup // running Read and Write calls
	// seq counts COMMITs: odd while a COMMIT runs, even otherwise (Generation).
	seq atomic.Uint64
	// commit is held for writing around every COMMIT and for reading by ReadConcurrent while
	// it opens its read transactions, so no COMMIT can become visible between them.
	commit sync.RWMutex
}

// Generation counts the Write transactions committed through this DB (one process owns the
// catalog, so these are all its writes). The snapshot of a Read started after reading the
// generation includes every commit counted by it, so the value can key small caches of query
// results.
func (db *DB) Generation() uint64 { return db.seq.Load() / 2 }

// Open opens (creating if needed) the database at path: WAL, synchronous=FULL, foreign keys on,
// busy timeout. The file's directory must exist.
func Open(path string, opt *Options) (*DB, error) {
	var o Options
	if opt != nil {
		o = *opt
	}
	if o.MaxReaders <= 0 {
		o.MaxReaders = runtime.GOMAXPROCS(0)
		if o.MaxReaders < 4 {
			o.MaxReaders = 4
		}
		if o.MaxReaders > 16 {
			o.MaxReaders = 16
		}
	}
	if o.BusyTimeout <= 0 {
		o.BusyTimeout = 5 * time.Second
	}
	if o.MmapSize == 0 {
		o.MmapSize = 1 << 30
	}
	if o.MmapSize < 0 {
		o.MmapSize = 0
	}
	if o.CacheKiB <= 0 {
		o.CacheKiB = 32 << 10
	}
	w, err := OpenConn(path, OpenReadWrite, int(o.BusyTimeout/time.Millisecond))
	if err != nil {
		return nil, err
	}
	mode, err := w.QueryText("PRAGMA journal_mode=WAL")
	if err == nil && mode != "wal" {
		err = fmt.Errorf("sqlite: %s: cannot switch to WAL (journal_mode is %q)", path, mode)
	}
	if err == nil {
		err = w.Exec(fmt.Sprintf("PRAGMA mmap_size=%d; PRAGMA cache_size=-%d;", o.MmapSize, o.CacheKiB))
	}
	if err != nil {
		w.Close()
		return nil, err
	}
	db := &DB{
		path:    path,
		opt:     o,
		writer:  w,
		wsem:    make(chan struct{}, 1),
		readers: make(chan *Conn, o.MaxReaders),
		rsem:    make(chan struct{}, o.MaxReaders),
		all:     []*Conn{w},
	}
	return db, nil
}

// Path is the database file.
func (db *DB) Path() string { return db.path }

func (db *DB) openReader() (*Conn, error) {
	c, err := OpenConn(db.path, OpenReadWriteExisting, int(db.opt.BusyTimeout/time.Millisecond))
	if err != nil {
		return nil, err
	}
	if err := c.Exec(fmt.Sprintf("PRAGMA query_only=ON; PRAGMA mmap_size=%d; PRAGMA cache_size=-%d;", db.opt.MmapSize, db.opt.CacheKiB)); err != nil {
		c.Close()
		return nil, err
	}
	db.mu.Lock()
	defer db.mu.Unlock()
	if db.closed {
		c.Close()
		return nil, ErrClosed
	}
	db.all = append(db.all, c)
	return c, nil
}

func (db *DB) acquireReader(ctx context.Context) (*Conn, error) {
	select {
	case c := <-db.readers:
		return c, nil
	default:
	}
	select {
	case c := <-db.readers:
		return c, nil
	case db.rsem <- struct{}{}:
		c, err := db.openReader()
		if err != nil {
			<-db.rsem
			return nil, err
		}
		return c, nil
	case <-ctx.Done():
		return nil, ctx.Err()
	}
}

// enter registers a running call; it fails once Close has started.
func (db *DB) enter() error {
	db.mu.Lock()
	defer db.mu.Unlock()
	if db.closed {
		return ErrClosed
	}
	db.active.Add(1)
	return nil
}

// withInterrupt arranges for c to be interrupted when ctx is cancelled while fn runs.
func withInterrupt(ctx context.Context, c *Conn, fn func() error) error {
	if ctx.Done() == nil {
		return fn()
	}
	// Opening a reader can outlast a deadline. An interrupt delivered before
	// SQLite starts a statement has no effect on that statement.
	if err := ctx.Err(); err != nil {
		return err
	}
	fired := make(chan struct{})
	stop := context.AfterFunc(ctx, func() {
		c.Interrupt()
		close(fired)
	})
	err := fn()
	if !stop() {
		<-fired // the interrupt has been delivered; it is cleared at the next statement start
		if err != nil && IsInterrupt(err) {
			err = errors.Join(ctx.Err(), err)
		}
	}
	return err
}

// Read runs fn on a read connection inside a read transaction (one snapshot). fn must not keep
// c, or Rows from it, after it returns.
func (db *DB) Read(ctx context.Context, fn func(c *Conn) error) error {
	if err := db.enter(); err != nil {
		return err
	}
	defer db.active.Done()
	if err := ctx.Err(); err != nil {
		return err
	}
	c, err := db.acquireReader(ctx)
	if err != nil {
		return err
	}
	defer func() { db.readers <- c }()
	return withInterrupt(ctx, c, func() error {
		if err := c.Exec("BEGIN"); err != nil {
			return err
		}
		ferr := fn(c)
		if c.InTx() {
			if err := c.Exec("COMMIT"); err != nil && ferr == nil {
				ferr = err
			}
			if c.InTx() {
				_ = c.Exec("ROLLBACK")
			}
		}
		return ferr
	})
}

// Write runs fn inside BEGIN IMMEDIATE … COMMIT on the write connection. If fn returns an
// error (or panics) the transaction is rolled back. Writes are serialised; calling Write or
// Read-then-Write from inside fn deadlocks, so fn uses only c.
func (db *DB) Write(ctx context.Context, fn func(c *Conn) error) (err error) {
	if err := db.enter(); err != nil {
		return err
	}
	defer db.active.Done()
	if err := ctx.Err(); err != nil {
		return err
	}
	select {
	case db.wsem <- struct{}{}:
	case <-ctx.Done():
		return ctx.Err()
	}
	defer func() { <-db.wsem }()
	c := db.writer
	if c.db == nil {
		return ErrClosed
	}
	return withInterrupt(ctx, c, func() (err error) {
		if err := c.Exec("BEGIN IMMEDIATE"); err != nil {
			return err
		}
		committed := false
		defer func() {
			if !committed && c.InTx() {
				_ = c.Exec("ROLLBACK")
			}
		}()
		if err := fn(c); err != nil {
			return err
		}
		db.commit.Lock()
		db.seq.Add(1)
		err = c.Exec("COMMIT")
		db.seq.Add(1)
		db.commit.Unlock()
		if err != nil {
			return err
		}
		committed = true
		return nil
	})
}

// WriteMigration runs fn inside BEGIN IMMEDIATE … COMMIT on the write connection with foreign-key
// enforcement temporarily suspended (and legacy_alter_table enabled) so SQLite table-rebuild
// migrations can rename and recreate referenced tables safely. Before COMMIT it runs
// PRAGMA foreign_key_check and rolls back if any violation exists; PRAGMA foreign_keys=ON is
// always restored before returning.
func (db *DB) WriteMigration(ctx context.Context, fn func(c *Conn) error) (err error) {
	if err := db.enter(); err != nil {
		return err
	}
	defer db.active.Done()
	if err := ctx.Err(); err != nil {
		return err
	}
	select {
	case db.wsem <- struct{}{}:
	case <-ctx.Done():
		return ctx.Err()
	}
	defer func() { <-db.wsem }()
	c := db.writer
	if c.db == nil {
		return ErrClosed
	}
	return withInterrupt(ctx, c, func() (err error) {
		if err := c.Exec("PRAGMA foreign_keys = OFF; PRAGMA legacy_alter_table = ON;"); err != nil {
			return err
		}
		defer func() {
			if rerr := c.Exec("PRAGMA legacy_alter_table = OFF; PRAGMA foreign_keys = ON;"); rerr != nil && err == nil {
				err = rerr
			}
		}()
		if err := c.Exec("BEGIN IMMEDIATE"); err != nil {
			return err
		}
		committed := false
		defer func() {
			if !committed && c.InTx() {
				_ = c.Exec("ROLLBACK")
			}
		}()
		if err := fn(c); err != nil {
			return err
		}
		rows := c.Query("PRAGMA foreign_key_check")
		if rows.Next() {
			tbl := rows.Text(0)
			rowid := rows.Int64(1)
			parent := rows.Text(2)
			_ = rows.Close()
			return fmt.Errorf("sqlite: foreign key check failed on %s row %d -> %s", tbl, rowid, parent)
		}
		if err := rows.Close(); err != nil {
			return err
		}
		db.commit.Lock()
		db.seq.Add(1)
		err = c.Exec("COMMIT")
		db.seq.Add(1)
		db.commit.Unlock()
		if err != nil {
			return err
		}
		committed = true
		return nil
	})
}

// tryReaders takes n read connections without waiting (opening new ones within MaxReaders).
// It returns nil when that is not possible right now, so callers never deadlock on the pool.
func (db *DB) tryReaders(n int) []*Conn {
	if n > db.opt.MaxReaders {
		return nil
	}
	var got []*Conn
	for len(got) < n {
		select {
		case c := <-db.readers:
			got = append(got, c)
			continue
		default:
		}
		select {
		case db.rsem <- struct{}{}:
			c, err := db.openReader()
			if err != nil {
				<-db.rsem
				for _, g := range got {
					db.readers <- g
				}
				return nil
			}
			got = append(got, c)
		default:
			for _, g := range got {
				db.readers <- g
			}
			return nil
		}
	}
	return got
}

// ReadConcurrent runs setup and then every fn, each fn on its own read connection and all of
// them at the same time, inside read transactions that see one and the same snapshot. When the
// pool cannot lend enough connections at once, or a read transaction cannot be opened, it falls
// back to running setup and the fns one after the other on a single connection, which is the
// same result. setup may be nil. The first error is returned.
//
// The snapshots are made equal with the commit lock: every connection opens its read
// transaction while ReadConcurrent holds db.commit for reading, which waits out a COMMIT in
// progress and holds off the next one for those few statements, so no COMMIT can become
// visible between them. (An optimistic retry on the commit sequence instead almost never
// succeeded against a busy writer on a real disk, where the fsync makes COMMIT most of a
// write's time.)
func (db *DB) ReadConcurrent(ctx context.Context, setup func(c *Conn) error, fns ...func(c *Conn) error) error {
	sequential := func() error {
		return db.Read(ctx, func(c *Conn) error {
			if setup != nil {
				if err := setup(c); err != nil {
					return err
				}
			}
			for _, fn := range fns {
				if err := fn(c); err != nil {
					return err
				}
			}
			return nil
		})
	}
	if len(fns) < 2 {
		return sequential()
	}
	if err := db.enter(); err != nil {
		return err
	}
	conns := db.tryReaders(len(fns))
	if conns == nil {
		db.active.Done()
		return sequential()
	}
	release := func() {
		for _, c := range conns {
			if c.InTx() {
				_ = c.Exec("ROLLBACK")
			}
			db.readers <- c
		}
		db.active.Done()
	}
	opened := true
	db.commit.RLock()
	for _, c := range conns {
		if err := c.Exec("BEGIN"); err != nil {
			opened = false
			break
		}
		// The first read of the file opens the read transaction (pins the snapshot).
		if _, err := c.QueryInt64("SELECT count(*) FROM sqlite_schema"); err != nil {
			opened = false
			break
		}
	}
	db.commit.RUnlock()
	if !opened {
		release()
		return sequential()
	}
	defer release()
	if err := ctx.Err(); err != nil {
		return err
	}
	if setup != nil {
		if err := withInterrupt(ctx, conns[0], func() error { return setup(conns[0]) }); err != nil {
			return err
		}
	}
	errs := make([]error, len(fns))
	var wg sync.WaitGroup
	for i := range fns {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			defer func() {
				if r := recover(); r != nil {
					errs[i] = fmt.Errorf("sqlite: ReadConcurrent: panic: %v", r)
				}
			}()
			errs[i] = withInterrupt(ctx, conns[i], func() error { return fns[i](conns[i]) })
		}(i)
	}
	wg.Wait()
	for _, err := range errs {
		if err != nil {
			return err
		}
	}
	for _, c := range conns {
		if err := c.Exec("COMMIT"); err != nil {
			return err
		}
	}
	return nil
}

// Backup writes a consistent copy of the database to dstPath with the SQLite online backup API
// while readers and the writer keep working. dstPath must not exist. The copy is a single
// self-contained file (journal mode DELETE), synced before Backup returns.
func (db *DB) Backup(ctx context.Context, dstPath string) error {
	if _, err := os.Lstat(dstPath); err == nil {
		return fmt.Errorf("sqlite: backup destination %s exists", dstPath)
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	dst, err := OpenConn(dstPath, OpenReadWrite, int(db.opt.BusyTimeout/time.Millisecond))
	if err != nil {
		return err
	}
	err = db.Read(ctx, func(src *Conn) error {
		// The read transaction opened by Read pins one snapshot, so the copy is consistent and
		// never restarts while the writer commits.
		if _, err := src.QueryInt64("SELECT count(*) FROM sqlite_schema"); err != nil {
			return err
		}
		return src.backupTo(dst, 4096, ctx.Err)
	})
	if err == nil {
		var mode string
		mode, err = dst.QueryText("PRAGMA journal_mode=DELETE")
		if err == nil && mode != "delete" {
			err = fmt.Errorf("sqlite: backup copy journal_mode is %q", mode)
		}
	}
	if cerr := dst.Close(); err == nil {
		err = cerr
	}
	if err == nil {
		err = syncFile(dstPath)
	}
	if err != nil {
		os.Remove(dstPath)
		os.Remove(dstPath + "-journal")
		os.Remove(dstPath + "-wal")
		os.Remove(dstPath + "-shm")
	}
	return err
}

func syncFile(path string) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	serr := f.Sync()
	cerr := f.Close()
	if serr != nil {
		return serr
	}
	return cerr
}

// IntegrityCheck runs PRAGMA integrity_check on a read connection.
func (db *DB) IntegrityCheck(ctx context.Context) error {
	return db.Read(ctx, func(c *Conn) error { return c.IntegrityCheck() })
}

// IntegrityCheckFile opens path read-only and runs PRAGMA integrity_check on it (for a restored
// snapshot before it is installed). A file that is not a database fails too.
func IntegrityCheckFile(path string) error {
	if _, err := os.Stat(path); err != nil {
		return err
	}
	c, err := OpenConn(path, OpenReadOnly, 5000)
	if err != nil {
		return err
	}
	defer c.Close()
	return c.IntegrityCheck()
}

// Checkpoint runs a WAL checkpoint (TRUNCATE) on the write connection.
func (db *DB) Checkpoint(ctx context.Context) error {
	if err := db.enter(); err != nil {
		return err
	}
	defer db.active.Done()
	select {
	case db.wsem <- struct{}{}:
	case <-ctx.Done():
		return ctx.Err()
	}
	defer func() { <-db.wsem }()
	return db.writer.Exec("PRAGMA wal_checkpoint(TRUNCATE)")
}

// Close waits for running reads and writes to finish, then closes every connection.
func (db *DB) Close() error {
	db.mu.Lock()
	if db.closed {
		db.mu.Unlock()
		return nil
	}
	db.closed = true
	db.mu.Unlock()
	db.active.Wait()
	db.mu.Lock()
	defer db.mu.Unlock()
	var first error
	// Readers first: the writer's close checkpoints the WAL, which needs no reader active.
	for i := len(db.all) - 1; i >= 0; i-- {
		if err := db.all[i].Close(); err != nil && first == nil {
			first = err
		}
	}
	return first
}
