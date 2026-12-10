package main

import (
	"bufio"
	"bytes"
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"time"
)

// budget is one line of tests/bench/budgets.txt.
type budget struct {
	Metric  string
	Target  float64 // NaN: none
	Unit    string
	Status  string // enforced, expected-fail, report
	Until   string // the work package of expected-fail
	What    string
	Line    int
	samples []float64
}

func readBudgets(path string) []*budget {
	b, err := os.ReadFile(path)
	if err != nil {
		fatalf("budgets: %v", err)
	}
	var out []*budget
	seen := map[string]bool{}
	for n, line := range strings.Split(string(b), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		f := strings.Fields(line)
		if len(f) < 4 {
			fatalf("%s:%d: want metric target unit status what…", path, n+1)
		}
		bu := &budget{Metric: f[0], Unit: f[2], What: strings.Join(f[4:], " "), Line: n + 1, Target: math.NaN()}
		if f[1] != "-" {
			v, err := strconv.ParseFloat(f[1], 64)
			if err != nil {
				fatalf("%s:%d: target %q", path, n+1, f[1])
			}
			bu.Target = v
		}
		switch st := f[3]; {
		case st == "enforced" || st == "report":
			bu.Status = st
		case strings.HasPrefix(st, "expected-fail:"):
			bu.Status, bu.Until = "expected-fail", strings.TrimPrefix(st, "expected-fail:")
		default:
			fatalf("%s:%d: status %q (enforced, report or expected-fail:<WP>)", path, n+1, st)
		}
		if bu.Status != "report" && math.IsNaN(bu.Target) {
			fatalf("%s:%d: %s has no target", path, n+1, bu.Metric)
		}
		if seen[bu.Metric] {
			fatalf("%s:%d: %s is listed twice", path, n+1, bu.Metric)
		}
		seen[bu.Metric] = true
		out = append(out, bu)
	}
	return out
}

// A probe runs one benchmark once and returns metric → value (in the budget's unit, ms).
// Metrics named "name|part" are per-part values: the gate keeps the best of each part over
// the repetitions, then takes the worst part (catalog: worst query).
type probe struct {
	name    string
	metrics []string // the budget metrics it feeds (prefixes before "|")
	run     func(ctx *benchCtx) (map[string]float64, error)
}

type benchCtx struct {
	root    string
	scratch string
	core    []string // core bench binaries
}

func (c *benchCtx) goTest(env map[string]string, args ...string) (string, error) {
	cmd := exec.Command(goBin(), append([]string{"test", "-count=1"}, args...)...)
	cmd.Dir = c.root
	e := map[string]string{"TMPDIR": c.scratch}
	for k, v := range env {
		e[k] = v
	}
	cmd.Env = childEnv(e)
	var out bytes.Buffer
	err := runChild(cmd, nil, func(l string) { out.WriteString(l + "\n") }, &out)
	return out.String(), err
}

func (c *benchCtx) exe(path string) (string, error) {
	cmd := exec.Command(path)
	cmd.Dir = c.root
	cmd.Env = childEnv(map[string]string{"TMPDIR": c.scratch})
	var out bytes.Buffer
	err := runChild(cmd, nil, func(l string) { out.WriteString(l + "\n") }, &out)
	return out.String(), err
}

func lines(s string) []string { return strings.Split(s, "\n") }

// ms parses a Go duration ("9.45ms", "1.2s") into milliseconds.
func ms(s string) (float64, bool) {
	d, err := time.ParseDuration(strings.TrimSpace(s))
	if err != nil {
		return 0, false
	}
	return float64(d) / 1e6, true
}

// benchMetrics reads Go benchmark result lines: "BenchmarkX-24  N  v unit  v unit …".
func benchMetrics(out, name string) map[string]float64 {
	m := map[string]float64{}
	for _, l := range lines(out) {
		f := strings.Fields(l)
		if len(f) < 4 || !strings.HasPrefix(f[0], name) {
			continue
		}
		for i := 2; i+1 < len(f); i += 2 {
			if v, err := strconv.ParseFloat(f[i], 64); err == nil {
				m[f[i+1]] = v
			}
		}
	}
	return m
}

