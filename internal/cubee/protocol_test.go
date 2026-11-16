package cubee

import (
	"encoding/json"
	"testing"
)

func TestEnvelopeSecondsAndIdentity(t *testing.T) {
	for _, stamp := range []string{`1794614400`, `"1794614400"`} {
		e, err := DecodeEnvelope([]byte(`{"schemaVersion":1,"reqId":"9007199254740993","type":"getConfig","ts":` + stamp + `,"payload":{}}`))
		if err != nil || e.RequestID != "9007199254740993" || int64(*e.Timestamp) != 1794614400 {
			t.Fatalf("valid contract rejected: %v", err)
		}
	}
	for _, stamp := range []string{`null`, `1.5`, `1e9`, `-1`, `1794614400000`, `"bad"`, `"9223372036854775808"`} {
		if _, err := DecodeEnvelope([]byte(`{"schemaVersion":1,"reqId":"r","type":"getConfig","ts":` + stamp + `,"payload":{}}`)); err == nil {
			t.Fatalf("accepted invalid seconds %s", stamp)
		}
	}
	for _, data := range []string{
		`{"schemaVersion":2,"reqId":"r","type":"getConfig","ts":1,"payload":{}}`,
		`{"schemaVersion":1,"reqId":42,"type":"getConfig","ts":1,"payload":{}}`,
		`{"schemaVersion":1,"reqId":"r","type":"getConfig","payload":{}}`,
	} {
		if _, err := DecodeEnvelope([]byte(data)); err == nil {
			t.Fatal("accepted invalid envelope")
		}
	}
}

func TestConfigCorrelation(t *testing.T) {
	raw := []byte(`{"schemaVersion":1,"reqId":"request","type":"getConfig","ok":true,"code":"DONE","ts":"1794614400","payload":{"schemaVersion":1,"deviceId":"device","productKey":"RNHLKVOHWCHQ","model":"fixture","telemetryIntervalSec":60}}`)
	e, err := DecodeEnvelope(raw)
	if err != nil {
		t.Fatal(err)
	}
	cfg, err := ConfigResponse(e, "device", "request")
	if err != nil || cfg.TelemetryIntervalSec != 60 {
		t.Fatal(cfg, err)
	}
	if _, err := ConfigResponse(e, "device", "different-request"); err == nil {
		t.Fatal("accepted unmatched request")
	}
	if _, err := ConfigResponse(e, "different-device", "request"); err == nil {
		t.Fatal("accepted different device")
	}
	var payload map[string]any
	json.Unmarshal(e.Payload, &payload)
	payload["productKey"] = "other"
	e.Payload, _ = json.Marshal(payload)
	if _, err := ConfigResponse(e, "device", "request"); err == nil {
		t.Fatal("accepted different product")
	}
}
