package device

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"math/big"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

const maxReports = 16
const maxReportBytes = 64 * 1024
const maxReportAge = 24 * time.Hour

var errReportExpired = errors.New("reliable report retention budget expired; control stopped")

type queuedReport struct {
	mqtt.Message
	queuedAt time.Time
}

type configRequest struct {
	id       string
	body     []byte
	attempts int
}
type controller struct {
	live         *liveCoordinator
	id           string
	topics       cubee.Topics
	inventory    Inventory
	bootInfo     BootInformation
	interval     time.Duration
	request      *configRequest
	pending      []queuedReport
	pendingBytes int
	ackCache     map[string][]byte
	ackOrder     []string
}

func randomDelay(min, max time.Duration) (time.Duration, error) {
	if min < 0 || max < min {
		return 0, errors.New("invalid delay range")
	}
	value, err := rand.Int(rand.Reader, big.NewInt(int64(max-min)+1))
	if err != nil {
		return 0, fmt.Errorf("random schedule: %w", err)
	}
	return min + time.Duration(value.Int64()), nil
}
func pause(ctx context.Context, d time.Duration) error {
	timer := time.NewTimer(d)
	defer timer.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-timer.C:
		return nil
	}
}
func backoff(attempt int) time.Duration {
	if attempt >= 6 {
		return 120 * time.Second
	}
	return (2 * time.Second) << attempt
}

func Run(ctx context.Context, cfg config.Config) error {
	inv, err := loadInventory(cfg.InstalledInventoryFile)
	if err != nil {
		return err
	}
	bootInfo, err := InspectBoot()
	if err != nil {
		return err
	}
	if _, err := inv.telemetry(bootInfo, time.Now()); err != nil {
		return err
	}
	options, err := connectionOptions(cfg)
	if err != nil {
		return err
	}
	// Validate options before startup jitter or a network attempt.
	check, err := mqtt.New(options)
	if err != nil {
		return err
	}
	check.Close()
	c := controller{id: cfg.DeviceID, topics: cubee.DeviceTopics(cfg.DeviceID), inventory: inv,
		bootInfo: bootInfo, interval: 60 * time.Second, ackCache: make(map[string][]byte)}
	if cfg.Media.Executable != "" {
		c.live, err = newLiveCoordinator(ctx, cfg)
		if err != nil {
			return err
		}
		defer c.live.close()
	}
	delay, err := randomDelay(0, 30*time.Second)
	if err != nil {
		return err
	}
	if err = pause(ctx, delay); err != nil {
		return err
	}
	attempts := 0
	for {
		if err := ctx.Err(); err != nil {
			return err
		}
		if err := c.reportsFresh(); err != nil {
			return err
		}
		client, err := mqtt.New(options)
		if err != nil {
			return err
		}
		err = client.Connect(ctx)
		connected := err == nil
		readyAt := time.Now()
		if err == nil {
			err = c.session(ctx, client)
		}
		client.Close()
		if c.live != nil {
			if cleanup := c.live.controlLost(); cleanup != nil {
				return cleanup
			}
		}
		if ctx.Err() != nil {
			return ctx.Err()
		}
		if errors.Is(err, mqtt.ErrAuthentication) || errors.Is(err, errReportExpired) || errors.Is(err, errControlState) {
			return err
		}
		if connected && time.Since(readyAt) >= 120*time.Second {
			attempts = 0
		}
		window := backoff(attempts)
		if attempts < 6 {
			attempts++
		}
		delay, randomErr := randomDelay(window/2, window)
		if randomErr != nil {
			return randomErr
		}
		slog.Warn("MQTT connection unavailable; retry scheduled", "error", err, "delay", delay)
		if err := pause(ctx, delay); err != nil {
			return err
		}
	}
}

func (c *controller) reliable(ctx context.Context, client mqtt.Client, m mqtt.Message) error {
	if err := client.Publish(ctx, m); err != nil {
		if len(c.pending) >= maxReports || c.pendingBytes+len(m.Payload) > maxReportBytes {
			return errors.New("reliable report queue exhausted; no new actions admitted")
		}
		c.pending = append(c.pending, queuedReport{Message: m, queuedAt: time.Now()})
		c.pendingBytes += len(m.Payload)
		return err
	}
	return nil
}
func (c *controller) newConfigRequest() error {
	var identity [16]byte
	if _, err := rand.Read(identity[:]); err != nil {
		return err
	}
	id := hex.EncodeToString(identity[:])
	body, err := json.Marshal(struct {
		SchemaVersion int      `json:"schemaVersion"`
		RequestID     string   `json:"reqId"`
		Type          string   `json:"type"`
		Timestamp     int64    `json:"ts"`
		Payload       struct{} `json:"payload"`
	}{1, id, "getConfig", time.Now().Unix(), struct{}{}})
	if err != nil {
		return err
	}
	c.request = &configRequest{id: id, body: body}
	return nil
}
func (c *controller) sendConfig(ctx context.Context, client mqtt.Client) error {
	c.request.attempts++
	return client.Publish(ctx, mqtt.Message{Topic: c.topics.Request, Payload: c.request.body, QoS: 1})
}
func (c *controller) reportsFresh() error {
	if len(c.pending) > 0 && time.Since(c.pending[0].queuedAt) > maxReportAge {
		return errReportExpired
	}
	return nil
}