var (
	reCatRow    = regexp.MustCompile(`^(\S.*?)\s+(\S+ms|-)\s+(\S+ms|-)\s+(\S+ms|-)\s+(\S+ms|-)\s+(\S+ms|-)\s+(\d+)$`)
	reToneGrid  = regexp.MustCompile(`^\s+one-off build \(grid \+ coefficients\)\s+([\d.]+) ms$`)
	reRenderRow = regexp.MustCompile(`^\s+(.+?)\s+([\d.]+) ms\s+[\d.]+ ns/pixel$`)
	reJPEGRow   = regexp.MustCompile(`^(encode|resize)\s+(.+?)\s+\d+x\d+(?:\s+->\s+\d+x\d+)?\s+([\d.]+) ms`)
	reExportRow = regexp.MustCompile(`^export\s+47 MP Q2 DNG( \+ warp)?\s+(.+?)\s+\d+x\d+\s+([\d.]+) ms`)
	reDecodeRow = regexp.MustCompile(`^decode\s+(.+?)\s+\d+x\d+\s+(\d+) threads?\s+([\d.]+) ms`)
	// bench_base (WP-A6): label, what, threads, kernel set, ms. Each case is printed with the
	// scalar kernels first and the SIMD ones after, so the last line of a case wins: SIMD where
	// the CPU has it.
	reBaseRow   = regexp.MustCompile(`^base\s+(.+?)\s+(scale \d \([^)]*\))\s+\d+x\d+\s+(\d+) threads?\s+(\S+)\s+([\d.]+) ms`)
	reOpen      = regexp.MustCompile(`open to first 2048 frame .*?: (\S+)$`)
	reSlider    = regexp.MustCompile(`jpeg, slider change .*?: render (\S+), encode (\S+), server total (\S+), HTTP round trip (\S+) `)
	reBackupRun = regexp.MustCompile(`gzip Default \(chosen\).*whole run (\S+)$`)
	reRestore   = regexp.MustCompile(`whole restore (\S+)$`)
)

