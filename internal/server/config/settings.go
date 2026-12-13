package config

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"regexp"
	"sort"
)

// Settings is the settings object of docs/API.md section 10, with the same JSON names.
type Settings struct {
	Apply            ApplySettings      `json:"apply"`
	AutoDemote       bool               `json:"auto_demote"`
	Verify           string             `json:"verify"`
	TransfersPerRoot int                `json:"transfers_per_root"`
	WatchdogSeconds  int                `json:"watchdog_seconds"`
	Cache            CacheSettings      `json:"cache"`
	Backup           BackupSettings     `json:"backup"`
	DeepVerify       DeepVerifySettings `json:"deep_verify"`
}

// ApplySettings is `apply`.
type ApplySettings struct {
	Policy      string `json:"policy"` // manual, scheduled, idle
	At          string `json:"at"`     // HH:MM local time
	IdleMinutes int    `json:"idle_minutes"`
}

// CacheSettings is `cache`.
type CacheSettings struct {
	OriginalsCapBytes int64 `json:"originals_cap_bytes"`
	PreviewsCapBytes  int64 `json:"previews_cap_bytes"`
	EmbeddedCapBytes  int64 `json:"embedded_cap_bytes"`
	ProxiesCapBytes   int64 `json:"proxies_cap_bytes"`
	InboxMinFreeBytes int64 `json:"inbox_min_free_bytes"`
}

// BackupSettings is `backup`.
type BackupSettings struct {
	Schedule  BackupSchedule  `json:"schedule"`
	Retention BackupRetention `json:"retention"`
}

// BackupSchedule is `backup.schedule`.
type BackupSchedule struct {
	Mode            string `json:"mode"` // daily, interval, off
	At              string `json:"at"`
	IntervalMinutes *int   `json:"interval_minutes"`
	AfterApply      bool   `json:"after_apply"`
}

// BackupRetention is `backup.retention`.
type BackupRetention struct {
	Daily   int `json:"daily"`
	Weekly  int `json:"weekly"`
	Monthly int `json:"monthly"`
}

// DeepVerifySettings is `deep_verify`.
type DeepVerifySettings struct {
	Mode         string `json:"mode"` // off, nightly
	At           string `json:"at"`
	SliceMinutes int    `json:"slice_minutes"`
}

// Sizes used by the defaults and limits.
const (
	GB  = 1000 * 1000 * 1000
	GiB = 1 << 30
)

// DefaultOriginalsCap is the default originals cache cap: 0 (on-demand only), so originals stay
// on the storage roots (e.g. WebDAV) and are fetched only while pinned in Develop, export or
// tier moves, then deleted when released.
const DefaultOriginalsCap = 0

// OriginalsCapFor returns the default originals cap for a new library given freeBytes of CACHE.
// Originals default to on-demand only (0) so local SSD usage stays minimal.
func OriginalsCapFor(_ int64) int64 {
	return DefaultOriginalsCap
}

// inboxReserve leaves a quarter of the initially available space free, with
// the same safety floor as a manually configured reserve and a 20 GB ceiling.
func inboxReserve(free int64) int64 {
	return max(GiB, min(free/4, defaultInboxReserve))
}

const defaultInboxReserve = 20 * GB

// DefaultSettings returns the defaults of docs/API.md section 10.
func DefaultSettings() Settings {
	return Settings{
		Apply:            ApplySettings{Policy: "manual", At: "02:00", IdleMinutes: 15},
		AutoDemote:       false,
		Verify:           "hash",
		TransfersPerRoot: 2,
		WatchdogSeconds:  30,
		Cache: CacheSettings{
			OriginalsCapBytes: DefaultOriginalsCap,
			PreviewsCapBytes:  1 * GB,
			EmbeddedCapBytes:  0,
			ProxiesCapBytes:   1 * GB,
			InboxMinFreeBytes: defaultInboxReserve,
		},
		Backup: BackupSettings{
			Schedule:  BackupSchedule{Mode: "daily", At: "03:00"},
			Retention: BackupRetention{Daily: 7, Weekly: 4, Monthly: 12},
		},
		DeepVerify: DeepVerifySettings{Mode: "off", At: "01:00", SliceMinutes: 60},
	}
}

var hhmm = regexp.MustCompile(`^([01][0-9]|2[0-3]):[0-5][0-9]$`)

