package sqlite

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func openTest(t *testing.T) *DB {
	t.Helper()
	db, err := Open(filepath.Join(t.TempDir(), "t.db"), &Options{MaxReaders: 4})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	return db
}

func TestOpenPragmas(t *testing.T) {
	db := openTest(t)
	ctx := context.Background()
	check := func(c *Conn, pragma, want string) {
		t.Helper()
		var v any
		if err := c.QueryRow("PRAGMA " + pragma).Scan(&v); err != nil {
			t.Fatal(err)
		}
		if got := fmt.Sprint(v); got != want {
			t.Errorf("PRAGMA %s = %s, want %s", pragma, got, want)
		}
	}
	err := db.Write(ctx, func(c *Conn) error {
		check(c, "journal_mode", "wal")
		check(c, "synchronous", "2") // FULL
		check(c, "foreign_keys", "1")
		check(c, "busy_timeout", "5000")
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	err = db.Read(ctx, func(c *Conn) error {
		check(c, "foreign_keys", "1")
		check(c, "query_only", "1")
		check(c, "synchronous", "2")
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if v := Version(); !strings.HasPrefix(v, "3.") {
		t.Errorf("Version() = %q", v)
	}
}

func TestBindScanRoundTrip(t *testing.T) {
	db := openTest(t)
	ctx := context.Background()
	err := db.Write(ctx, func(c *Conn) error {
		if err := c.Exec("CREATE TABLE t(i INTEGER, f REAL, s TEXT, b BLOB, n)"); err != nil {
			return err
		}
		str := "x"
		var nilStr *string
		rows := [][]any{
			{int64(-5), 1.5, "héllo", []byte{0, 1, 2}, nil},
			{7, float32(2), "", []byte{}, true},
			{uint32(9), 0.0, &str, nil, nilStr},
		}
		for _, r := range rows {
			if err := c.Exec("INSERT INTO t VALUES(?,?,?,?,?)", r...); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	err = db.Read(ctx, func(c *Conn) error {
		rows := c.Query("SELECT i, f, s, b, n, typeof(s), typeof(b), typeof(n) FROM t ORDER BY rowid")
		defer rows.Close()
		var got []string
		for rows.Next() {
			var i int64
			var f float64
			var s string
			var b []byte
			var n *int64
			var ts, tb, tn string
			if err := rows.Scan(&i, &f, &s, &b, &n, &ts, &tb, &tn); err != nil {
				return err
			}
			nv := "nil"
			if n != nil {
				nv = fmt.Sprint(*n)
			}
			got = append(got, fmt.Sprintf("%d|%g|%s|%v|%s|%s|%s|%s", i, f, s, b, nv, ts, tb, tn))
		}
		if err := rows.Err(); err != nil {
			return err
		}
		want := []string{
			"-5|1.5|héllo|[0 1 2]|nil|text|blob|null",
			"7|2||[]|1|text|blob|integer",
			"9|0|x|[]|nil|text|null|null",
		}
		if strings.Join(got, "\n") != strings.Join(want, "\n") {
			t.Errorf("got\n%s\nwant\n%s", strings.Join(got, "\n"), strings.Join(want, "\n"))
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
}

func TestErrorsAndRollback(t *testing.T) {
	db := openTest(t)
	ctx := context.Background()
	if err := db.Write(ctx, func(c *Conn) error {
		return c.Exec("CREATE TABLE t(k TEXT PRIMARY KEY, v INTEGER CHECK(v >= 0)); CREATE TABLE u(id INTEGER PRIMARY KEY, t TEXT REFERENCES t(k));")
	}); err != nil {
		t.Fatal(err)
	}
	// A failing function rolls back everything it wrote.
	boom := errors.New("boom")
	err := db.Write(ctx, func(c *Conn) error {
		if err := c.Exec("INSERT INTO t VALUES('a', 1)"); err != nil {
			return err
		}
		return boom
	})
	if !errors.Is(err, boom) {
		t.Fatalf("err = %v", err)
	}
	// Constraint kinds are recognisable.
	err = db.Write(ctx, func(c *Conn) error {
		if err := c.Exec("INSERT INTO t VALUES('a', 1)"); err != nil {
			return err
		}
		return c.Exec("INSERT INTO t VALUES('a', 2)")
	})
	if !IsConstraint(err, CodeConstraintPrimaryKey, CodeConstraintUnique) {
		t.Fatalf("duplicate key: %v", err)
	}
	err = db.Write(ctx, func(c *Conn) error { return c.Exec("INSERT INTO t VALUES('b', -1)") })
	if !IsConstraint(err, CodeConstraintCheck) {
		t.Fatalf("check: %v", err)
	}
	err = db.Write(ctx, func(c *Conn) error { return c.Exec("INSERT INTO u(t) VALUES('zzz')") })
	if !IsConstraint(err, CodeConstraintForeignKey) {
		t.Fatalf("foreign key: %v", err)
	}
	var n int64
	if err := db.Read(ctx, func(c *Conn) error {
		var err error
		n, err = c.QueryInt64("SELECT count(*) FROM t")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if n != 0 {
		t.Fatalf("rows after rollbacks = %d, want 0", n)
	}
	// Readers cannot write.
	err = db.Read(ctx, func(c *Conn) error { return c.Exec("INSERT INTO t VALUES('c', 1)") })
	if err == nil {
		t.Fatal("write through Read succeeded")
	}
	// Wrong argument count and unsupported types are errors, not panics.
	err = db.Read(ctx, func(c *Conn) error { return c.QueryRow("SELECT ?", 1, 2).Scan(new(any)) })
	if err == nil {
		t.Fatal("argument count not checked")
	}
	err = db.Read(ctx, func(c *Conn) error { return c.QueryRow("SELECT ?", struct{}{}).Scan(new(any)) })
	if err == nil {
		t.Fatal("unsupported type accepted")
	}
	err = db.Read(ctx, func(c *Conn) error { return c.QueryRow("SELECT 1 WHERE 0").Scan(new(any)) })
	if !errors.Is(err, ErrNoRows) {
		t.Fatalf("no rows: %v", err)
	}
	// Two statements with arguments are refused.
	err = db.Write(ctx, func(c *Conn) error { return c.Exec("SELECT ?; SELECT 2", 1) })
	if err == nil {
		t.Fatal("multi-statement with args accepted")
	}
	// A panic inside Write rolls back and releases the lock.
	func() {
		defer func() { recover() }()
		_ = db.Write(ctx, func(c *Conn) error {
			_ = c.Exec("INSERT INTO t VALUES('p', 1)")
			panic("x")
		})
	}()
	if err := db.Write(ctx, func(c *Conn) error {
		n, err := c.QueryInt64("SELECT count(*) FROM t")
		if n != 0 {
			return fmt.Errorf("panic did not roll back: %d rows", n)
		}
		return err
	}); err != nil {
		t.Fatal(err)
	}
}

func TestNestedQueriesUseSeparateStatements(t *testing.T) {
	db := openTest(t)
	ctx := context.Background()
	err := db.Write(ctx, func(c *Conn) error {
		if err := c.Exec("CREATE TABLE t(v)"); err != nil {
			return err
		}
		for i := 0; i < 3; i++ {
			if err := c.Exec("INSERT INTO t VALUES(?)", i); err != nil {
				return err
			}
		}
		const q = "SELECT v FROM t WHERE v >= ? ORDER BY v"
		outer := c.Query(q, 0)
		defer outer.Close()
		var pairs int
		for outer.Next() {
			inner := c.Query(q, outer.Int64(0)) // same SQL while the cached one is busy
			for inner.Next() {
				pairs++
			}
			if err := inner.Err(); err != nil {
				return err
			}
		}
		if pairs != 6 {
			return fmt.Errorf("pairs = %d, want 6", pairs)
		}
		return outer.Err()
	})
	if err != nil {
		t.Fatal(err)
	}
}

func TestStatementCacheEviction(t *testing.T) {
	db := openTest(t)
	err := db.Write(context.Background(), func(c *Conn) error {
		c.maxLRU = 8
		for i := 0; i < 50; i++ {
			v, err := c.QueryInt64(fmt.Sprintf("SELECT %d + ?", i), 1)
			if err != nil {
				return err
			}
			if v != int64(i+1) {
				return fmt.Errorf("got %d", v)
			}
		}
		if c.lru.Len() > 8 || len(c.cache) != c.lru.Len() {
			return fmt.Errorf("cache size %d/%d", c.lru.Len(), len(c.cache))
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
}

// Readers keep a consistent snapshot while the writer commits, and many of them run at once.
func TestConcurrentReadersAndWriter(t *testing.T) {
	db := openTest(t)
	ctx := context.Background()
	if err := db.Write(ctx, func(c *Conn) error {
		return c.Exec("CREATE TABLE acct(id INTEGER PRIMARY KEY, bal INTEGER NOT NULL); INSERT INTO acct VALUES(1, 100), (2, 0);")
	}); err != nil {
		t.Fatal(err)
	}
	var stop atomic.Bool
	var wg sync.WaitGroup
	errc := make(chan error, 32)
	for r := 0; r < 8; r++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for !stop.Load() {
				err := db.Read(ctx, func(c *Conn) error {
					a, err := c.QueryInt64("SELECT bal FROM acct WHERE id=1")
					if err != nil {
						return err
					}
					time.Sleep(50 * time.Microsecond) // let the writer commit in between
					b, err := c.QueryInt64("SELECT bal FROM acct WHERE id=2")
					if err != nil {
						return err
					}
					if a+b != 100 {
						return fmt.Errorf("inconsistent snapshot: %d + %d", a, b)
					}
					return nil
				})
				if err != nil {
					errc <- err
					return
				}
			}
		}()
	}
	var wwg sync.WaitGroup
	for w := 0; w < 2; w++ {
		wwg.Add(1)
		go func() {
			defer wwg.Done()
			for i := 0; i < 50; i++ {
				err := db.Write(ctx, func(c *Conn) error {
					if err := c.Exec("UPDATE acct SET bal = bal - 1 WHERE id=1"); err != nil {
						return err
					}
					return c.Exec("UPDATE acct SET bal = bal + 1 WHERE id=2")
				})
				if err != nil {
					errc <- err
					return
				}
			}
		}()
	}
	wwg.Wait()
	stop.Store(true)
	wg.Wait()
	close(errc)
	for err := range errc {
		t.Error(err)
	}
	var b int64
	if err := db.Read(ctx, func(c *Conn) error {
		var err error
		b, err = c.QueryInt64("SELECT bal FROM acct WHERE id=2")
		return err
	}); err != nil || b != 100 {
		t.Fatalf("final balance %d, %v", b, err)
	}
}

func TestContextCancelInterruptsQuery(t *testing.T) {
	db := openTest(t)
	// Test interruption during a statement, not a deadline while opening
	// the first reader (which can take >50 ms on a busy Mac).
	if err := db.Read(context.Background(), func(c *Conn) error { return c.Exec("SELECT 1") }); err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()
	start := time.Now()
	err := db.Read(ctx, func(c *Conn) error {
		// Long but finite: a missed interrupt must fail rather than hang the suite.
		_, err := c.QueryInt64("WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM r WHERE x < 50000000) SELECT count(*) FROM r")
		return err
	})
	if err == nil || !errors.Is(err, context.DeadlineExceeded) || !IsInterrupt(err) {
		t.Fatalf("err = %v", err)
	}
	if d := time.Since(start); d > 5*time.Second {
		t.Fatalf("interrupt took %v", d)
	}
	// The connection is usable afterwards.
	for i := 0; i < 8; i++ {
		if err := db.Read(context.Background(), func(c *Conn) error {
			_, err := c.QueryInt64("SELECT 1")
			return err
		}); err != nil {
			t.Fatal(err)
		}
	}
}

func TestBackupWhileWriting(t *testing.T) {
	dir := t.TempDir()
	db, err := Open(filepath.Join(dir, "src.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	ctx := context.Background()
	if err := db.Write(ctx, func(c *Conn) error {
		if err := c.Exec("CREATE TABLE t(id INTEGER PRIMARY KEY, pad BLOB)"); err != nil {
			return err
		}
		for i := 0; i < 2000; i++ {
			if err := c.Exec("INSERT INTO t(pad) VALUES(randomblob(1000))"); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	stop := make(chan struct{})
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
			}
			_ = db.Write(ctx, func(c *Conn) error { return c.Exec("INSERT INTO t(pad) VALUES(randomblob(1000))") })
		}
	}()
	dst := filepath.Join(dir, "snap.db")
	err = db.Backup(ctx, dst)
	close(stop)
	wg.Wait()
	if err != nil {
		t.Fatal(err)
	}
	if err := IntegrityCheckFile(dst); err != nil {
		t.Fatal(err)
	}
	for _, sfx := range []string{"-wal", "-shm", "-journal"} {
		if _, err := os.Stat(dst + sfx); err == nil {
			t.Errorf("backup left %s", dst+sfx)
		}
	}
	c, err := OpenConn(dst, OpenReadOnly, 1000)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	n, err := c.QueryInt64("SELECT count(*) FROM t")
	if err != nil || n < 2000 {
		t.Fatalf("snapshot rows %d, %v", n, err)
	}
	mode, _ := c.QueryText("PRAGMA journal_mode")
	if mode != "delete" {
		t.Errorf("snapshot journal_mode %q", mode)
	}
	if err := db.Backup(ctx, dst); err == nil {
		t.Error("backup over an existing file succeeded")
	}
}

func TestIntegrityCheckFailsOnGarbage(t *testing.T) {
	p := filepath.Join(t.TempDir(), "junk.db")
	if err := os.WriteFile(p, []byte(strings.Repeat("not a database ", 500)), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := IntegrityCheckFile(p); err == nil {
		t.Fatal("garbage passed the integrity check")
	}
	if err := IntegrityCheckFile(filepath.Join(t.TempDir(), "missing.db")); err == nil {
		t.Fatal("missing file passed")
	}
}

func TestCloseWaitsAndRefuses(t *testing.T) {
	db, err := Open(filepath.Join(t.TempDir(), "c.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	started := make(chan struct{})
	finished := make(chan struct{})
	go func() {
		_ = db.Read(context.Background(), func(c *Conn) error {
			close(started)
			time.Sleep(30 * time.Millisecond)
			return nil
		})
		close(finished)
	}()
	<-started
	if err := db.Close(); err != nil {
		t.Fatal(err)
	}
	select {
	case <-finished:
	default:
		t.Fatal("Close returned while a Read was running")
	}
	if err := db.Read(context.Background(), func(*Conn) error { return nil }); !errors.Is(err, ErrClosed) {
		t.Fatalf("Read after Close: %v", err)
	}
	if err := db.Write(context.Background(), func(*Conn) error { return nil }); !errors.Is(err, ErrClosed) {
		t.Fatalf("Write after Close: %v", err)
	}
}

func TestPathWithURICharacters(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "a?b#c%d")
	if err := os.Mkdir(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	db, err := Open(filepath.Join(dir, "x.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if err := db.Write(context.Background(), func(c *Conn) error { return c.Exec("CREATE TABLE t(x)") }); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(dir, "x.db")); err != nil {
		t.Fatal(err)
	}
}

// ReadConcurrent: every function sees the same snapshot while a writer keeps committing.
func TestReadConcurrentSameSnapshot(t *testing.T) {
	db := openTest(t)
	ctx := context.Background()
	if err := db.Write(ctx, func(c *Conn) error {
		return c.Exec("CREATE TABLE n(v INTEGER); INSERT INTO n VALUES(0);")
	}); err != nil {
		t.Fatal(err)
	}
	stop := make(chan struct{})
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
			}
			_ = db.Write(ctx, func(c *Conn) error { return c.Exec("UPDATE n SET v = v + 1") })
		}
	}()
	parallel := 0
	for i := 0; i < 300; i++ {
		var a, b, s int64
		var ca, cb *Conn
		err := db.ReadConcurrent(ctx, func(c *Conn) error {
			var err error
			s, err = c.QueryInt64("SELECT v FROM n")
			return err
		}, func(c *Conn) error {
			ca = c
			var err error
			a, err = c.QueryInt64("SELECT v FROM n")
			return err
		}, func(c *Conn) error {
			cb = c
			time.Sleep(20 * time.Microsecond)
			var err error
			b, err = c.QueryInt64("SELECT v FROM n")
			return err
		})
		if err != nil {
			t.Fatal(err)
		}
		if a != b || a != s {
			t.Fatalf("snapshots differ: setup %d, fn1 %d, fn2 %d", s, a, b)
		}
		if ca != cb {
			parallel++
		}
	}
	close(stop)
	wg.Wait()
	if parallel == 0 {
		t.Error("ReadConcurrent never ran on separate connections")
	}
	t.Logf("%d of 300 calls ran concurrently", parallel)
	// errors propagate and the pool stays usable
	boom := errors.New("boom")
	err := db.ReadConcurrent(ctx, nil, func(c *Conn) error { return nil }, func(c *Conn) error { return boom })
	if !errors.Is(err, boom) {
		t.Fatalf("err = %v", err)
	}
	for i := 0; i < 10; i++ {
		if err := db.Read(ctx, func(c *Conn) error { _, err := c.QueryInt64("SELECT v FROM n"); return err }); err != nil {
			t.Fatal(err)
		}
	}
}
