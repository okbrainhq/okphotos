package server

import (
	"os"

	"okphotos/internal/server/config"
)

// TempInfo describes the effective temporary var storage location and its precedence.
type TempInfo struct {
	EffectivePath   string  `json:"effective_path"`
	ConfiguredPath  *string `json:"configured_path"`
	DefaultPath     string  `json:"default_path"`
	Source          string  `json:"source"` // cli, env, config, default
	OverrideEnv     string  `json:"override_env"`
	OverrideFlag    string  `json:"override_flag"`
	Overridden      bool    `json:"overridden"`
	RestartRequired bool    `json:"restart_required"`
	Writable        bool    `json:"writable"`
	FallbackReason  *string `json:"fallback_reason"`
}

// TempDir returns the currently effective temporary var directory for runtime staging files.
func (s *Server) TempDir() string {
	s.tempMu.RLock()
	p := s.tempInfo.EffectivePath
	s.tempMu.RUnlock()
	if p != "" {
		return p
	}
	return config.DefaultTempDir(s.cfg.CacheDir)
}

// TempInfo returns a snapshot of the effective temporary var storage state.
func (s *Server) TempInfo() TempInfo {
	s.tempMu.RLock()
	info := s.tempInfo
	s.tempMu.RUnlock()
	if info.ConfiguredPath != nil {
		v := *info.ConfiguredPath
		info.ConfiguredPath = &v
	}
	if info.FallbackReason != nil {
		v := *info.FallbackReason
		info.FallbackReason = &v
	}
	return info
}

// RefreshTempDir resolves the effective runtime temporary var directory according to precedence:
// CLI flag (--temp) > environment variable (OKPHOTOS_TEMP) > saved config.json temp_dir > default
// (CACHE/tmp). If a saved config.json temp_dir is currently unavailable or unwritable, the daemon
// falls back safely to the default directory and reports FallbackReason.
func (s *Server) RefreshTempDir() TempInfo {
	defaultPath := config.DefaultTempDir(s.cfg.CacheDir)
	f := s.settings.Get()
	var configured *string
	if f.TempDir != nil {
		v := *f.TempDir
		configured = &v
	}
	info := TempInfo{
		ConfiguredPath: configured,
		DefaultPath:    defaultPath,
		OverrideEnv:    config.EnvTempDir,
		OverrideFlag:   "--temp",
	}
	if s.cfg.TempDir != "" {
		src := s.cfg.TempSource
		if src == "" {
			src = "cli"
		}
		info.EffectivePath = s.cfg.TempDir
		info.Source = src
		info.Overridden = true
		want := defaultPath
		if configured != nil {
			want = *configured
		}
		info.RestartRequired = want != info.EffectivePath
		info.Writable = config.CheckTempDir(info.EffectivePath) == nil
	} else if configured != nil {
		if err := config.CheckTempDir(*configured); err == nil {
			info.EffectivePath = *configured
			info.Source = "config"
			info.Writable = true
		} else {
			_ = os.MkdirAll(defaultPath, 0o700)
			reason := err.Error()
			info.EffectivePath = defaultPath
			info.Source = "default"
			info.Writable = config.CheckTempDir(defaultPath) == nil
			info.FallbackReason = &reason
			s.log.Printf("temp var storage %s unavailable (%v); falling back to %s", *configured, err, defaultPath)
		}
	} else {
		_ = os.MkdirAll(defaultPath, 0o700)
		info.EffectivePath = defaultPath
		info.Source = "default"
		info.Writable = config.CheckTempDir(defaultPath) == nil
	}
	s.tempMu.Lock()
	s.tempInfo = info
	s.tempMu.Unlock()
	return s.TempInfo()
}
