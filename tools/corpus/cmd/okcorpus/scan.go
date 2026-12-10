package main

import (
	"bufio"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"

	"okphotos/tools/corpus/census"
	"okphotos/tools/corpus/mountcheck"
)

func samplesDefault() string {
	if s := os.Getenv("OKPHOTOS_SAMPLES"); s != "" {
		return s
	}
	h, _ := os.UserHomeDir()
	return filepath.Join(h, "data", "okphotos-samples")
}

func driveDefault() string {
	if s := os.Getenv("OKPHOTOS_DRIVE"); s != "" {
		return s
	}
	return "/mnt/Arunoda002"
}

// requireDrive refuses to continue unless the drive is mounted read-only.
func requireDrive(drive, mounts string) (string, error) {
	m, err := mountcheck.Require(drive, mounts)
	if err != nil {
		return "", fmt.Errorf("refusing to read %s: %w (PLAN.md 10.1: stop and ask the owner)", drive, err)
	}
	return m.Line, nil
}

// privateOut refuses output paths inside a git work tree or on the drive:
// census and manifest data names private files and must stay out of git.
func privateOut(out, drive string) error {
	abs, err := filepath.Abs(out)
	if err != nil {
		return err
	}
	if d, err := mountcheck.Resolve(drive); err == nil {
		if abs == d || strings.HasPrefix(abs, d+"/") {
			return fmt.Errorf("output %s is on the drive", abs)
		}
	}
	for p := abs; ; p = filepath.Dir(p) {
		if _, err := os.Lstat(filepath.Join(p, ".git")); err == nil {
			return fmt.Errorf("output %s is inside the git work tree %s; private data stays outside git", abs, p)
		}
		if p == filepath.Dir(p) {
			return nil
		}
	}
}

func cmdMountcheck(args []string) error {
	fs := flag.NewFlagSet("mountcheck", flag.ExitOnError)
	drive := fs.String("drive", driveDefault(), "drive mount point")
	mounts := fs.String("mounts", "", "mount table file (default: the system's)")
	fs.Parse(args)
	line, err := requireDrive(*drive, *mounts)
	if err != nil {
		return err
	}
	fmt.Println(line)
	fmt.Println("ok: read-only")
	return nil
}

// writeAtomic writes data to path through a temporary file and a rename.
func writeAtomic(path string, write func(*bufio.Writer) error) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(filepath.Dir(path), "."+filepath.Base(path)+".tmp-*")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	w := bufio.NewWriterSize(tmp, 1<<20)
	if err := write(w); err != nil {
		tmp.Close()
		return err
	}
	if err := w.Flush(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(tmp.Name(), path)
}

func writeJSON(path string, v any) error {
	return writeAtomic(path, func(w *bufio.Writer) error {
		e := json.NewEncoder(w)
		e.SetIndent("", "  ")
		return e.Encode(v)
	})
}

func cmdScan(args []string) error {
	fs := flag.NewFlagSet("scan", flag.ExitOnError)
	drive := fs.String("drive", driveDefault(), "drive mount point (must be mounted ro)")
	out := fs.String("out", filepath.Join(samplesDefault(), "census"), "output directory (outside git)")
	mounts := fs.String("mounts", "", "mount table file (default: the system's)")
	workers := fs.Int("workers", 4, "parallel readers")
	thumbs := fs.Bool("thumbs", true, "decode the smallest preview for clipping statistics")
	fs.Parse(args)

	line, err := requireDrive(*drive, *mounts)
	if err != nil {
		return err
	}
	if err := privateOut(*out, *drive); err != nil {
		return err
	}
	fmt.Fprintf(os.Stderr, "drive mount: %s\n", line)
	root, _ := mountcheck.Resolve(*drive)
	start := time.Now()
	recs, err := census.Walk(root, census.WalkOptions{
		Workers: *workers,
		Thumbs:  *thumbs,
		Check: func() error {
			_, err := requireDrive(*drive, *mounts)
			return err
		},
		Progress: func(n int) { fmt.Fprintf(os.Stderr, "\r%d files…", n) },
	})
	fmt.Fprintln(os.Stderr)
	if err != nil {
		return err
	}
	path := filepath.Join(*out, "census.jsonl")
	err = writeAtomic(path, func(w *bufio.Writer) error {
		e := json.NewEncoder(w)
		for i := range recs {
			if err := e.Encode(&recs[i]); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		return err
	}
	if err := writeJSON(filepath.Join(*out, "summary.json"), census.Summarize(recs)); err != nil {
		return err
	}
	fmt.Fprintf(os.Stderr, "%d files in %s -> %s\n", len(recs), time.Since(start).Round(time.Second), path)
	return nil
}

func readCensus(path string) ([]census.Record, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	var out []census.Record
	d := json.NewDecoder(bufio.NewReaderSize(f, 1<<20))
	for {
		var r census.Record
		if err := d.Decode(&r); err != nil {
			if errors.Is(err, io.EOF) {
				break
			}
			return nil, err
		}
		out = append(out, r)
	}
	return out, nil
}

func cmdSummary(args []string) error {
	fs := flag.NewFlagSet("summary", flag.ExitOnError)
	in := fs.String("census", filepath.Join(samplesDefault(), "census", "census.jsonl"), "census file")
	fs.Parse(args)
	recs, err := readCensus(*in)
	if err != nil {
		return err
	}
	e := json.NewEncoder(os.Stdout)
	e.SetIndent("", "  ")
	return e.Encode(census.Summarize(recs))
}
