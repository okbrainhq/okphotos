package main

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
)

var rootRoles = []string{"working", "picked", "backup"}

const rootsHelp = `test-roots needs the three directories of PLAN 13 (scratch folders on the real mounts are
enough; they may be network mounts). Give them in one of three ways:

  make test-roots OKPHOTOS_TEST_ROOTS=/path/working,/path/picked,/path/backup

  OKPHOTOS_TEST_ROOT_WORKING=/path/working OKPHOTOS_TEST_ROOT_PICKED=/path/picked \
  OKPHOTOS_TEST_ROOT_BACKUP=/path/backup make test-roots

  OKPHOTOS_TEST_ROOTS_FILE=~/.config/okphotos/test-roots.conf make test-roots
      with lines   working = /path/working
                   picked  = /path/picked
                   backup  = /path/backup

Each must be an existing, writable directory, and no two may be the same or inside one
another. The run creates okphotos-test-<id>/ in each, works only inside it and removes it.
Nothing else in those directories is read, written or deleted.`

// rootsConfig resolves the three directories, or explains what is missing.
func rootsConfig() (map[string]string, string, error) {
	if v := envStr("OKPHOTOS_TEST_ROOTS", ""); v != "" {
		parts := strings.Split(v, ",")
		if len(parts) != 3 {
			return nil, "", fmt.Errorf("OKPHOTOS_TEST_ROOTS has %d entries; it needs three: working,picked,backup", len(parts))
		}
		out := map[string]string{}
		for i, p := range parts {
			out[rootRoles[i]] = strings.TrimSpace(p)
		}
		return out, "OKPHOTOS_TEST_ROOTS", nil
	}
	w, p, b := envStr("OKPHOTOS_TEST_ROOT_WORKING", ""), envStr("OKPHOTOS_TEST_ROOT_PICKED", ""), envStr("OKPHOTOS_TEST_ROOT_BACKUP", "")
	if w != "" || p != "" || b != "" {
		if w == "" || p == "" || b == "" {
			return nil, "", errors.New("set all three of OKPHOTOS_TEST_ROOT_WORKING, OKPHOTOS_TEST_ROOT_PICKED and OKPHOTOS_TEST_ROOT_BACKUP")
		}
		return map[string]string{"working": w, "picked": p, "backup": b}, "OKPHOTOS_TEST_ROOT_*", nil
	}
	if f := envStr("OKPHOTOS_TEST_ROOTS_FILE", ""); f != "" {
		if strings.HasPrefix(f, "~/") {
			h, _ := os.UserHomeDir()
			f = filepath.Join(h, f[2:])
		}
		b, err := os.ReadFile(f)
		if err != nil {
			return nil, "", fmt.Errorf("OKPHOTOS_TEST_ROOTS_FILE: %v", err)
		}
		out := map[string]string{}
		for n, line := range strings.Split(string(b), "\n") {
			line = strings.TrimSpace(line)
			if line == "" || strings.HasPrefix(line, "#") {
				continue
			}
			k, v, ok := strings.Cut(line, "=")
			k, v = strings.TrimSpace(k), strings.TrimSpace(v)
			if !ok || (k != "working" && k != "picked" && k != "backup") || v == "" {
				return nil, "", fmt.Errorf("%s:%d: want role = /path, got %q", f, n+1, line)
			}
			out[k] = v
		}
		if len(out) != 3 {
			return nil, "", fmt.Errorf("%s names %d of the three roles working, picked, backup", f, len(out))
		}
		return out, f, nil
	}
	return nil, "", nil
}

// checkRootDirs: absolute, existing, writable directories, none inside another.
func checkRootDirs(dirs map[string]string) error {
	real := map[string]string{}
	for _, r := range rootRoles {
		d := dirs[r]
		if !filepath.IsAbs(d) {
			return fmt.Errorf("%s: %q is not an absolute path", r, d)
		}
		fi, err := os.Stat(d)
		if err != nil || !fi.IsDir() {
			return fmt.Errorf("%s: %s is not an existing directory (%v)", r, d, err)
		}
		e, err := filepath.EvalSymlinks(d)
		if err != nil {
			return fmt.Errorf("%s: %v", r, err)
		}
		real[r] = filepath.Clean(e)
	}
	for _, a := range rootRoles {
		for _, b := range rootRoles {
			if a == b {
				continue
			}
			if real[a] == real[b] || strings.HasPrefix(real[a]+"/", real[b]+"/") {
				return fmt.Errorf("%s (%s) is the same as or inside %s (%s)", a, dirs[a], b, dirs[b])
			}
		}
	}
	return nil
}

