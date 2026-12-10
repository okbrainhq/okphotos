package main

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"okphotos/tools/corpus/census"
	"okphotos/tools/corpus/manifest"
	"okphotos/tools/corpus/mountcheck"
	"okphotos/tools/corpus/pick"
)

// copyIn copies src (on the read-only drive) to dst through a temporary file
// in dst's directory, returning the SHA-256 and size. The source is opened
// read-only and read once, front to back.
func copyIn(src, dst string) (string, int64, error) {
	in, err := os.OpenFile(src, os.O_RDONLY, 0)
	if err != nil {
		return "", 0, err
	}
	defer in.Close()
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return "", 0, err
	}
	tmp, err := os.CreateTemp(filepath.Dir(dst), "."+filepath.Base(dst)+".part-*")
	if err != nil {
		return "", 0, err
	}
	defer os.Remove(tmp.Name())
	h := sha256.New()
	n, err := io.CopyBuffer(io.MultiWriter(tmp, h), in, make([]byte, 4<<20))
	if err == nil {
		err = tmp.Sync()
	}
	if cerr := tmp.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return "", 0, err
	}
	if st, err := in.Stat(); err == nil && st.Size() != n {
		return "", 0, fmt.Errorf("short copy: %d of %d bytes", n, st.Size())
	}
	if err := os.Rename(tmp.Name(), dst); err != nil {
		return "", 0, err
	}
	return hex.EncodeToString(h.Sum(nil)), n, nil
}

func oracleRunner(bin string) manifest.RunOracle {
	return func(p string) ([]byte, error) {
		cmd := exec.Command(bin, p)
		cmd.Stderr = os.Stderr
		return cmd.Output()
	}
}

// runOracle runs the oracle on the sample's file, writes "<file>.libraw.json"
// beside it and copies the CFA hashes into the sample.
func runOracle(dir, bin string, s *manifest.Sample) (string, error) {
	p := filepath.Join(dir, filepath.FromSlash(s.File))
	out, err := oracleRunner(bin)(p)
	if err != nil {
		return "", err
	}
	o, err := manifest.ParseOracle(out)
	if err != nil {
		return "", err
	}
	s.OracleFile = s.File + ".libraw.json"
	if err := os.WriteFile(filepath.Join(dir, filepath.FromSlash(s.OracleFile)), out, 0o644); err != nil {
		return "", err
	}
	s.CFASHA256, s.CFAActiveSHA256 = "", ""
	if o.CFA != nil {
		s.CFASHA256, s.CFAActiveSHA256 = o.CFA.SHA256Full, o.CFA.SHA256Active
	}
	ok := o.OpenStatus == 0 && o.UnpackStatus != nil && *o.UnpackStatus == 0 && o.CFA != nil
	s.Decodable = &ok
	return o.LibRaw, nil
}

// localHeader runs the census on the local copy of a sample.
func localHeader(dir string, s *manifest.Sample) {
	r := census.ScanFile(filepath.Join(dir, filepath.FromSlash(s.File)), s.File, false)
	s.Header = &r
	if s.Kind == "" {
		s.Kind = r.Kind
	}
	if s.Model == "" {
		s.Model = r.Model
	}
	if s.Body == "" && s.Kind == "raw" {
		s.Body = pick.BodyOf(&r)
	}
	if s.Damaged == "" && (r.Damaged == "empty" || r.Damaged == "truncated") {
		s.Damaged = r.Damaged
	}
}

// probeSamples lists the files that were in probe/ before WP-S0.
func probeSamples(dir string) ([]manifest.Sample, error) {
	var out []manifest.Sample
	root := filepath.Join(dir, "probe")
	err := filepath.WalkDir(root, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			if errors.Is(err, fs.ErrNotExist) {
				return filepath.SkipDir
			}
			return err
		}
		if d.IsDir() || strings.HasPrefix(d.Name(), ".") || strings.HasSuffix(d.Name(), ".libraw.json") {
			return nil
		}
		if census.KindOf(d.Name()) != "raw" {
			return nil
		}
		rel, _ := filepath.Rel(dir, p)
		rel = filepath.ToSlash(rel)
		sum, n, err := manifest.HashFile(p)
		if err != nil {
			return err
		}
		out = append(out, manifest.Sample{File: rel, Size: n, SHA256: sum, Kind: "raw", Roles: []string{"probe"}})
		return nil
	})
	sort.Slice(out, func(i, j int) bool { return out[i].File < out[j].File })
	return out, err
}

