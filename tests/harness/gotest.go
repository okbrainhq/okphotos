package main

import (
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"sort"
	"strings"
	"time"
)

// event is one line of `go test -json` (cmd/test2json).
type event struct {
	Time    time.Time
	Action  string
	Package string
	Test    string
	Elapsed float64
	Output  string
}

// testResult is one top-level test with what its subtests and output said.
type testResult struct {
	Pkg     string
	Name    string
	Status  string // pass, fail, skip; "" while running (or when the run was cut off)
	Elapsed time.Duration
	Output  []string // every output line of the test and its subtests
	SubPass int
	SubFail int
	SubSkip int
}

func (r *testResult) key() string { return r.Pkg + " " + r.Name }

// pkgResult is a package's own outcome (build failures, TestMain exits, timeouts).
type pkgResult struct {
	Pkg     string
	Status  string
	Elapsed time.Duration
	Output  []string
}

// goTest is one `go test -json` run.
type goTest struct {
	Args    []string          // after "test -json"
	Env     map[string]string // replaced in the environment
	Dir     string            // working directory (the module root)
	JSONLog string            // the raw stream is appended here
	Scratch *scratch          // watched while the run goes; over its limit the run is killed
	// Progress prints one line per finished top-level test.
	Progress bool

	Tests    map[string]*testResult
	Order    []*testResult
	Packages map[string]*pkgResult
	Err      error // the exit of go test
	Wall     time.Duration
	Killed   bool // stopped by the scratch watcher
}

func (g *goTest) Run(moduleRoot, modPath string) {
	g.Tests = map[string]*testResult{}
	g.Packages = map[string]*pkgResult{}
	var log *os.File
	if g.JSONLog != "" {
		var err error
		if log, err = os.Create(g.JSONLog); err != nil {
			fatalf("%v", err)
		}
		defer log.Close()
	}
	args := append([]string{"test", "-json"}, g.Args...)
	cmd := exec.Command(goBin(), args...)
	cmd.Dir = g.Dir
	cmd.Env = childEnv(g.Env)
	start := time.Now()
	short := func(pkg string) string { return strings.TrimPrefix(strings.TrimPrefix(pkg, modPath), "/") }
	g.Err = runChild(cmd, func(kill func()) {
		if g.Scratch != nil {
			g.Scratch.watch(func() { g.Killed = true; kill() })
		}
	}, func(line string) {
		if log != nil {
			log.WriteString(line + "\n")
		}
		var ev event
		if !strings.HasPrefix(line, "{") || json.Unmarshal([]byte(line), &ev) != nil {
			// Not JSON: a build error of a package, printed by go test itself.
			fmt.Println(line)
			return
		}
		if ev.Test == "" {
			p := g.Packages[ev.Package]
			if p == nil {
				p = &pkgResult{Pkg: ev.Package}
				g.Packages[ev.Package] = p
			}
			switch ev.Action {
			case "output":
				p.Output = append(p.Output, strings.TrimRight(ev.Output, "\n"))
			case "pass", "fail", "skip":
				p.Status = ev.Action
				p.Elapsed = time.Duration(ev.Elapsed * float64(time.Second))
				if ev.Action == "fail" {
					fmt.Printf("  FAIL  %-28s (package)\n", short(ev.Package))
				}
			}
			return
		}
		top, sub, isSub := strings.Cut(ev.Test, "/")
		_ = sub
		k := ev.Package + " " + top
		r := g.Tests[k]
		if r == nil {
			r = &testResult{Pkg: ev.Package, Name: top}
			g.Tests[k] = r
			g.Order = append(g.Order, r)
		}
		switch ev.Action {
		case "output":
			r.Output = append(r.Output, strings.TrimRight(ev.Output, "\n"))
		case "pass", "fail", "skip":
			if isSub {
				switch ev.Action {
				case "pass":
					r.SubPass++
				case "fail":
					r.SubFail++
				case "skip":
					r.SubSkip++
				}
				return
			}
			r.Status = ev.Action
			r.Elapsed = time.Duration(ev.Elapsed * float64(time.Second))
			if g.Progress {
				fmt.Printf("  %-4s  %-28s %-44s %8s\n", strings.ToUpper(ev.Action), short(ev.Package), top, r.Elapsed.Round(10*time.Millisecond))
			}
		}
	}, nil)
	if g.Scratch != nil {
		g.Scratch.endWatch()
	}
	g.Wall = time.Since(start)
}

// Failed lists the failed tests and packages, with the output that explains them.
func (g *goTest) PrintFailures(modPath string, maxLines int) {
	short := func(pkg string) string { return strings.TrimPrefix(strings.TrimPrefix(pkg, modPath), "/") }
	for _, r := range g.Order {
		if r.Status != "fail" && r.Status != "" {
			continue
		}
		state := "FAILED"
		if r.Status == "" {
			state = "DID NOT FINISH"
		}
		fmt.Printf("\n--- %s: %s %s\n", state, short(r.Pkg), r.Name)
		printTail(r.Output, maxLines, func(l string) bool {
			return strings.Contains(l, "Error") || strings.Contains(l, "FAIL") || strings.Contains(l, "panic") ||
				strings.Contains(l, ".go:") || strings.HasPrefix(strings.TrimSpace(l), "after") || strings.Contains(l, "    ")
		})
	}
	failedTests := map[string]bool{}
	for _, r := range g.Order {
		if r.Status == "fail" || r.Status == "" {
			failedTests[r.Pkg] = true
		}
	}
	var pkgs []string
	for p, r := range g.Packages {
		if r.Status == "fail" && !failedTests[p] {
			pkgs = append(pkgs, p)
		}
	}
	sort.Strings(pkgs)
	for _, p := range pkgs {
		fmt.Printf("\n--- FAILED package %s\n", short(p))
		printTail(g.Packages[p].Output, maxLines, nil)
	}
}

// printTail prints the last n lines of out (those keep() accepts when it is set, else all).
func printTail(out []string, n int, keep func(string) bool) {
	var sel []string
	for _, l := range out {
		if strings.HasPrefix(l, "=== ") || strings.HasPrefix(l, "--- PASS") || strings.HasPrefix(l, "    --- PASS") {
			continue
		}
		if keep == nil || keep(l) {
			sel = append(sel, l)
		}
	}
	if len(sel) > n {
		fmt.Printf("    … %d earlier lines in the log\n", len(sel)-n)
		sel = sel[len(sel)-n:]
	}
	for _, l := range sel {
		fmt.Println("   ", strings.TrimRight(l, " "))
	}
}

// fmtDur prints a duration for tables.
func fmtDur(d time.Duration) string {
	switch {
	case d >= time.Minute:
		return d.Round(time.Second).String()
	case d >= time.Second:
		return d.Round(100 * time.Millisecond).String()
	default:
		return d.Round(time.Millisecond).String()
	}
}