func probes() []probe {
	return []probe{
		{name: "core", metrics: []string{"render.c.", "jpeg.", "decode.", "base.", "export."}, run: func(c *benchCtx) (map[string]float64, error) {
			m := map[string]float64{}
			if len(c.core) == 0 {
				return m, fmt.Errorf("no core bench binaries (CORE_BENCH_BIN)")
			}
			for _, bin := range c.core {
				out, err := c.exe(bin)
				if err != nil {
					return m, fmt.Errorf("%s: %v", filepath.Base(bin), err)
				}
				section := ""
				for _, l := range lines(out) {
					if strings.HasPrefix(l, "preview ") || strings.HasPrefix(l, "1:1 ") || strings.HasPrefix(l, "histogram") || strings.HasPrefix(l, "kernels") || strings.HasPrefix(l, "tone-grid ") {
						section = strings.Fields(l)[0]
					}
					if r := reRenderRow.FindStringSubmatch(l); r != nil && section == "preview" {
						v, _ := strconv.ParseFloat(r[2], 64)
						switch r[1] {
						case "defaults (look standard)":
							m["render.c.preview_defaults"] = v
						case "everything":
							m["render.c.preview_everything"] = v
						case "highlights -100, shadows +100 (local)":
							m["render.c.preview_tone_local"] = v
						}
					}
					if r := reToneGrid.FindStringSubmatch(l); r != nil && section == "tone-grid" {
						if v, err := strconv.ParseFloat(r[1], 64); err == nil {
							m["render.c.tone_grid_build"] = v
						}
					}
					if r := reJPEGRow.FindStringSubmatch(l); r != nil {
						v, _ := strconv.ParseFloat(r[3], 64)
						switch r[1] + " " + r[2] {
						case "encode 47 MP q90 4:4:4 optimised, auto threads":
							m["jpeg.encode_47mp_444"] = v
						case "encode 47 MP q90 4:2:0 optimised, auto threads":
							m["jpeg.encode_47mp_420"] = v
						case "encode preview q85 4:2:0 optimised, 1 thread":
							m["jpeg.encode_preview"] = v
						case "resize 47 MP to preview, linear light":
							m["jpeg.resize_47mp_preview"] = v
						}
					}
					if r := reBaseRow.FindStringSubmatch(l); r != nil {
						v, _ := strconv.ParseFloat(r[5], 64)
						body := ""
						switch {
						case strings.Contains(r[1], "Q2 DNG"):
							body = "q2"
						case strings.Contains(r[1], "A7C II ARW2"):
							body = "a7c2"
						}
						mt := r[3] != "1"
						// The Q2 file with its lens data, all corrections on (WP-A7).
						if strings.Contains(r[1], "+ warp") {
							switch {
							case r[2] == "scale 4 (lens)" && mt:
								m["base.q2_lens_preview_mt"] = v
							case r[2] == "scale 4 (lens)" && r[4] != "scalar":
								m["base.q2_lens_preview_1t"] = v
							case r[2] == "scale 1 (lens, all)" && mt:
								m["base.q2_lens_tiles_all_mt"] = v
							case r[2] == "scale 1 (lens, 1:1)" && mt:
								m["base.q2_lens_viewport_mt"] = v
							case r[2] == "scale 4 (proxy open)" && mt:
								m["base.q2_proxy_open_mt"] = v
							case r[2] == "scale 4 (proxy write)" && mt:
								m["base.q2_proxy_write_mt"] = v
							}
						}
						if body != "" {
							switch {
							case r[2] == "scale 4 (whole)" && mt:
								m["base."+body+"_preview_mt"] = v
							case r[2] == "scale 4 (whole)" && r[4] == "scalar":
								m["base."+body+"_preview_1t_scalar"] = v
							case r[2] == "scale 1 (all tiles)" && mt:
								m["base."+body+"_tiles_all_mt"] = v
							case r[2] == "scale 1 (1:1 viewport)" && mt:
								m["base."+body+"_viewport_mt"] = v
							}
						}
					}
					if r := reExportRow.FindStringSubmatch(l); r != nil {
						v, _ := strconv.ParseFloat(r[3], 64)
						lens := ""
						if r[1] != "" {
							lens = "_lens"
						}
						switch r[2] {
						case "q90 4:2:0, auto threads":
							m["export.full_47mp"+lens] = v
						case "q90 4:2:0, 1 thread":
							m["export.full_47mp"+lens+"_1t"] = v
						case "tiff16, auto threads":
							m["export.tiff16_47mp"+lens] = v
						}
					}
					if r := reDecodeRow.FindStringSubmatch(l); r != nil {
						v, _ := strconv.ParseFloat(r[3], 64)
						suffix := "_mt"
						if r[2] == "1" {
							suffix = "_1t"
						}
						switch {
						case strings.Contains(r[1], "Q2 DNG"):
							m["decode.q2_dng"+suffix] = v
						case strings.Contains(r[1], "A7C II ARW2"):
							m["decode.a7c2_arw2"+suffix] = v
						}
					}
				}
			}
			return m, nil
		}},
		{name: "thumb", metrics: []string{"thumb."}, run: func(c *benchCtx) (map[string]float64, error) {
			out, err := c.goTest(nil, "-run", "^$", "-bench", "^BenchmarkThumbFromCache$", "-benchtime", "1x", "./tests/bench")
			bm := benchMetrics(out, "BenchmarkThumbFromCache")
			m := map[string]float64{}
			if v, ok := bm["p95-ms"]; ok {
				m["thumb.read_p95"] = v
			}
			if v, ok := bm["p50-ms"]; ok {
				m["thumb.read_p50"] = v
			}
			return m, err
		}},
		{name: "import", metrics: []string{"import."}, run: func(c *benchCtx) (map[string]float64, error) {
			out, err := c.goTest(nil, "-run", "^$", "-bench", "^BenchmarkRenditionsQ2$", "-benchtime", "2x", "./internal/ingest")
			m := map[string]float64{}
			if v, ok := benchMetrics(out, "BenchmarkRenditionsQ2")["ns/op"]; ok {
				m["import.renditions_q2"] = v / 1e6
			}
			return m, err
		}},
		{name: "develop", metrics: []string{"develop."}, run: func(c *benchCtx) (map[string]float64, error) {
			out, err := c.goTest(nil, "-run", "^TestLatency2048$", "-v", "./internal/develop")
			m := map[string]float64{}
			for _, l := range lines(out) {
				if r := reOpen.FindStringSubmatch(l); r != nil {
					if v, ok := ms(r[1]); ok {
						m["develop.open_first_frame"] = v
					}
				}
				if r := reSlider.FindStringSubmatch(l); r != nil {
					if v, ok := ms(r[1]); ok {
						m["develop.slider_render"] = v
					}
					if v, ok := ms(r[4]); ok {
						m["develop.slider_http"] = v
					}
				}
			}
			return m, err
		}},
		{name: "catalog", metrics: []string{"catalog."}, run: func(c *benchCtx) (map[string]float64, error) {
			// The test asserts nothing here (slack 1000): the gate compares the numbers.
			out, err := c.goTest(map[string]string{"OKPHOTOS_PERF_SLACK": "1000"}, "-run", "^TestCatalogPerf100k$", "-v", "./internal/catalog")
			m := map[string]float64{}
			for _, l := range lines(out) {
				r := reCatRow.FindStringSubmatch(strings.TrimSpace(l))
				if r == nil || r[1] == "query" {
					continue
				}
				q := r[1]
				for i, name := range map[int]string{2: "catalog.page_p50", 4: "catalog.page2_p50", 5: "catalog.facets_p50"} {
					if v, ok := ms(r[i]); ok {
						m[name+"|"+q] = v
					}
				}
			}
			if len(m) == 0 && err == nil {
				err = fmt.Errorf("no query table in the output")
			}
			return m, err
		}},
		{name: "api", metrics: []string{"api."}, run: func(c *benchCtx) (map[string]float64, error) {
			out, err := c.goTest(nil, "-run", "^$", "-bench", "^BenchmarkLatency100k$", "-benchtime", "1x", "./internal/server/libraryapi")
			bm := benchMetrics(out, "BenchmarkLatency100k")
			m := map[string]float64{}
			for unit, metric := range map[string]string{"page-p50-ms": "api.page_p50", "facets-p50-ms": "api.facets_p50",
				"marks-p50-ms": "api.marks_p50", "deep-page-p50-ms": "api.deep_page_p50", "ids-p50-ms": "api.ids_p50",
				"marks-1000-p50-ms": "api.marks_1000_p50", "status-p50-ms": "api.status_p50"} {
				if v, ok := bm[unit]; ok {
					m[metric] = v
				}
			}
			return m, err
		}},
		{name: "backup", metrics: []string{"backup."}, run: func(c *benchCtx) (map[string]float64, error) {
			out, err := c.goTest(map[string]string{"OKPHOTOS_BACKUP_PERF": "1"}, "-run", "^TestBackupPerf100k$", "-v", "./internal/backup")
			m := map[string]float64{}
			for _, l := range lines(out) {
				if r := reBackupRun.FindStringSubmatch(l); r != nil {
					if v, ok := ms(r[1]); ok {
						m["backup.run_100k"] = v
					}
				}
				if r := reRestore.FindStringSubmatch(l); r != nil {
					if v, ok := ms(r[1]); ok {
						m["backup.restore_100k"] = v
					}
				}
			}
			return m, err
		}},
	}
}

