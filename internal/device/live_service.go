package device

import (
	"context"
	"crypto/x509"
	"encoding/json"
	"errors"
	"log/slog"
	"os"
	"strings"
	"sync"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

type liveEvent struct {
	kind, session, request, code string
	enabled                      bool
	err                          error
}
type liveWatch struct {
	session, stream   string
	starts, stops     []string
	ctx               context.Context
	cancel            context.CancelFunc
	done              chan struct{}
	started, prepared bool
}
type liveRequest struct {
	kind     string
	response chan cubee.Envelope
}
type liveCoordinator struct {
	root       context.Context
	id         string
	topics     cubee.Topics
	journal    *liveJournal
	camera     *media.Process
	enabled    bool
	changing   bool
	cameraWork context.CancelFunc
	cameraDone chan struct{}
	watch      *liveWatch
	events     chan liveEvent
	requestMu  sync.Mutex
	requests   map[string]*liveRequest
}

func newLiveCoordinator(ctx context.Context, cfg config.Config) (*liveCoordinator, error) {
	journal, err := loadLiveJournal(cfg.ControlStateFile)
	if err != nil {
		return nil, err
	}
	if cfg.LiveKit.CACertFile != "" {
		data, err := os.ReadFile(cfg.LiveKit.CACertFile)
		if err != nil || len(data) == 0 || len(data) > 1024*1024 {
			return nil, errors.New("invalid process-scoped media CA file")
		}
		roots := x509.NewCertPool()
		if !roots.AppendCertsFromPEM(data) {
			return nil, errors.New("media CA file has no certificates")
		}

		if err := os.Setenv("SSL_CERT_FILE", cfg.LiveKit.CACertFile); err != nil {
			return nil, errors.New("cannot configure process-scoped media CA file")
		}
	}
	camera, err := media.NewProcess(ctx, media.ProcessOptions{Executable: cfg.Media.Executable, BoardConfig: cfg.Media.BoardConfig, SocketPath: cfg.Media.SocketPath, Diagnostics: os.Stderr})
	if err != nil {
		return nil, err
	}
	live := &liveCoordinator{root: ctx, id: cfg.DeviceID, topics: cubee.DeviceTopics(cfg.DeviceID), journal: journal, camera: camera, events: make(chan liveEvent, 8), requests: make(map[string]*liveRequest)}
	if journal.CameraAllowed {
		start, cancel := context.WithTimeout(ctx, 15*time.Second)
		err = camera.Start(start)
		cancel()
		stop, cancelStop := context.WithTimeout(context.Background(), 5*time.Second)
		stopped := camera.Stop(stop)
		cancelStop()
		live.enabled = err == nil && stopped == nil
		if !live.enabled {
			slog.Warn("camera startup verification failed; controls remain available")
		}
	}
	return live, nil
}
func (l *liveCoordinator) status(ctx context.Context, client mqtt.Client) error {
	data, err := json.Marshal(struct {
		SchemaVersion int   `json:"schemaVersion"`
		Timestamp     int64 `json:"ts"`
		Camera        bool  `json:"cameraEnabled"`
	}{1, time.Now().Unix(), l.enabled})
	if err != nil {
		return err
	}
	return client.Publish(ctx, mqtt.Message{Topic: l.topics.Telemetry, Payload: data, QoS: 0})
}
func (l *liveCoordinator) withStatus(data []byte) ([]byte, error) {
	var fields map[string]json.RawMessage
	if err := json.Unmarshal(data, &fields); err != nil {
		return nil, err
	}
	fields["cameraEnabled"], _ = json.Marshal(l.enabled)
	return json.Marshal(fields)
}
func (l *liveCoordinator) flush(ctx context.Context, client mqtt.Client) error {
	budget, cancel := context.WithTimeout(ctx, 5*time.Second)
	defer cancel()
	for len(l.journal.Outbox) > 0 {
		var oldest cubee.CommandAck
		if err := json.Unmarshal(l.journal.Outbox[0], &oldest); err != nil || oldest.Timestamp <= 0 || time.Since(time.Unix(oldest.Timestamp, 0)) > maxReportAge {
			return errReportExpired
		}

		if err := client.Publish(budget, mqtt.Message{Topic: l.topics.CommandAck, Payload: l.journal.Outbox[0], QoS: 1}); err != nil {
			return err
		}
		l.journal.Outbox = l.journal.Outbox[1:]
		if err := l.journal.save(); err != nil {
			return err
		}
	}
	return nil
}
func (l *liveCoordinator) connected(ctx context.Context, client mqtt.Client) error {
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	if err := l.journal.recoverPending(); err != nil {
		return err
	}
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	return l.status(ctx, client)
}
func (l *liveCoordinator) final(ctx context.Context, client mqtt.Client, e cubee.Envelope, session string, ok bool, code string) error {
	if err := l.journal.record(e, session, ok, code); err != nil {
		return err
	}
	return l.flush(ctx, client)
}
func validLiveSession(id string) bool {
	if len(id) == 0 || len(id) > 128 || strings.TrimSpace(id) == "" {
		return false
	}
	for _, c := range id {
		if c < 32 || c == 127 {
			return false
		}
	}
	return true
}
func (l *liveCoordinator) command(ctx context.Context, client mqtt.Client, e cubee.Envelope) (handled bool, err error) {
	defer func() {
		if errors.Is(err, errControlCapacity) {
			// No action was admitted or performed; do not disconnect healthy MQTT
			// or replace protected records to make room for a rejection.
			ack, _ := l.journal.ackBytes(e.RequestID, false, "BUSY")
			err = client.Publish(ctx, mqtt.Message{Topic: l.topics.CommandAck, Payload: ack, QoS: 1})
		}
	}()
	if e.Type != "startLive" && e.Type != "stopLive" && e.Type != "writeProperty" {
		return false, nil
	}
	if e.OK != nil || e.Code != "" || e.Message != "" {
		return true, nil
	}
	if saved := l.journal.find(e.RequestID); saved != nil {
		if saved.Fingerprint != liveFingerprint(e) {
			ack, _ := l.journal.ackBytes(e.RequestID, false, "BAD_PAYLOAD")
			return true, client.Publish(ctx, mqtt.Message{Topic: l.topics.CommandAck, Payload: ack, QoS: 1})
		}
		// Drain older phases before replaying the durable latest result. This
		// also avoids consuming capacity reserved for in-flight final ACKs.
		if err := l.flush(ctx, client); err != nil {
			return true, err
		}
		if err := l.journal.enqueue(saved.Ack); err != nil {
			return true, err
		}
		if err := l.journal.save(); err != nil {
			return true, err
		}
		return true, l.flush(ctx, client)
	}
	if e.Type == "writeProperty" {
		return true, l.property(ctx, client, e)
	}
	var params struct {
		SessionID  string `json:"sessionId"`
		StreamType string `json:"streamType,omitempty"`
	}
	if err := cubee.DecodeJSON(e.Payload, &params); err != nil || !validLiveSession(params.SessionID) {
		return true, l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	if e.Type == "stopLive" {
		var stop struct {
			SessionID string `json:"sessionId"`
		}
		if err := cubee.DecodeJSON(e.Payload, &stop); err != nil {
			return true, l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
		if l.watch == nil || l.watch.session != params.SessionID {
			return true, l.final(ctx, client, e, params.SessionID, true, "DONE")
		}
		if len(l.watch.stops) >= 8 {
			return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
			return true, err
		}
		l.watch.stops = append(l.watch.stops, e.RequestID)
		l.watch.cancel()
		return true, l.flush(ctx, client)
	}
	if params.StreamType == "" {
		params.StreamType = "sub"
	}
	if params.StreamType != "main" && params.StreamType != "sub" {
		return true, l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
	}
	if l.journal.isClosed(params.SessionID) {
		return true, l.final(ctx, client, e, params.SessionID, false, "SESSION_ENDED")
	}
	if !l.enabled {
		return true, l.final(ctx, client, e, params.SessionID, false, "CAMERA_DISABLED")
	}
	if l.changing {
		return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
	}
	if l.watch != nil {
		if l.watch.session != params.SessionID {
			return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if l.watch.stream != params.StreamType {
			return true, l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
		}
		if l.watch.prepared {
			return true, l.final(ctx, client, e, params.SessionID, true, "DONE")
		}
		if len(l.watch.starts) >= 8 {
			return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
			return true, err
		}
		l.watch.starts = append(l.watch.starts, e.RequestID)
		return true, l.flush(ctx, client)
	}
	watchCtx, cancel := context.WithCancel(l.root)
	watch := &liveWatch{session: params.SessionID, stream: params.StreamType, starts: []string{e.RequestID}, ctx: watchCtx, cancel: cancel, done: make(chan struct{})}
	if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
		cancel()
		return true, err
	}
	l.watch = watch
	if err := l.flush(ctx, client); err != nil {
		return true, err
	}
	watch.started = true
	go l.runWatch(client, watch)
	return true, nil
}
func (l *liveCoordinator) property(ctx context.Context, client mqtt.Client, e cubee.Envelope) error {
	var p struct {
		Identifier string          `json:"identifier"`
		Value      json.RawMessage `json:"value"`
	}
	if err := cubee.DecodeJSON(e.Payload, &p); err != nil || p.Identifier == "" || len(p.Value) == 0 {
		return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	if p.Identifier != "cameraEnabled" {
		return l.final(ctx, client, e, "", false, "UNSUPPORTED")
	}
	var enabled bool
	if err := json.Unmarshal(p.Value, &enabled); err != nil || string(p.Value) == "null" {
		return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	if l.changing {
		return l.final(ctx, client, e, "", false, "BUSY")
	}
	if err := l.journal.record(e, "", true, "ACCEPTED"); err != nil {
		return err
	}
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	if enabled == l.enabled {
		if err := l.journal.finish(e.RequestID, true, "DONE"); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	l.changing = true
	opCtx, cancelOperation := context.WithCancel(l.root)
	opDone := make(chan struct{})
	l.cameraWork = cancelOperation
	l.cameraDone = opDone
	watch := l.watch
	if !enabled && watch != nil {
		watch.cancel()
	}
	go func() {
		defer close(opDone)
		defer cancelOperation()
		var result error
		if watch != nil && !enabled && watch.started {
			timer := time.NewTimer(10 * time.Second)
			select {
			case <-watch.done:
				timer.Stop()
			case <-timer.C:
				result = errors.New("watch cleanup timed out")
			case <-opCtx.Done():
				timer.Stop()
				result = opCtx.Err()
			}
		}
		if result == nil && enabled {
			probe, cancel := context.WithTimeout(opCtx, 15*time.Second)
			result = l.camera.Start(probe)
			cancel()
			stop, cancelStop := context.WithTimeout(context.Background(), 5*time.Second)
			err := l.camera.Stop(stop)
			cancelStop()
			if result == nil {
				result = err
			}
		} else if result == nil {
			stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			result = l.camera.Stop(stop)
			cancel()
		}
		select {
		case l.events <- liveEvent{kind: "camera", request: e.RequestID, enabled: enabled, err: result}:
		case <-l.root.Done():
		}
	}()
	return nil
}
func (l *liveCoordinator) handle(ctx context.Context, client mqtt.Client, event liveEvent) error {
	if event.kind == "camera" {
		l.changing = false
		l.cameraWork = nil
		l.cameraDone = nil
		if event.err == nil {
			l.enabled = event.enabled
			l.journal.CameraAllowed = event.enabled
		}
		code := "DONE"
		if event.err != nil {
			code = "MEDIA_ERROR"
		}
		if err := l.journal.finish(event.request, event.err == nil, code); err != nil {
			return err
		}
		if err := l.status(ctx, client); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	if l.watch == nil || l.watch.session != event.session {
		return nil
	}
	if event.kind == "prepared" {
		l.watch.prepared = true
		for _, id := range l.watch.starts {
			if err := l.journal.finish(id, true, "DONE"); err != nil {
				return err
			}
		}
		return l.flush(ctx, client)
	}
	if event.kind == "ended" {
		if err := l.finishWatch(event.code); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	return nil
}
func (l *liveCoordinator) finishWatch(code string) error {
	w := l.watch
	if w == nil {
		return nil
	}
	for _, id := range w.starts {
		if err := l.journal.finish(id, false, code); err != nil {
			return err
		}
	}
	for _, id := range w.stops {
		if err := l.journal.finish(id, true, "DONE"); err != nil {
			return err
		}
	}
	l.journal.closeSession(w.session)
	l.watch = nil
	return l.journal.save()
}
func (l *liveCoordinator) controlLost() error {
	if l.cameraWork != nil {
		l.cameraWork()
		timer := time.NewTimer(12 * time.Second)
		select {
		case <-l.cameraDone:
			timer.Stop()
		case <-timer.C:
			return errors.New("camera operation cleanup timed out")
		}
	}

	if w := l.watch; w != nil {
		w.cancel()
		if w.started {
			timer := time.NewTimer(12 * time.Second)
			defer timer.Stop()
			select {
			case <-w.done:
			case <-timer.C:
				return errors.New("media cleanup exceeded reconnect budget")
			}
		}
		if err := l.finishWatch("SESSION_ENDED"); err != nil {
			return err
		}
	}
	for {
		select {
		case event := <-l.events:
			if event.kind == "camera" {
				l.changing = false
				l.cameraWork = nil
				l.cameraDone = nil
				if event.err == nil {
					l.enabled = event.enabled
					l.journal.CameraAllowed = event.enabled
				}
				code := "DONE"
				if event.err != nil {
					code = "MEDIA_ERROR"
				}
				if err := l.journal.finish(event.request, event.err == nil, code); err != nil {
					return err
				}
			}
		default:
			return nil
		}
	}
}
func (l *liveCoordinator) close() {
	_ = l.controlLost()
	stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	_ = l.camera.Stop(stop)
}
func (l *liveCoordinator) resolve(e cubee.Envelope) {
	l.requestMu.Lock()
	request := l.requests[e.RequestID]
	l.requestMu.Unlock()
	if request == nil || request.kind != e.Type {
		return
	}
	select {
	case request.response <- e:
	default:
	}
}