// listing describes the entries directly in a directory (what the run must leave as it found
// it). Deeper levels are not walked: on a network mount that could take hours.
func listing(dir string) ([]string, error) {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	var out []string
	for _, e := range ents {
		// Name, type, size and mtime of each entry: the run must not have touched any of them.
		line := e.Name()
		if fi, err := e.Info(); err == nil {
			line += fmt.Sprintf(" %v %d %d", fi.Mode(), fi.Size(), fi.ModTime().UnixNano())
		}
		out = append(out, line)
	}
	sort.Strings(out)
	return out, nil
}

type ruleLine struct{ role, rule, status, detail string }

func rootsMain() int {
	root := repoRoot()
	modPath := modulePath(root)
	logs := logDir(root)
	dirs, from, err := rootsConfig()
	if err != nil {
		fmt.Fprintf(os.Stderr, "test-roots: REFUSED: %v\n\n%s\n", err, rootsHelp)
		return 2
	}
	if dirs == nil {
		fmt.Fprintf(os.Stderr, "test-roots: REFUSED: no directories given; nothing was tested.\n\n%s\n", rootsHelp)
		return 2
	}
	if err := checkRootDirs(dirs); err != nil {
		fmt.Fprintf(os.Stderr, "test-roots: REFUSED: %v\n\n%s\n", err, rootsHelp)
		return 2
	}
	sc := newScratch("roots", envBytes("GATE_MIN_FREE", 2<<30), envBytes("GATE_MAX_SCRATCH", 4<<30))

	// The run's own folder in each directory, and what was there before.
	var tok [4]byte
	rand.Read(tok[:])
	id := "okphotos-test-" + hex.EncodeToString(tok[:])
	before := map[string][]string{}
	subs := map[string]string{}
	for _, r := range rootRoles {
		l, err := listing(dirs[r])
		if err != nil {
			fatalf("%s: %v", dirs[r], err)
		}
		before[r] = l
	}
	for _, r := range rootRoles {
		sub := filepath.Join(dirs[r], id)
		if err := os.Mkdir(sub, 0o755); err != nil {
			fmt.Fprintf(os.Stderr, "test-roots: cannot create %s: %v (is the directory writable?)\n", sub, err)
			return 1
		}
		subs[r] = sub
		atExit(func() { removeRootSub(sub) })
	}
	fmt.Printf("test-roots: directories from %s:\n", from)
	for _, r := range rootRoles {
		fmt.Printf("  %-8s %s   (this run works only in %s/)\n", r, dirs[r], id)
	}

	pkgs := rootsPackages(root)
	if len(pkgs) == 0 {
		fail0 := "no package has tests that read OKPHOTOS_TEST_ROOTS"
		fmt.Fprintf(os.Stderr, "test-roots: FAILED: %s\n", fail0)
		return 1
	}
	gt := &goTest{
		Args: append([]string{"-count=1", "-p=1", "-timeout", envDur("GATE_TIMEOUT", 60*time.Minute).String(), "-run", envStr("GATE_RUN", "^TestRoots")}, pkgs...),
		Env: map[string]string{
			"OKPHOTOS_TEST_ROOTS": subs["working"] + "," + subs["picked"] + "," + subs["backup"],
			"TMPDIR":              sc.dir,
		},
		Dir: root, JSONLog: filepath.Join(logs, "test-roots.jsonl"), Scratch: sc, Progress: true,
	}
	fmt.Printf("test-roots: go test -run '%s' %s (one package at a time)\n", gt.Args[5], strings.Join(pkgs, " "))
	gt.Run(root, modPath)
	short := func(pkg string) string { return strings.TrimPrefix(strings.TrimPrefix(pkg, modPath), "/") }

	var problems []string
	fail := func(format string, args ...any) { problems = append(problems, fmt.Sprintf(format, args...)) }
	ran := 0
	var rules []ruleLine
	for _, r := range gt.Order {
		switch r.Status {
		case "pass":
			ran++
		case "fail":
			ran++
			fail("%s %s failed", short(r.Pkg), r.Name)
		case "":
			fail("%s %s did not finish", short(r.Pkg), r.Name)
		}
		for _, line := range r.Output {
			if i := strings.Index(line, "ROOTS-RULE|"); i >= 0 {
				f := strings.SplitN(line[i+len("ROOTS-RULE|"):], "|", 4)
				if len(f) == 4 {
					rules = append(rules, ruleLine{f[0], f[1], f[2], f[3]})
				}
			}
		}
	}
	for _, p := range gt.Packages {
		failedTest := false
		for _, r := range gt.Order {
			failedTest = failedTest || (r.Pkg == p.Pkg && r.Status != "pass" && r.Status != "skip")
		}
		if p.Status == "fail" && !failedTest {
			fail("package %s failed outside its tests (build error, TestMain or timeout)", short(p.Pkg))
		}
	}
	if gt.Killed {
		fail("stopped: local scratch space over the limit (GATE_MAX_SCRATCH)")
	}
	if ran == 0 {
		fail("ZERO tests ran")
	}
	gt.PrintFailures(modPath, 40)

	// Clean up the run's folders now, then prove that nothing else changed.
	for _, r := range rootRoles {
		removeRootSub(subs[r])
		if _, err := os.Stat(subs[r]); !errors.Is(err, fs.ErrNotExist) {
			fail("%s was not removed: %v", subs[r], err)
		}
		after, err := listing(dirs[r])
		if err != nil {
			fail("%s: %v", dirs[r], err)
			continue
		}
		if strings.Join(after, "\x00") != strings.Join(before[r], "\x00") {
			fail("the listing of %s changed (name, type, size or mtime of an entry): before %q, after %q", dirs[r], before[r], after)
		}
	}

	fmt.Printf("\n==== test-roots report ====\n")
	for _, r := range rootRoles {
		fmt.Printf("%-8s %s\n", r, dirs[r])
	}
	fmt.Printf("\nrules of PLAN 2.2 and 6.4 (PASS/FAIL: OKPhotos depends on it; INFO: recorded, not required)\n")
	byRole := map[string][]ruleLine{}
	var order []string
	for _, l := range rules {
		if _, ok := byRole[l.role]; !ok {
			order = append(order, l.role)
		}
		byRole[l.role] = append(byRole[l.role], l)
	}
	for _, role := range order {
		fmt.Printf("\n  [%s]\n", role)
		for _, l := range byRole[role] {
			fmt.Printf("  %-4s  %-44s %s\n", l.status, l.rule, l.detail)
		}
	}
	fmt.Printf("\ntests\n")
	for _, r := range gt.Order {
		st := strings.ToUpper(r.Status)
		if st == "" {
			st = "CUT"
		}
		extra := ""
		if r.SubPass+r.SubFail > 0 {
			extra = fmt.Sprintf("%d subtests passed, %d failed", r.SubPass, r.SubFail)
		}
		fmt.Printf("  %-5s %-16s %-26s %8s  %s\n", st, short(r.Pkg), r.Name, fmtDur(r.Elapsed), extra)
	}
	fmt.Printf("\nclean-up: %s/ removed from all three directories; every other entry has the name, type, size and mtime it had before\n", id)
	fmt.Printf("log: %s\n", gt.JSONLog)
	if len(problems) > 0 {
		fmt.Printf("\ntest-roots: FAILED\n")
		for _, p := range problems {
			fmt.Printf("  - %s\n", p)
		}
		return 1
	}
	fmt.Printf("\ntest-roots: PASSED (%d tests, %d rule lines)\n", ran, len(rules))
	return 0
}

