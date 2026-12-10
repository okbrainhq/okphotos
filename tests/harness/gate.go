package main

import (
	"crypto/rand"
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"time"
)

// coverMap is tests/gate/invariants.txt.
type coverMap struct {
	invariants []string          // ids, in file order
	text       map[string]string // id → requirement
	covers     map[string][]string
	coverOrder []string // "pkg Test" keys in file order
	crashKinds []string
	faultKinds []string
}

func readCoverMap(path, modPath string) coverMap {
	b, err := os.ReadFile(path)
	if err != nil {
		fatalf("coverage map: %v", err)
	}
	m := coverMap{text: map[string]string{}, covers: map[string][]string{}}
	for n, line := range strings.Split(string(b), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		f := strings.Fields(line)
		bad := func() { fatalf("%s:%d: cannot read %q", path, n+1, line) }
		switch f[0] {
		case "invariant":
			if len(f) < 3 {
				bad()
			}
			m.invariants = append(m.invariants, f[1])
			m.text[f[1]] = strings.Join(f[2:], " ")
		case "cover":
			if len(f) < 4 {
				bad()
			}
			k := modPath + "/" + f[1] + " " + f[2]
			m.covers[k] = append(m.covers[k], f[3:]...)
			m.coverOrder = append(m.coverOrder, k)
		case "crash-kind":
			m.crashKinds = append(m.crashKinds, strings.Join(f[1:], " "))
		case "fault-class":
			m.faultKinds = append(m.faultKinds, strings.Join(f[1:], " "))
		default:
			bad()
		}
	}
	for k, ids := range m.covers {
		for _, id := range ids {
			if _, ok := m.text[id]; !ok {
				fatalf("%s: %s covers %s, which is not an invariant of the file", path, k, id)
			}
		}
	}
	return m
}

var (
	reCases = []*regexp.Regexp{
		regexp.MustCompile(`crash matrix: (\d+) kill points`),
		regexp.MustCompile(`fault matrix: (\d+) cases`),
		regexp.MustCompile(`(\d+) fault cases over`),
	}
	reDeclared = regexp.MustCompile(`GATE-CASES: (\d+)`)
	reCovers   = regexp.MustCompile(`GATE-COVERS:((?:\s+[A-Z][A-Z0-9]*)+)`)
	reDetail   = regexp.MustCompile(`(crash matrix: .*|fault matrix: .*|\d+ fault cases over .*|e2e: .*|a backup makes \d+ fsx steps)`)
)

// cases is the number of cases a test ran: the largest of its matrix report, its passed
// subtests, and 1 for a test that passed without either.
func cases(r *testResult) (n int, detail string) {
	sum, declared := 0, -1
	for _, line := range r.Output {
		if m := reDeclared.FindStringSubmatch(line); m != nil {
			declared, _ = strconv.Atoi(m[1])
		}
		for _, re := range reCases {
			if m := re.FindStringSubmatch(line); m != nil {
				v, _ := strconv.Atoi(m[1])
				sum += v
			}
		}
		if detail == "" {
			if m := reDetail.FindString(line); m != "" {
				detail = strings.TrimSpace(m)
			}
		}
	}
	n = max(sum, r.SubPass)
	if declared >= 0 {
		n = declared
	}
	if n == 0 && r.Status == "pass" {
		n = 1
	}
	if r.Status != "pass" {
		n = 0
	}
	return n, detail
}

// countLines finds "  <name>  N <unit>" in the outputs: the per-kind lines of the matrix
// reports.
func countLines(results []*testResult, name, unit string) int {
	re := regexp.MustCompile(`^\s*` + regexp.QuoteMeta(name) + `\s+(\d+) ` + unit + `\s*$`)
	n := 0
	for _, r := range results {
		if r.Status != "pass" && r.Status != "fail" {
			continue
		}
		for _, line := range r.Output {
			// test2json keeps the file:line prefix only on the first line of a t.Log.
			if m := re.FindStringSubmatch(line); m != nil {
				v, _ := strconv.Atoi(m[1])
				n += v
			}
		}
	}
	return n
}

