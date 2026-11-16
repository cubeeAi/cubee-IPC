package config

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
)

type Config struct {
	DeviceID               string        `json:"device_id"`
	InstalledInventoryFile string        `json:"installed_inventory_file"`
	ControlStateFile       string        `json:"control_state_file,omitempty"`
	MQTT                   MQTTConfig    `json:"mqtt"`
	LiveKit                LiveKitConfig `json:"livekit"`
	Media                  MediaConfig   `json:"media"`
	Storage                StorageConfig `json:"storage"`
}

type MQTTConfig struct {
	Broker     string `json:"broker"`
	SecretEnv  string `json:"secret_env"`
	CACertFile string `json:"ca_cert_file,omitempty"`
}

type LiveKitConfig struct {
	CACertFile     string `json:"ca_cert_file,omitempty"`
	URL            string `json:"url"`
	TokenEnv       string `json:"token_env"`
	TalkerIdentity string `json:"talker_identity"`
}

type MediaConfig struct {
	Executable      string `json:"executable,omitempty"`
	BoardConfig     string `json:"board_config,omitempty"`
	SocketPath      string `json:"socket_path"`
	MaxPayloadBytes uint32 `json:"max_payload_bytes"`
}

type StorageConfig struct {
	ApplicationRoot string `json:"application_root"`
	RecordingRoot   string `json:"recording_root"`
}

func Load(path string) (Config, error) {
	var cfg Config
	f, err := os.Open(path)
	if err != nil {
		return cfg, err
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, 64*1024+1))
	if err != nil {
		return cfg, fmt.Errorf("read configuration: %w", err)
	}
	if len(data) > 64*1024 {
		return cfg, errors.New("configuration exceeds 64 KiB")
	}
	d := json.NewDecoder(bytes.NewReader(data))
	d.DisallowUnknownFields()
	if err := d.Decode(&cfg); err != nil {
		return cfg, errors.New("invalid configuration JSON")
	}
	var trailing any
	if err := d.Decode(&trailing); err != io.EOF {
		return cfg, errors.New("configuration must contain one JSON object")
	}
	if cfg.DeviceID == "" {
		return cfg, errors.New("device_id is required")
	}
	for _, r := range cfg.DeviceID {
		if !(r >= 'a' && r <= 'z' || r >= 'A' && r <= 'Z' || r >= '0' && r <= '9' || r == '-' || r == '_') {
			return cfg, errors.New("device_id must contain only letters, digits, dash or underscore")
		}
	}
	if len(cfg.DeviceID) > 128 {
		return cfg, errors.New("device_id is too long")
	}
	if cfg.Media.MaxPayloadBytes == 0 || cfg.Media.MaxPayloadBytes > 2*1024*1024 {
		return cfg, fmt.Errorf("media.max_payload_bytes must be within 1..%d", 2*1024*1024)
	}
	if cfg.Media.SocketPath == "" {
		return cfg, errors.New("media.socket_path is required")
	}
	return cfg, nil
}