// rootsPackages lists the packages whose tests read OKPHOTOS_TEST_ROOTS: the real-mount tests
// (TestRoots* elsewhere, such as internal/ingest TestRootsAndLocalDirs, are ordinary tests).
func rootsPackages(root string) []string {
	seen := map[string]bool{}
	var out []string
	filepath.WalkDir(root, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		if d.IsDir() {
			n := d.Name()
			if p != root && (strings.HasPrefix(n, ".") || n == "build" || n == "var" || n == "testdata" || n == "node_modules") {
				return filepath.SkipDir
			}
			return nil
		}
		if !strings.HasSuffix(p, "_test.go") {
			return nil
		}
		b, err := os.ReadFile(p)
		if err == nil && strings.Contains(string(b), "\"OKPHOTOS_TEST_ROOTS\"") {
			rel, _ := filepath.Rel(root, filepath.Dir(p))
			if !seen[rel] {
				seen[rel] = true
				out = append(out, "./"+filepath.ToSlash(rel))
			}
		}
		return nil
	})
	sort.Strings(out)
	return out
}

// removeRootSub removes the run's folder in one directory (idempotent; on a network mount a
// remove can fail transiently, so it is tried three times).
func removeRootSub(sub string) {
	for i := 0; i < 3; i++ {
		if err := os.RemoveAll(sub); err == nil {
			return
		}
		time.Sleep(time.Second)
	}
	if _, err := os.Stat(sub); err == nil {
		fmt.Fprintf(os.Stderr, "test-roots: could not remove %s; remove it by hand\n", sub)
	}
}