// collect adds one repetition's values to the budgets. Per-part metrics keep the best per
// part across repetitions (stored per part), resolved by finish.
type collector struct {
	parts map[string]map[string][]float64 // metric → part → samples
	plain map[string][]float64
}

func (c *collector) add(m map[string]float64) {
	for k, v := range m {
		if name, part, ok := strings.Cut(k, "|"); ok {
			if c.parts[name] == nil {
				c.parts[name] = map[string][]float64{}
			}
			c.parts[name][part] = append(c.parts[name][part], v)
		} else {
			c.plain[k] = append(c.plain[k], v)
		}
	}
}

// value is the compared number: the best (lowest) repetition; for per-part metrics the worst
// part of the per-part bests. worstRep is the same over the worst repetitions (for the spread),
// and part names the worst part.
func (c *collector) value(metric string) (best, worstRep float64, n int, part string, ok bool) {
	if s := c.plain[metric]; len(s) > 0 {
		lo, hi := s[0], s[0]
		for _, v := range s {
			lo, hi = math.Min(lo, v), math.Max(hi, v)
		}
		return lo, hi, len(s), "", true
	}
	ps := c.parts[metric]
	if len(ps) == 0 {
		return 0, 0, 0, "", false
	}
	best, worstRep = -1, -1
	for p, s := range ps {
		lo, hi := s[0], s[0]
		for _, v := range s {
			lo, hi = math.Min(lo, v), math.Max(hi, v)
		}
		if lo > best {
			best, part, n = lo, p, len(s)
		}
		worstRep = math.Max(worstRep, hi)
	}
	return best, worstRep, n, part, true
}