func cmdPick(args []string) error {
	fs := flag.NewFlagSet("pick", flag.ExitOnError)
	drive := fs.String("drive", driveDefault(), "drive mount point (must be mounted ro)")
	samples := fs.String("samples", samplesDefault(), "sample set directory (outside git)")
	in := fs.String("census", "", "census file (default SAMPLES/census/census.jsonl)")
	oracle := fs.String("oracle", "", "okcorpus-oracle binary")
	mounts := fs.String("mounts", "", "mount table file (default: the system's)")
	dry := fs.Bool("n", false, "dry run: print the counts that would be picked")
	fs.Parse(args)
	if *in == "" {
		*in = filepath.Join(*samples, "census", "census.jsonl")
	}
	if *oracle == "" && !*dry {
		return errors.New("-oracle is required")
	}
	if _, err := requireDrive(*drive, *mounts); err != nil {
		return err
	}
	if err := privateOut(*samples, *drive); err != nil {
		return err
	}
	recs, err := readCensus(*in)
	if err != nil {
		return err
	}
	choices := pick.Choose(recs, pick.DefaultPlan())
	roles := map[string]int{}
	var bytes int64
	for _, c := range choices {
		for _, r := range c.Roles {
			roles[r]++
		}
		bytes += c.Record.Size
	}
	fmt.Fprintf(os.Stderr, "%d files, %.2f GB to copy; roles %v\n", len(choices), float64(bytes)/1e9, roles)
	if *dry {
		return nil
	}

	root, _ := mountcheck.Resolve(*drive)
	probes, err := probeSamples(*samples)
	if err != nil {
		return err
	}
	byHash := map[string]int{}
	for i := range probes {
		probes[i].ID = "probe-" + fmt.Sprint(i+1)
		byHash[probes[i].SHA256] = i
	}
	var picked []manifest.Sample
	for i, c := range choices {
		// Re-check the mount before every read of the drive.
		if _, err := requireDrive(*drive, *mounts); err != nil {
			return err
		}
		ext := path.Ext(c.Record.Path)
		rel := path.Join("set", c.Group, c.ID+ext)
		dst := filepath.Join(*samples, filepath.FromSlash(rel))
		var sum string
		var n int64
		if st, err := os.Stat(dst); err == nil && st.Size() == c.Record.Size {
			sum, n, err = manifest.HashFile(dst) // already copied by an earlier run
			if err != nil {
				return err
			}
		} else {
			sum, n, err = copyIn(filepath.Join(root, filepath.FromSlash(c.Record.Path)), dst)
			if err != nil {
				return fmt.Errorf("copying sample %s: %w", c.ID, err)
			}
		}
		fmt.Fprintf(os.Stderr, "\r%d/%d", i+1, len(choices))
		if j, ok := byHash[sum]; ok && n > 0 {
			// Same bytes as a probe file: keep the probe copy only.
			os.Remove(dst)
			probes[j].Roles = append(probes[j].Roles, c.Roles...)
			probes[j].Source = c.Record.Path
			continue
		}
		s := manifest.Sample{ID: c.ID, File: rel, Size: n, SHA256: sum, Kind: c.Record.Kind,
			Model: c.Record.Model, Roles: c.Roles, Source: c.Record.Path}
		if c.Record.Kind == "raw" {
			s.Body = pick.BodyOf(c.Record)
		}
		if c.Record.Damaged == "empty" || c.Record.Damaged == "truncated" {
			s.Damaged = c.Record.Damaged
		}
		if c.PairOf != "" {
			s.Pair = "pair:" + c.PairOf
		}
		picked = append(picked, s)
	}
	fmt.Fprintln(os.Stderr)
	// Resolve pair references to the other file.
	resolvePairs(picked)

	all := append(probes, picked...)
	m := &manifest.Manifest{Format: manifest.Format, Created: time.Now().UTC().Format(time.RFC3339),
		Generator: "okcorpus pick", Oracle: manifest.Oracle{Tool: "okcorpus-oracle/1"}}
	for i := range all {
		s := &all[i]
		localHeader(*samples, s)
		if s.Kind == "raw" && s.Size > 0 {
			v, err := runOracle(*samples, *oracle, s)
			if err != nil {
				return fmt.Errorf("oracle on sample %s: %w", s.ID, err)
			}
			m.Oracle.LibRawVersion = v
		}
	}
	m.Samples = all
	if err := writeJSON(filepath.Join(*samples, "manifest.json"), m); err != nil {
		return err
	}
	if _, err := requireDrive(*drive, *mounts); err != nil {
		return err
	}
	return printVerify(*samples, m, nil)
}