// Validate checks every value against the table of docs/API.md section 10. The error is a
// *FieldError with the dotted key.
func (s Settings) Validate() error {
	bad := func(param, format string, args ...any) error {
		return &FieldError{Param: param, Message: param + " " + fmt.Sprintf(format, args...)}
	}
	oneOf := func(param, v string, allowed ...string) error {
		for _, a := range allowed {
			if v == a {
				return nil
			}
		}
		return bad(param, "must be one of %v", allowed)
	}
	intRange := func(param string, v, lo, hi int) error {
		if v < lo || v > hi {
			return bad(param, "must be from %d to %d", lo, hi)
		}
		return nil
	}
	clock := func(param, v string) error {
		if !hhmm.MatchString(v) {
			return bad(param, "must be a time of day as HH:MM")
		}
		return nil
	}
	minBytes := func(param string, v int64) error {
		if v < GiB {
			return bad(param, "must be at least 1 GiB (%d bytes)", int64(GiB))
		}
		return nil
	}
	nonNegBytes := func(param string, v int64) error {
		if v < 0 {
			return bad(param, "must be 0 or more")
		}
		return nil
	}
	checks := []error{
		oneOf("apply.policy", s.Apply.Policy, "manual", "scheduled", "idle"),
		clock("apply.at", s.Apply.At),
		intRange("apply.idle_minutes", s.Apply.IdleMinutes, 1, 1440),
		oneOf("verify", s.Verify, "hash", "size"),
		intRange("transfers_per_root", s.TransfersPerRoot, 1, 8),
		intRange("watchdog_seconds", s.WatchdogSeconds, 5, 600),
		nonNegBytes("cache.originals_cap_bytes", s.Cache.OriginalsCapBytes),
		nonNegBytes("cache.previews_cap_bytes", s.Cache.PreviewsCapBytes),
		nonNegBytes("cache.embedded_cap_bytes", s.Cache.EmbeddedCapBytes),
		nonNegBytes("cache.proxies_cap_bytes", s.Cache.ProxiesCapBytes),
		minBytes("cache.inbox_min_free_bytes", s.Cache.InboxMinFreeBytes),
		oneOf("backup.schedule.mode", s.Backup.Schedule.Mode, "daily", "interval", "off"),
		clock("backup.schedule.at", s.Backup.Schedule.At),
	}
	if iv := s.Backup.Schedule.IntervalMinutes; iv != nil {
		checks = append(checks, intRange("backup.schedule.interval_minutes", *iv, 15, 10080))
	} else if s.Backup.Schedule.Mode == "interval" {
		checks = append(checks, bad("backup.schedule.interval_minutes", "is required when backup.schedule.mode is interval"))
	}
	checks = append(checks,
		intRange("backup.retention.daily", s.Backup.Retention.Daily, 1, 365),
		intRange("backup.retention.weekly", s.Backup.Retention.Weekly, 0, 520),
		intRange("backup.retention.monthly", s.Backup.Retention.Monthly, 0, 1200),
		oneOf("deep_verify.mode", s.DeepVerify.Mode, "off", "nightly"),
		clock("deep_verify.at", s.DeepVerify.At),
		intRange("deep_verify.slice_minutes", s.DeepVerify.SliceMinutes, 5, 600),
	)
	for _, err := range checks {
		if err != nil {
			return err
		}
	}
	return nil
}

// Merge applies a PUT /api/settings body to s (docs/API.md 10): objects merge recursively, any
// other value replaces. The result is validated. Errors are *FieldError with the dotted key of
// an unknown key, a wrong type or an invalid value.
func (s Settings) Merge(patch []byte) (Settings, error) {
	var p map[string]any
	dec := json.NewDecoder(bytes.NewReader(patch))
	dec.UseNumber()
	if err := dec.Decode(&p); err != nil || p == nil {
		return s, &FieldError{Message: "settings must be a JSON object"}
	}
	cur, err := json.Marshal(s)
	if err != nil {
		return s, err
	}
	var base map[string]any
	dec = json.NewDecoder(bytes.NewReader(cur))
	dec.UseNumber()
	if err := dec.Decode(&base); err != nil {
		return s, err
	}
	if err := mergeInto(base, p, ""); err != nil {
		return s, err
	}
	merged, err := json.Marshal(base)
	if err != nil {
		return s, err
	}
	var out Settings
	dec = json.NewDecoder(bytes.NewReader(merged))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&out); err != nil {
		var te *json.UnmarshalTypeError
		if errors.As(err, &te) && te.Field != "" {
			return s, &FieldError{Param: te.Field, Message: te.Field + " has the wrong type"}
		}
		return s, &FieldError{Message: "invalid settings: " + err.Error()}
	}
	if err := out.Validate(); err != nil {
		return s, err
	}
	return out, nil
}

func mergeInto(base, patch map[string]any, prefix string) error {
	keys := make([]string, 0, len(patch))
	for k := range patch {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	for _, k := range keys {
		v := patch[k]
		name := prefix + k
		bv, ok := base[k]
		if !ok {
			return &FieldError{Param: name, Message: fmt.Sprintf("unknown setting %q", name)}
		}
		if bm, isObj := bv.(map[string]any); isObj {
			pm, ok := v.(map[string]any)
			if !ok {
				return &FieldError{Param: name, Message: name + " must be an object"}
			}
			if err := mergeInto(bm, pm, name+"."); err != nil {
				return err
			}
			continue
		}
		if _, isObj := v.(map[string]any); isObj {
			return &FieldError{Param: name, Message: name + " has the wrong type"}
		}
		base[k] = v
	}
	return nil
}