func benchMain() int {
	root := repoRoot()
	logs := logDir(root)
	budgets := readBudgets(filepath.Join(root, "tests", "bench", "budgets.txt"))
	reps := envInt("BENCH_REPS", 3)
	retries := envInt("BENCH_RETRY", 2)
	only := map[string]bool{}
	for _, p := range strings.Split(envStr("BENCH_ONLY", ""), ",") {
		if p = strings.TrimSpace(p); p != "" {
			only[p] = true
		}
	}
	sc := newScratch("bench", envBytes("GATE_MIN_FREE", 4<<30), envBytes("GATE_MAX_SCRATCH", 8<<30))
	sc.watch(func() {
		fmt.Fprintln(os.Stderr, "bench-gate: scratch over its limit; the numbers of this run are suspect")
	})
	ctx := &benchCtx{root: root, scratch: sc.dir, core: strings.Fields(envStr("CORE_BENCH_BIN", ""))}
	for i, p := range ctx.core {
		if !filepath.IsAbs(p) {
			ctx.core[i] = filepath.Join(root, p)
		}
	}
	logPath := filepath.Join(logs, "bench-gate.log")
	logf, err := os.Create(logPath)
	if err != nil {
		fatalf("%v", err)
	}
	defer logf.Close()

	col := &collector{parts: map[string]map[string][]float64{}, plain: map[string][]float64{}}
	probeErr := map[string]error{}
	byMetric := map[string]*probe{}
	all := probes()
	for i := range all {
		for _, b := range budgets {
			for _, pre := range all[i].metrics {
				if strings.HasPrefix(b.Metric, pre) {
					byMetric[b.Metric] = &all[i]
				}
			}
		}
	}
	runProbe := func(p *probe, rep int) {
		t0 := time.Now()
		load := loadAvg()
		m, err := p.run(ctx)
		fmt.Fprintf(logf, "== %s rep %d (load %s): %v, err %v\n%v\n", p.name, rep, load, time.Since(t0).Round(time.Millisecond), err, m)
		var short []string
		keys := make([]string, 0, len(m))
		for k := range m {
			if !strings.Contains(k, "|") {
				keys = append(keys, k)
			}
		}
		sort.Strings(keys)
		for _, k := range keys {
			short = append(short, strings.SplitN(k, ".", 2)[1]+" "+num(m[k]))
		}
		if len(keys) == 0 && len(m) > 0 {
			short = append(short, fmt.Sprintf("%d per-query values", len(m)))
		}
		status := "ok"
		if err != nil {
			status = "ERROR: " + err.Error()
			probeErr[p.name] = err
		}
		fmt.Printf("  %-8s rep %d/%d  %7s  load %-5s %s  %s\n", p.name, rep, reps, fmtDur(time.Since(t0)), load, status, strings.Join(short, ", "))
		col.add(m)
	}
	start := time.Now()
	fmt.Printf("bench-gate: %d budgets from tests/bench/budgets.txt, %d repetitions per probe (BENCH_REPS), %d CPUs\n", len(budgets), reps, numCPU())
	for i := range all {
		p := &all[i]
		if len(only) > 0 && !only[p.name] {
			continue
		}
		for rep := 1; rep <= reps; rep++ {
			runProbe(p, rep)
		}
	}
	// An enforced budget over its target is measured again before it counts.
	for round := 1; round <= retries; round++ {
		again := map[*probe]bool{}
		for _, b := range budgets {
			v, _, _, _, ok := col.value(b.Metric)
			if b.Status == "enforced" && ok && v > b.Target && byMetric[b.Metric] != nil {
				again[byMetric[b.Metric]] = true
			}
		}
		if len(again) == 0 {
			break
		}
		for p := range again {
			fmt.Printf("  %-8s over an enforced budget: measuring again (retry %d of %d)\n", p.name, round, retries)
			runProbe(p, reps+round)
		}
	}

	// ---- the table ----
	fmt.Printf("\n==== bench-gate (best of the repetitions; spread = worst / best) ====\n")
	fmt.Printf("%-28s %9s %10s %7s  %-30s %s\n", "metric", "target", "current", "spread", "status", "what")
	var regressions, missing, nowMeet []string
	for _, b := range budgets {
		v, worst, n, part, ok := col.value(b.Metric)
		target := "-"
		if !math.IsNaN(b.Target) {
			target = fmt.Sprintf("%g %s", b.Target, b.Unit)
		}
		cur, spread := "-", ""
		if ok {
			cur = num(v) + " " + b.Unit
			if v > 0 && n > 1 {
				spread = fmt.Sprintf("%.2fx", worst/v)
			}
		}
		var st string
		switch {
		case !ok:
			switch {
			case b.Status == "enforced" && (len(only) == 0 || (byMetric[b.Metric] != nil && only[byMetric[b.Metric].name])):
				st = "MISSING"
				missing = append(missing, b.Metric)
			case b.Status == "expected-fail":
				st = "not measured (until " + b.Until + ")"
			default:
				st = "not measured"
			}
		case b.Status == "enforced" && v <= b.Target:
			st = "ok (enforced)"
		case b.Status == "enforced":
			st = "REGRESSION"
			regressions = append(regressions, fmt.Sprintf("%s: %s %s over the %g %s budget (best of %d)", b.Metric, num(v), b.Unit, b.Target, b.Unit, n))
		case b.Status == "expected-fail" && v > b.Target:
			st = "over, expected until " + b.Until
		case b.Status == "expected-fail":
			st = "MEETS TARGET: enforce it"
			nowMeet = append(nowMeet, b.Metric)
		default:
			st = "report"
		}
		what := b.What
		if part != "" {
			what += " [" + part + "]"
		}
		fmt.Printf("%-28s %9s %10s %7s  %-30s %s\n", b.Metric, target, cur, spread, st, what)
	}
	fmt.Printf("\ntime %s; machine load now %s; log %s\n", fmtDur(time.Since(start)), loadAvg(), logPath)
	for name, err := range probeErr {
		fmt.Printf("probe %s had an error: %v\n", name, err)
	}
	if len(nowMeet) > 0 {
		fmt.Printf("now within target (change their status to enforced in tests/bench/budgets.txt): %s\n", strings.Join(nowMeet, ", "))
	}
	if len(regressions)+len(missing) > 0 {
		fmt.Printf("\nbench-gate: FAILED\n")
		for _, r := range regressions {
			fmt.Printf("  - regression: %s\n", r)
		}
		for _, m := range missing {
			fmt.Printf("  - %s is enforced but was not measured (its probe failed; see the log)\n", m)
		}
		return 1
	}
	fmt.Printf("\nbench-gate: PASSED (every enforced budget met; expected-fail rows are reported only)\n")
	return 0
}

// num prints a measurement with three significant digits, without exponents.
func num(v float64) string {
	switch {
	case v >= 100:
		return strconv.FormatFloat(v, 'f', 0, 64)
	case v >= 10:
		return strconv.FormatFloat(v, 'f', 1, 64)
	case v >= 1:
		return strconv.FormatFloat(v, 'f', 2, 64)
	default:
		return strconv.FormatFloat(v, 'g', 3, 64)
	}
}

func numCPU() int {
	n := 0
	if f, err := os.Open("/proc/cpuinfo"); err == nil {
		defer f.Close()
		sc := bufio.NewScanner(f)
		for sc.Scan() {
			if strings.HasPrefix(sc.Text(), "processor") {
				n++
			}
		}
	}
	if n == 0 {
		return -1
	}
	return n
}