func (c *controller) session(ctx context.Context, client mqtt.Client) error {
	if c.live != nil {
		if err := c.live.connected(ctx, client); err != nil {
			return err
		}
	}
	if err := c.reportsFresh(); err != nil {
		return err
	}
	for len(c.pending) > 0 {
		m := c.pending[0]
		if err := client.Publish(ctx, m.Message); err != nil {
			return err
		}
		c.pending = c.pending[1:]
		c.pendingBytes -= len(m.Payload)
	}
	if c.request == nil || c.request.attempts >= 3 {
		if err := c.newConfigRequest(); err != nil {
			return err
		}
	}
	if err := c.sendConfig(ctx, client); err != nil {
		return err
	}
	retry := time.NewTimer(5 * time.Second)
	defer retry.Stop()
	delay, err := randomDelay(0, 60*time.Second)
	if err != nil {
		return err
	}
	full := time.NewTimer(delay)
	defer full.Stop()
	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case err := <-client.Errors():
			return err
		case <-retry.C:
			if c.request != nil {
				if c.request.attempts >= 3 {
					slog.Warn("getConfig timed out; keeping current/default interval")
					c.request = nil
				} else {
					if err := c.sendConfig(ctx, client); err != nil {
						return err
					}
					retry.Reset(5 * time.Second)
				}
			}
		case <-full.C:
			data, err := c.inventory.telemetry(c.bootInfo, time.Now())
			if err == nil && c.live != nil {
				data, err = c.live.withStatus(data)
			}
			if err != nil {
				return err
			}
			if err = c.reliable(ctx, client, mqtt.Message{Topic: c.topics.Telemetry, Payload: data, QoS: 1}); err != nil {
				return err
			}
			// There are no real ordinary-property collectors yet: do not emit
			// fake camera, Wi-Fi, battery, storage, CPU or memory values.
			delay, err := randomDelay(c.interval*8/10, c.interval*12/10)
			if err != nil {
				return err
			}
			full.Reset(delay)
		case event := <-c.liveEvents():
			if err := c.live.handle(ctx, client, event); err != nil {
				return err
			}
		case <-c.mediaFailures():
			if c.live != nil && !c.live.camera.Running() && c.live.watch != nil {
				c.live.watch.cancel()
			}
		case m := <-client.Messages():
			e, err := cubee.DecodeEnvelope(m.Payload)
			if err != nil {
				continue
			} // Never log raw input or credential payloads.
			if m.Topic == c.topics.Response {
				if c.live != nil {
					c.live.resolve(e)
				}
				if c.request == nil {
					continue
				}
				cfg, err := cubee.ConfigResponse(e, c.id, c.request.id)
				if err != nil {
					continue
				}
				c.interval = time.Duration(cfg.TelemetryIntervalSec) * time.Second
				c.request = nil
				retry.Stop()
				slog.Info("getConfig applied", "product_key", cfg.ProductKey, "telemetry_interval_sec", cfg.TelemetryIntervalSec)
			} else if m.Topic == c.topics.Command {
				if c.live != nil {
					handled, err := c.live.command(ctx, client, e)
					if err != nil {
						return err
					}
					if handled {
						continue
					}
				}
				if err := c.unsupported(ctx, client, e); err != nil {
					return err
				}
			}
		}
	}
}

func (c *controller) unsupported(ctx context.Context, client mqtt.Client, e cubee.Envelope) error {
	if e.OK != nil || e.Code != "" || e.Message != "" {
		return nil
	}
	data, found := c.ackCache[e.RequestID]
	if !found {
		// No executor exists: never ACCEPTED, DONE, persist target properties,
		// reserve media, reboot, format storage or write hardware.
		code := "UNSUPPORTED"
		var payload map[string]json.RawMessage
		if err := json.Unmarshal(e.Payload, &payload); err != nil || payload == nil {
			code = "BAD_PAYLOAD"
		}
		var err error
		data, err = json.Marshal(cubee.CommandAck{SchemaVersion: 1, RequestID: e.RequestID,
			OK: false, Code: code, Timestamp: time.Now().Unix()})
		if err != nil {
			return err
		}
		if len(c.ackOrder) >= 128 {
			delete(c.ackCache, c.ackOrder[0])
			c.ackOrder = c.ackOrder[1:]
		}
		c.ackCache[e.RequestID] = data
		c.ackOrder = append(c.ackOrder, e.RequestID)
	}
	return c.reliable(ctx, client, mqtt.Message{Topic: c.topics.CommandAck, Payload: data, QoS: 1})
}

func (c *controller) liveEvents() <-chan liveEvent {
	if c.live == nil {
		return nil
	}
	return c.live.events
}
func (c *controller) mediaFailures() <-chan error {
	if c.live == nil {
		return nil
	}
	return c.live.camera.Errors()
}