// resolvePairs replaces "pair:<id>" markers with the file of the other half.
func resolvePairs(ss []manifest.Sample) {
	files := map[string][]int{}
	for i, s := range ss {
		if strings.HasPrefix(s.Pair, "pair:") {
			files[s.Pair] = append(files[s.Pair], i)
		}
	}
	for _, idx := range files {
		if len(idx) != 2 {
			for _, i := range idx {
				ss[i].Pair = ""
			}
			continue
		}
		a, b := idx[0], idx[1]
		ss[a].Pair, ss[b].Pair = ss[b].File, ss[a].File
	}
}

func cmdOracle(args []string) error {
	fs := flag.NewFlagSet("oracle", flag.ExitOnError)
	samples := fs.String("samples", samplesDefault(), "sample set directory")
	oracle := fs.String("oracle", "", "okcorpus-oracle binary")
	fs.Parse(args)
	if *oracle == "" {
		return errors.New("-oracle is required")
	}
	mp := filepath.Join(*samples, "manifest.json")
	m, err := manifest.Load(mp)
	if err != nil {
		return err
	}
	for i := range m.Samples {
		s := &m.Samples[i]
		if s.Kind == "raw" && s.Size > 0 {
			v, err := runOracle(*samples, *oracle, s)
			if err != nil {
				return fmt.Errorf("sample %s: %w", s.ID, err)
			}
			m.Oracle.LibRawVersion = v
		}
	}
	if err := writeJSON(mp, m); err != nil {
		return err
	}
	return printVerify(*samples, m, nil)
}

func printVerify(dir string, m *manifest.Manifest, run manifest.RunOracle) error {
	r := manifest.Verify(dir, m, run)
	fmt.Printf("samples: %d files, %.2f GB\n", r.Samples, float64(r.Bytes)/1e9)
	keys := func(mm map[string]int) string {
		var ks []string
		for k := range mm {
			ks = append(ks, k)
		}
		sort.Strings(ks)
		var s []string
		for _, k := range ks {
			s = append(s, fmt.Sprintf("%s=%d", k, mm[k]))
		}
		return strings.Join(s, " ")
	}
	fmt.Printf("kinds:  %s\nbodies: %s\nroles:  %s\n", keys(r.ByKind), keys(r.ByBody), keys(r.ByRole))
	if len(r.Unlisted) > 0 {
		fmt.Printf("warning: %d files under set/ or probe/ are not in the manifest\n", len(r.Unlisted))
	}
	for _, p := range r.Problems {
		fmt.Println("PROBLEM:", p)
	}
	if len(r.Problems) > 0 {
		return fmt.Errorf("%d problems", len(r.Problems))
	}
	fmt.Println("ok")
	return nil
}

func cmdVerify(args []string) error {
	fs := flag.NewFlagSet("verify", flag.ExitOnError)
	samples := fs.String("samples", samplesDefault(), "sample set directory")
	oracle := fs.String("oracle", "", "okcorpus-oracle binary: also re-run LibRaw and compare CFA hashes")
	fs.Parse(args)
	m, err := manifest.Load(filepath.Join(*samples, "manifest.json"))
	if err != nil {
		return err
	}
	var run manifest.RunOracle
	if *oracle != "" {
		run = oracleRunner(*oracle)
	}
	return printVerify(*samples, m, run)
}
