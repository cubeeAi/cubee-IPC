package device

import (
	"context"
	"crypto/x509"
	"errors"
	"io"
	"os"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

func connectionOptions(cfg config.Config) (mqtt.Options, error) {
	secret, ok := os.LookupEnv(cfg.MQTT.SecretEnv)
	if !ok || secret == "" {
		return mqtt.Options{}, errors.New("MQTT device secret environment variable is missing")
	}
	var roots *x509.CertPool
	if cfg.MQTT.CACertFile != "" {
		caFile, err := os.Open(cfg.MQTT.CACertFile)
		if err != nil {
			return mqtt.Options{}, errors.New("cannot read MQTT CA certificate file")
		}
		data, err := io.ReadAll(io.LimitReader(caFile, 256*1024+1))
		caFile.Close()
		if err != nil || len(data) > 256*1024 {
			return mqtt.Options{}, errors.New("cannot read MQTT CA certificate file within budget")
		}
		roots = x509.NewCertPool()
		if !roots.AppendCertsFromPEM(data) {
			return mqtt.Options{}, errors.New("invalid MQTT CA certificate file")
		}
	}
	return mqtt.Options{Broker: cfg.MQTT.Broker, DeviceID: cfg.DeviceID, Secret: secret, RootCAs: roots}, nil
}

// Probe verifies the configured control endpoint without claiming hardware state.
// It owns exactly one connection, sends no telemetry or media, and always closes.
func Probe(parent context.Context, cfg config.Config) (cubee.Configuration, error) {
	return ProbeFor(parent, cfg, 0)
}

const MaxProbeHold = 10 * time.Minute

// ProbeFor observes the same authenticated connection after getConfig.
// Transport keepalives remain active; no inventory or hardware state is sent.
func ProbeFor(parent context.Context, cfg config.Config, hold time.Duration) (cubee.Configuration, error) {
	if hold < 0 || hold > MaxProbeHold {
		return cubee.Configuration{}, errors.New("MQTT diagnostic hold must be within 0..10m")
	}
	ctx, cancel := context.WithTimeout(parent, 30*time.Second+hold)
	defer cancel()
	options, err := connectionOptions(cfg)
	if err != nil {
		return cubee.Configuration{}, err
	}
	client, err := mqtt.New(options)
	if err != nil {
		return cubee.Configuration{}, err
	}
	defer client.Close()
	if err = client.Connect(ctx); err != nil {
		return cubee.Configuration{}, err
	}
	return probeConfigFor(ctx, client, cfg.DeviceID, hold)
}

func probeConfig(ctx context.Context, client mqtt.Client, id string) (cubee.Configuration, error) {
	return probeConfigFor(ctx, client, id, 0)
}

func probeConfigFor(ctx context.Context, client mqtt.Client, id string, hold time.Duration) (cubee.Configuration, error) {
	c := controller{id: id, topics: cubee.DeviceTopics(id), ackCache: make(map[string][]byte)}
	if err := c.newConfigRequest(); err != nil {
		return cubee.Configuration{}, err
	}
	if err := c.sendConfig(ctx, client); err != nil {
		return cubee.Configuration{}, err
	}
	retry := time.NewTimer(5 * time.Second)
	defer retry.Stop()
	for {
		select {
		case <-ctx.Done():
			return cubee.Configuration{}, ctx.Err()
		case err := <-client.Errors():
			return cubee.Configuration{}, err
		case <-retry.C:
			if c.request.attempts >= 3 {
				return cubee.Configuration{}, errors.New("getConfig diagnostic response timed out")
			}
			if err := c.sendConfig(ctx, client); err != nil {
				return cubee.Configuration{}, err
			}
			retry.Reset(5 * time.Second)
		case m := <-client.Messages():
			envelope, err := cubee.DecodeEnvelope(m.Payload)
			if err != nil {
				continue
			}
			if m.Topic == c.topics.Response && envelope.RequestID == c.request.id && envelope.Type == "getConfig" {
				cfg, err := cubee.ConfigResponse(envelope, id, c.request.id)
				if err != nil || hold == 0 {
					return cfg, err
				}
				return c.observeProbe(ctx, client, cfg, hold)
			}
			if m.Topic == c.topics.Command {
				if err := c.unsupported(ctx, client, envelope); err != nil {
					return cubee.Configuration{}, err
				}
			}
		}
	}
}

func (c *controller) observeProbe(ctx context.Context, client mqtt.Client, cfg cubee.Configuration, hold time.Duration) (cubee.Configuration, error) {
	timer := time.NewTimer(hold)
	defer timer.Stop()
	for {
		select {
		case <-ctx.Done():
			return cubee.Configuration{}, ctx.Err()
		case err := <-client.Errors():
			return cubee.Configuration{}, err
		case <-timer.C:
			return cfg, nil
		case m := <-client.Messages():
			if m.Topic != c.topics.Command {
				continue
			}
			envelope, err := cubee.DecodeEnvelope(m.Payload)
			if err == nil {
				if err := c.unsupported(ctx, client, envelope); err != nil {
					return cubee.Configuration{}, err
				}
			}
		}
	}
}
