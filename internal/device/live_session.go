package device

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"log/slog"
	"strings"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

func (l *liveCoordinator) requestCredentials(ctx context.Context, client mqtt.Client, session string) (cubee.SessionCredentials, error) {
	var random [16]byte
	if _, err := rand.Read(random[:]); err != nil {
		return cubee.SessionCredentials{}, err
	}
	id := hex.EncodeToString(random[:])
	packet, err := json.Marshal(struct {
		Schema    int    `json:"schemaVersion"`
		ID        string `json:"reqId"`
		Kind      string `json:"type"`
		Timestamp int64  `json:"ts"`
		Payload   struct {
			Session string `json:"sessionId"`
		} `json:"payload"`
	}{1, id, "startLiveSession", time.Now().Unix(), struct {
		Session string `json:"sessionId"`
	}{session}})
	if err != nil {
		return cubee.SessionCredentials{}, err
	}
	request := &liveRequest{kind: "startLiveSession", response: make(chan cubee.Envelope, 1)}
	l.requestMu.Lock()
	if len(l.requests) != 0 {
		l.requestMu.Unlock()
		return cubee.SessionCredentials{}, errors.New("media credential request capacity exhausted")
	}
	l.requests[id] = request
	l.requestMu.Unlock()
	defer func() { l.requestMu.Lock(); delete(l.requests, id); l.requestMu.Unlock() }()
	for attempt := 0; attempt < 3; attempt++ {
		if err := client.Publish(ctx, mqtt.Message{Topic: l.topics.Request, Payload: packet, QoS: 1}); err != nil {
			return cubee.SessionCredentials{}, err
		}
		timer := time.NewTimer(10 * time.Second)
		select {
		case <-ctx.Done():
			timer.Stop()
			return cubee.SessionCredentials{}, ctx.Err()
		case response := <-request.response:
			timer.Stop()
			if response.RequestID != id || response.Type != "startLiveSession" || response.OK == nil || !*response.OK || response.Code != "DONE" {
				return cubee.SessionCredentials{}, errors.New("media admission request refused")
			}
			var credentials cubee.SessionCredentials
			if err := cubee.DecodeJSON(response.Payload, &credentials); err != nil {
				return credentials, errors.New("invalid media admission response")
			}
			expires, err := time.Parse(time.RFC3339, credentials.ExpiresAt)
			if err != nil || !expires.After(time.Now()) || expires.After(time.Now().Add(3*time.Minute)) || credentials.SessionID != session || credentials.Room != "ipc/"+l.id+"/"+session || credentials.Identity != "device:"+l.id || len(credentials.Token) > 8192 || strings.Count(credentials.Token, ".") != 2 {
				return cubee.SessionCredentials{}, errors.New("media admission response does not match this viewing")
			}
			return credentials, nil
		case <-timer.C:
		}
	}
	return cubee.SessionCredentials{}, context.DeadlineExceeded
}
func (l *liveCoordinator) runWatch(client mqtt.Client, w *liveWatch) {
	code := "MEDIA_ERROR"
	phase := "capture"
	slog.Info("viewing preparation started", "session_id", w.session)
	defer func() {
		slog.Info("viewing resources released", "session_id", w.session, "last_phase", phase, "code", code)
	}()
	var transport rtc.Client
	var detach func()
	lifetime := make(chan struct{})
	defer func() {
		close(lifetime)
		if detach != nil {
			detach()
		}
		if transport != nil {
			_ = transport.Close()
		}
		stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		_ = l.camera.Stop(stop)
		cancel()
		close(w.done)
		select {
		case l.events <- liveEvent{kind: "ended", session: w.session, code: code}:
		case <-l.root.Done():
		}
	}()
	prepare, cancelPrepare := context.WithTimeout(w.ctx, 45*time.Second)
	defer cancelPrepare()
	if err := l.camera.Start(prepare); err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	phase = "credentials"
	slog.Info("real camera ready", "h264_profile", l.camera.Profile())
	credentials, err := l.requestCredentials(prepare, client, w.session)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	viewers := make(chan int, 8)
	var failed atomic.Bool
	transport, err = rtc.New(rtc.Options{H264Profile: l.camera.Profile(), OnKeyframeRequest: func() error { l.camera.RequestKeyframe(); return nil }, OnViewers: func(count int) {
		select {
		case viewers <- count:
		default:
		}
	}, OnDisconnected: func() { failed.Store(true); w.cancel() }})
	if err != nil {
		return
	}
	go func(t rtc.Client) {
		select {
		case <-w.ctx.Done():
			_ = t.Close()
		case <-lifetime:
		}
	}(transport)
	phase = "join"
	if err = transport.Join(prepare, credentials); err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	slog.Info("LiveKit publisher connected", "session_id", w.session)
	phase = "first_frame"
	// Do not retain the short-lived token in coordinator state or normal logs.
	credentials = cubee.SessionCredentials{}
	frames, unsubscribe, err := l.camera.Subscribe()
	if err != nil {
		return
	}
	detach = unsubscribe
	prepared := false
	seenViewer := false
	var viewerTimer *time.Timer
	var waitingViewer <-chan time.Time
	prepareDone := prepare.Done()
	defer func() {
		if viewerTimer != nil {
			viewerTimer.Stop()
		}
	}()
	for {
		select {
		case <-w.ctx.Done():
			code = "SESSION_ENDED"
			if failed.Load() {
				code = "MEDIA_ERROR"
			}
			return
		case <-prepareDone:
			code = "TIMEOUT"
			return
		case <-waitingViewer:
			code = "SESSION_ENDED"
			return
		case count := <-viewers:
			if count > 0 {
				seenViewer = true
				if viewerTimer != nil {
					viewerTimer.Stop()
					waitingViewer = nil
				}
			}
			if count == 0 && seenViewer {
				code = "SESSION_ENDED"
				return
			}
		case frame, ok := <-frames:
			if !ok {
				return
			}
			if err := transport.PublishH264(w.ctx, frame); err != nil {
				return
			}
			if !prepared {
				prepared = true
				phase = "streaming"
				slog.Info("first real H264 sample transmitted", "session_id", w.session, "frame_bytes", len(frame.Payload))
				prepareDone = nil
				cancelPrepare()
				if !seenViewer {
					viewerTimer = time.NewTimer(30 * time.Second)
					waitingViewer = viewerTimer.C
				}
				select {
				case l.events <- liveEvent{kind: "prepared", session: w.session}:
				case <-w.ctx.Done():
					return
				}
			}
		}
	}
}
