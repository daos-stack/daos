//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
// (C) Copyright 2025 Google LLC
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package control

import (
	"fmt"
	"os"
	"path"
	"path/filepath"

	"gopkg.in/yaml.v2"

	"github.com/daos-stack/daos/src/control/build"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/security"
)

const (
	defaultConfigFile = "daos_control.yml"
)

// Config defines the parameters used to connect to a control API server.
type Config struct {
	SystemName      string                    `yaml:"name"`
	ControlPort     int                       `yaml:"port"`
	HostList        []string                  `yaml:"hostlist"`
	TransportConfig *security.TransportConfig `yaml:"transport_config"`
	CADir           string                    `yaml:"ca_dir,omitempty"`
	Path            string                    `yaml:"-"`
}

// DefaultConfig returns a Config populated with default values. Only
// suitable for single-node configurations.
func DefaultConfig() *Config {
	localServer := fmt.Sprintf("localhost:%d", build.DefaultControlPort)
	return &Config{
		SystemName:      build.DefaultSystemName,
		ControlPort:     build.DefaultControlPort,
		HostList:        []string{localServer},
		TransportConfig: security.DefaultClientTransportConfig(),
		CADir:           security.DefaultCADir,
	}
}

// UserConfigPath returns the computed path to a per-user
// control configuration file, if it exists.
func UserConfigPath() string {
	// If we can't determine $HOME it's weird but not fatal.
	userHome, _ := os.UserHomeDir()
	return path.Join(userHome, "."+defaultConfigFile)
}

// LoadConfig attempts to load a configuration by one of the following:
// 1. If the supplied path is a non-empty string, use it.
// Otherwise,
// 2. Try to load the config from the current user's home directory.
// 3. Finally, try to load the config from the system location.
func LoadConfig(cfgPath string) (*Config, error) {
	if cfgPath == "" {
		// Try to find either a per-user config file or use
		// the system config file.
		if _, err := os.Stat(UserConfigPath()); err == nil {
			cfgPath = UserConfigPath()
		} else {
			path, err := build.FindConfigFilePath(defaultConfigFile)
			if err == nil {
				cfgPath = path
			}
		}
	}

	// If we still don't have a config file, return an error.
	if cfgPath == "" {
		return nil, ErrNoConfigFile
	}

	data, err := os.ReadFile(cfgPath)
	if err != nil {
		return nil, err
	}
	if len(data) == 0 {
		return nil, fmt.Errorf("empty config file: %s", cfgPath)
	}

	cfg := DefaultConfig()
	if err := yaml.UnmarshalStrict(data, cfg); err != nil {
		return nil, err
	}
	cfg.Path = cfgPath

	if !daos.SystemNameIsValid(cfg.SystemName) {
		return nil, fmt.Errorf("invalid system name: %q", cfg.SystemName)
	}
	if !filepath.IsAbs(cfg.CADir) {
		return nil, fmt.Errorf("ca_dir must be an absolute path (got %q)", cfg.CADir)
	}

	return cfg, nil
}
