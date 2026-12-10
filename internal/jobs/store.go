package jobs

import (
	"bufio"
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
)

// On-disk layout under STATE/jobs (docs/STORAGE.md 4):
//
//	<id>.json   the job record: {"seq": N, "job": Job, "log_lines": N}, replaced atomically
//	<id>.log    the job's log, one JSON LogLine per line, appended
//
// The record is written on every state change and at most every 5 seconds during progress.

type record struct {
	Seq      int64 `json:"seq"`
	Job      Job   `json:"job"`
	LogLines int   `json:"log_lines"`
}

var idPattern = regexp.MustCompile(`^[A-Za-z0-9_-]{1,64}$`)

// ValidID reports whether s has the form of a job id (docs/API.md 1.6).
func ValidID(s string) bool { return idPattern.MatchString(s) }

type store struct {
	dir  string
	logf func(string, ...any)
}

func openStore(dir string, logf func(string, ...any)) (*store, error) {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("jobs: %w", err)
	}
	return &store{dir: dir, logf: logf}, nil
}

func (s *store) loadAll() ([]record, error) {
	ents, err := os.ReadDir(s.dir)
	if err != nil {
		return nil, fmt.Errorf("jobs: %w", err)
	}
	var out []record
	for _, de := range ents {
		name := de.Name()
		id, ok := strings.CutSuffix(name, ".json")
		if !ok || de.IsDir() || !ValidID(id) {
			continue
		}
		raw, err := os.ReadFile(filepath.Join(s.dir, name))
		if err != nil {
			s.logf("jobs: skipping %s: %v", name, err)
			continue
		}
		var r record
		if err := json.Unmarshal(raw, &r); err != nil || r.Job.ID != id || r.Seq <= 0 || !r.Job.Kind.Valid() {
			s.logf("jobs: skipping unreadable job record %s", filepath.Join(s.dir, name))
			continue
		}
		out = append(out, r)
	}
	return out, nil
}

func (s *store) save(r record) error {
	data, err := json.Marshal(r)
	if err != nil {
		return err
	}
	return atomicWrite(filepath.Join(s.dir, r.Job.ID+".json"), data)
}

func (s *store) appendLog(id string, line LogLine) error {
	b, err := json.Marshal(line)
	if err != nil {
		return err
	}
	f, err := os.OpenFile(filepath.Join(s.dir, id+".log"), os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o600)
	if err != nil {
		return err
	}
	_, werr := f.Write(append(b, '\n'))
	if cerr := f.Close(); werr == nil {
		werr = cerr
	}
	return werr
}

// readLog returns lines [start, end) of a job's log. A log shorter than recorded (lines lost in
// a crash) returns what is there.
func (s *store) readLog(id string, start, end int) ([]LogLine, error) {
	f, err := os.Open(filepath.Join(s.dir, id+".log"))
	if os.IsNotExist(err) {
		return []LogLine{}, nil
	}
	if err != nil {
		return nil, err
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 64<<10), 16<<20)
	out := []LogLine{}
	for i := 0; i < end && sc.Scan(); i++ {
		if i < start {
			continue
		}
		var l LogLine
		if err := json.Unmarshal(bytes.TrimSpace(sc.Bytes()), &l); err != nil {
			l = LogLine{Level: LevelWarn, Msg: "(unreadable log line)"}
		}
		out = append(out, l)
	}
	return out, sc.Err()
}

// countLog returns the number of complete lines in a job's log.
func (s *store) countLog(id string) (int, error) {
	raw, err := os.ReadFile(filepath.Join(s.dir, id+".log"))
	if os.IsNotExist(err) {
		return 0, nil
	}
	if err != nil {
		return 0, err
	}
	return bytes.Count(raw, []byte{'\n'}), nil
}

func (s *store) remove(id string) {
	for _, ext := range []string{".json", ".log"} {
		if err := os.Remove(filepath.Join(s.dir, id+ext)); err != nil && !os.IsNotExist(err) {
			s.logf("jobs: %v", err)
		}
	}
}

// removeOrphans deletes logs without a record and temporary files left by a crash.
func (s *store) removeOrphans(known map[string]bool) {
	ents, err := os.ReadDir(s.dir)
	if err != nil {
		return
	}
	for _, de := range ents {
		name := de.Name()
		id, isLog := strings.CutSuffix(name, ".log")
		if strings.Contains(name, ".tmp-") || (isLog && !known[id]) {
			_ = os.Remove(filepath.Join(s.dir, name))
		}
	}
}

// atomicWrite replaces path with data: temporary file in the same directory, fsync, rename.
func atomicWrite(path string, data []byte) error {
	f, err := os.CreateTemp(filepath.Dir(path), filepath.Base(path)+".tmp-*")
	if err != nil {
		return err
	}
	tmp := f.Name()
	_, err = f.Write(data)
	if err == nil {
		err = f.Sync()
	}
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err == nil {
		err = os.Rename(tmp, path)
	}
	if err != nil {
		_ = os.Remove(tmp)
	}
	return err
}
