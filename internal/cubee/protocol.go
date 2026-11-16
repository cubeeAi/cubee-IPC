package cubee

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"strconv"
	"strings"
)

type Topics struct{ Command, Response, Telemetry, CommandAck, Event, Request string }

func ValidDeviceID(id string) bool {
	if len(id) == 0 || len(id) > 128 {
		return false
	}
	for _, r := range id {
		if !(r >= 'a' && r <= 'z' || r >= 'A' && r <= 'Z' || r >= '0' && r <= '9' || r == '-' || r == '_') {
			return false
		}
	}
	return true
}

func DeviceTopics(id string) Topics {
	p := "cubee/" + id + "/"
	return Topics{p + "cmd", p + "resp", p + "telemetry", p + "cmd/ack", p + "event", p + "req"}
}

// Seconds accepts the contract's integer and historical decimal-string forms.
type Seconds int64

func (s *Seconds) UnmarshalJSON(data []byte) error {
	raw := strings.TrimSpace(string(data))
	if strings.HasPrefix(raw, "\"") {
		if err := json.Unmarshal(data, &raw); err != nil {
			return errors.New("invalid Unix seconds")
		}
	}
	if len(raw) == 0 || len(raw) > 12 {
		return errors.New("invalid Unix seconds")
	}
	for _, r := range raw {
		if r < '0' || r > '9' {
			return errors.New("invalid Unix seconds")
		}
	}
	n, err := strconv.ParseInt(raw, 10, 64)
	if err != nil || n > 253402300799 {
		return errors.New("Unix seconds out of range")
	}
	*s = Seconds(n)
	return nil
}

type Envelope struct {
	SchemaVersion int             `json:"schemaVersion"`
	RequestID     string          `json:"reqId"`
	Type          string          `json:"type"`
	Timestamp     *Seconds        `json:"ts"`
	Payload       json.RawMessage `json:"payload"`
	OK            *bool           `json:"ok,omitempty"`
	Code          string          `json:"code,omitempty"`
	Message       string          `json:"message,omitempty"`
}

func DecodeEnvelope(payload []byte) (Envelope, error) {
	var e Envelope
	if len(payload) == 0 || len(payload) > 16*1024 {
		return e, errors.New("invalid envelope size")
	}
	if err := DecodeJSON(payload, &e); err != nil {
		return Envelope{}, err
	}
	if e.SchemaVersion != 1 || len(e.RequestID) == 0 || len(e.RequestID) > 256 ||
		len(e.Type) == 0 || len(e.Type) > 64 || e.Timestamp == nil ||
		len(e.Code) > 64 || len(e.Message) > 1024 {
		return Envelope{}, errors.New("invalid envelope fields")
	}
	return e, nil
}

func DecodeJSON(data []byte, target any) error {
	d := json.NewDecoder(bytes.NewReader(data))
	d.DisallowUnknownFields()
	if err := d.Decode(target); err != nil {
		return errors.New("invalid protocol JSON")
	}
	if err := d.Decode(new(any)); err != io.EOF {
		return errors.New("trailing protocol JSON")
	}
	return nil
}

type CommandAck struct {
	SchemaVersion int    `json:"schemaVersion"`
	RequestID     string `json:"reqId"`
	OK            bool   `json:"ok"`
	Code          string `json:"code"`
	Message       string `json:"message,omitempty"`
	Timestamp     int64  `json:"ts"`
}

type Configuration struct {
	DeviceID             string `json:"deviceId"`
	Model                string `json:"model"`
	ProductKey           string `json:"productKey"`
	TelemetryIntervalSec int    `json:"telemetryIntervalSec"`
	SchemaVersion        int    `json:"schemaVersion"`
}

func ConfigResponse(e Envelope, id, requestID string) (Configuration, error) {
	var cfg Configuration
	if e.RequestID != requestID || e.Type != "getConfig" || e.OK == nil || !*e.OK || e.Code != "DONE" {
		return cfg, errors.New("getConfig response does not match successful request")
	}
	if err := DecodeJSON(e.Payload, &cfg); err != nil {
		return cfg, err
	}
	if cfg.DeviceID != id || cfg.ProductKey != "RNHLKVOHWCHQ" || cfg.SchemaVersion != 1 ||
		cfg.TelemetryIntervalSec < 1 || cfg.TelemetryIntervalSec > 86400 || len(cfg.Model) > 100 {
		return Configuration{}, fmt.Errorf("getConfig fields outside device limits")
	}
	return cfg, nil
}

// Credentials are only obtained through the trusted per-viewing req/resp path.
type SessionCredentials struct {
	SessionID  string `json:"sessionId"`
	Room       string `json:"room"`
	LiveKitURL string `json:"livekitUrl"`
	Token      string `json:"token"`
	Identity   string `json:"identity"`
	ExpiresAt  string `json:"expiresAt"`
}