func gateMain() int {
	root := repoRoot()
	modPath := modulePath(root)
	logs := logDir(root)
	start := time.Now()

	seed := uint64(0)
	if v := envStr("GATE_SEED", ""); v != "" {
		n, err := strconv.ParseUint(v, 10, 64)
		if err != nil {
			fatalf("GATE_SEED=%q is not a number", v)
		}
		seed = n
	} else {
		var b [8]byte
		rand.Read(b[:])
		seed = binary.LittleEndian.Uint64(b[:]) >> 1 // fits -shuffle's int64
	}
	timeout := envDur("GATE_TIMEOUT", 60*time.Minute)
	budget := envDur("GATE_BUDGET", 15*time.Minute)
	narrow := envStr("GATE_RUN", "")
	cm := readCoverMap(filepath.Join(root, "tests", "gate", "invariants.txt"), modPath)

	fmt.Printf("storage-gate: seed %d (replay: make storage-gate GATE_SEED=%d)\n", seed, seed)
	// The gate peaked at 3.9 GB here (24 CPUs run the matrices in parallel): leave room.
	sc := newScratch("gate", envBytes("GATE_MIN_FREE", 6<<30), envBytes("GATE_MAX_SCRATCH", 8<<30))

	// One run: every TestGate* plus the named tests of the map.
	names := map[string]bool{}
	for _, k := range cm.coverOrder {
		names[strings.Fields(k)[1]] = true
	}
	var alts []string
	for n := range names {
		if !strings.HasPrefix(n, "TestGate") {
			alts = append(alts, regexp.QuoteMeta(n))
		}
	}
	sort.Strings(alts)
	pattern := "^(TestGate.*|" + strings.Join(alts, "|") + ")$"
	if narrow != "" {
		pattern = narrow
		fmt.Printf("storage-gate: GATE_RUN=%q narrows the run: coverage will be incomplete and the gate fails (use it to debug)\n", narrow)
	}
	gt := &goTest{
		Args: []string{"-count=1", "-shuffle=" + strconv.FormatUint(seed, 10), "-timeout", timeout.String(), "-run", pattern, "./..."},
		Env: map[string]string{
			"OKPHOTOS_GATE": "1", "OKPHOTOS_GATE_SEED": strconv.FormatUint(seed, 10),
			"TMPDIR": sc.dir,
		},
		Dir: root, JSONLog: filepath.Join(logs, "storage-gate.jsonl"), Scratch: sc, Progress: true,
	}
	if v := envStr("GATE_E2E_CASES", ""); v != "" {
		gt.Env["OKPHOTOS_GATE_E2E_CASES"] = v
	}
	fmt.Printf("storage-gate: go test -run '%s' ./... (load %s, %d CPUs)\n", pattern, loadAvg(), runtime.NumCPU())
	gt.Run(root, modPath)

	short := func(pkg string) string { return strings.TrimPrefix(strings.TrimPrefix(pkg, modPath), "/") }
	var problems []string
	fail := func(format string, args ...any) { problems = append(problems, fmt.Sprintf(format, args...)) }

	// Tests: what ran, how many cases, what each covers.
	covers := map[string][]string{} // invariant → "Test (cases)"
	total := 0
	var gateTests []*testResult
	unmapped := []string{}
	for _, r := range gt.Order {
		n, _ := cases(r)
		total += n
		isGate := strings.HasPrefix(r.Name, "TestGate")
		mapped := cm.covers[r.key()]
		for _, line := range r.Output {
			if m := reCovers.FindStringSubmatch(line); m != nil {
				mapped = append(mapped, strings.Fields(m[1])...)
			}
		}
		switch r.Status {
		case "fail":
			fail("%s %s failed", short(r.Pkg), r.Name)
		case "skip":
			if isGate || len(mapped) > 0 {
				fail("%s %s was skipped under OKPHOTOS_GATE=1: a gate test must run", short(r.Pkg), r.Name)
			}
		case "":
			fail("%s %s did not finish", short(r.Pkg), r.Name)
		}
		if isGate {
			gateTests = append(gateTests, r)
			if r.Status == "pass" && n == 0 {
				fail("%s %s passed but ran no case", short(r.Pkg), r.Name)
			}
			if len(mapped) == 0 {
				unmapped = append(unmapped, short(r.Pkg)+" "+r.Name)
			}
		}
		if r.Status == "pass" && n > 0 {
			seen := map[string]bool{}
			for _, id := range mapped {
				if !seen[id] {
					seen[id] = true
					covers[id] = append(covers[id], fmt.Sprintf("%s(%d)", strings.TrimPrefix(r.Name, "Test"), n))
				}
			}
		}
	}
	testFailed := map[string]bool{}
	for _, r := range gt.Order {
		if r.Status == "fail" {
			testFailed[r.Pkg] = true
		}
	}
	for _, p := range gt.Packages {
		if p.Status == "fail" && !testFailed[p.Pkg] {
			fail("package %s failed outside its tests (build error, TestMain or timeout)", short(p.Pkg))
		}
	}
	if gt.Killed {
		fail("stopped: scratch space over the %s limit (GATE_MAX_SCRATCH)", gb(sc.max))
	}
	if gt.Err != nil && len(problems) == 0 {
		fail("go test: %v", gt.Err)
	}
	if total == 0 {
		fail("ZERO cases ran: a gate that runs nothing proves nothing")
	}
	if narrow == "" {
		for _, k := range cm.coverOrder {
			if _, ok := gt.Tests[k]; !ok {
				fail("%s is named in tests/gate/invariants.txt but did not run (renamed or removed? keep the file current)", strings.Replace(short(k), " ", " ", 1))
			}
		}
	}

	gt.PrintFailures(modPath, 40)

	// ---- summary ----
	fmt.Printf("\n==== storage-gate summary ====\n")
	fmt.Printf("seed %d   replay: make storage-gate GATE_SEED=%d\n\n", seed, seed)
	fmt.Printf("%-6s %-26s %-44s %9s %8s  %s\n", "result", "package", "test", "cases", "time", "matrix")
	sort.SliceStable(gt.Order, func(i, j int) bool {
		gi, gj := strings.HasPrefix(gt.Order[i].Name, "TestGate"), strings.HasPrefix(gt.Order[j].Name, "TestGate")
		if gi != gj {
			return gi
		}
		return gt.Order[i].key() < gt.Order[j].key()
	})
	for _, r := range gt.Order {
		n, detail := cases(r)
		st := strings.ToUpper(r.Status)
		if st == "" {
			st = "CUT"
		}
		if len(detail) > 70 {
			detail = detail[:70] + "…"
		}
		fmt.Printf("%-6s %-26s %-44s %9d %8s  %s\n", st, short(r.Pkg), r.Name, n, fmtDur(r.Elapsed), detail)
	}
	fmt.Printf("%-6s %-26s %-44s %9d\n", "", "", "total cases", total)

	fmt.Printf("\ninvariant coverage (PLAN 6.12; map: tests/gate/invariants.txt)\n")
	for _, id := range cm.invariants {
		got := covers[id]
		mark := "covered"
		if len(got) == 0 {
			mark = "NOT COVERED"
			fail("invariant %s has no passing test: %s", id, cm.text[id])
		}
		fmt.Printf("  %-4s %-11s %s\n       %s\n", id, mark, cm.text[id], strings.Join(got, " "))
	}

	fmt.Printf("\nPLAN 10 matrices\n")
	var kinds, faults []string
	for _, k := range cm.crashKinds {
		n := countLines(gateTests, k, "kill points")
		kinds = append(kinds, fmt.Sprintf("%s %d", k, n))
		if n == 0 {
			fail("the crash matrix has no kill point in %s operations", k)
		}
	}
	for _, k := range cm.faultKinds {
		n := countLines(gateTests, k, "cases")
		faults = append(faults, fmt.Sprintf("%s %d", k, n))
		if n == 0 {
			fail("the fault matrix has no %q case", k)
		}
	}
	fmt.Printf("  crash matrix kill points by kind: %s\n", strings.Join(kinds, ", "))
	fmt.Printf("  fault matrix cases by fault:      %s\n", strings.Join(faults, ", "))
	if len(unmapped) > 0 {
		fmt.Printf("  unmapped TestGate* tests (they ran and count as cases, but cover no invariant until\n"+
			"  tests/gate/invariants.txt names them or they log GATE-COVERS): %s\n", strings.Join(unmapped, ", "))
	}

	wall := time.Since(start)
	fmt.Printf("\ntime: %s for the whole gate (go test %s); budget %s (GATE_BUDGET): ", fmtDur(wall), fmtDur(gt.Wall), budget)
	if wall <= budget {
		fmt.Printf("within budget\n")
	} else {
		fmt.Printf("OVER BUDGET by %s\n", fmtDur(wall-budget))
		if envStr("GATE_BUDGET_STRICT", "") == "1" {
			fail("over the time budget (GATE_BUDGET_STRICT=1)")
		}
	}
	slow := append([]*testResult(nil), gt.Order...)
	sort.Slice(slow, func(i, j int) bool { return slow[i].Elapsed > slow[j].Elapsed })
	var top []string
	for i, r := range slow {
		if i == 5 {
			break
		}
		top = append(top, fmt.Sprintf("%s %s", r.Name, fmtDur(r.Elapsed)))
	}
	fmt.Printf("  slowest: %s\n", strings.Join(top, ", "))
	fmt.Printf("  machine load at the start %s on %d CPUs, at the end %s\n", gtLoad, runtime.NumCPU(), loadAvg())
	sc.endWatch()
	fmt.Printf("scratch: peak %s of the %s limit (GATE_MAX_SCRATCH)\n", gb(max(sc.peak.Load(), dirSize(sc.dir))), gb(sc.max))
	fmt.Printf("log: %s\n", gt.JSONLog)

	if len(problems) > 0 {
		fmt.Printf("\nstorage-gate: FAILED (seed %d)\n", seed)
		for _, p := range problems {
			fmt.Printf("  - %s\n", p)
		}
		return 1
	}
	fmt.Printf("\nstorage-gate: PASSED: %d cases in %d tests, every invariant covered (seed %d)\n", total, len(gt.Order), seed)
	return 0
}

var gtLoad = loadAvg()
