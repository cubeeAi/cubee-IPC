package rtc

import (
	"context"
	"crypto/rand"
	"encoding/binary"
	"errors"
	"fmt"
	"net/url"
	"strings"
	"sync"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/livekit/protocol/livekit"
	lklog "github.com/livekit/protocol/logger"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/rtcp"
	"github.com/pion/webrtc/v4"
	sample "github.com/pion/webrtc/v4/pkg/media"
)

var ErrNotImplemented = errors.New("audio transport is not implemented")
var ErrDisconnected = errors.New("LiveKit connection unavailable")

type Options struct {
	TalkerIdentity    string
	OnRemoteOpus      func(media.Frame) error
	OnKeyframeRequest func() error
	OnViewers         func(int)
	OnDisconnected    func()
	H264Profile       string
}
type Client interface {
	Join(context.Context, cubee.SessionCredentials) error
	PublishH264(context.Context, media.Frame) error
	PublishOpus(context.Context, media.Frame) error
	Close() error
}
type client struct {
	options  Options
	mu       sync.Mutex
	room     *lksdk.Room
	track    *lksdk.LocalTrack
	closed   bool
	joined   bool
	firstPTS uint64
	lastPTS  uint64
	base     uint32
	viewers  map[string]struct{}
	session  string
}

var quietSDK sync.Once

func New(options Options) (Client, error) {
	if options.OnRemoteOpus != nil {
		return nil, ErrNotImplemented
	}
	if len(options.H264Profile) != 6 {
		return nil, errors.New("actual H264 profile-level-id is required")
	}
	for _, c := range options.H264Profile {
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return nil, errors.New("invalid H264 profile-level-id")
		}
	}
	quietSDK.Do(func() { lksdk.SetLogger(lklog.GetDiscardLogger()) })
	var seed [4]byte
	if _, err := rand.Read(seed[:]); err != nil {
		return nil, errors.New("cannot initialize RTP timestamp")
	}
	return &client{options: options, base: binary.LittleEndian.Uint32(seed[:]), viewers: make(map[string]struct{})}, nil
}
func validateCredentials(c cubee.SessionCredentials) error {
	u, err := url.Parse(c.LiveKitURL)
	if err != nil || u.Scheme != "wss" || u.Hostname() == "" || u.User != nil || u.RawQuery != "" || u.Fragment != "" || len(c.LiveKitURL) > 2048 || len(c.Token) == 0 || len(c.Token) > 8192 || len(c.Identity) == 0 || len(c.Identity) > 256 || len(c.Room) == 0 || len(c.Room) > 512 {
		return errors.New("invalid trusted media credentials")
	}
	until, err := time.Parse(time.RFC3339, c.ExpiresAt)
	if err != nil || !until.After(time.Now()) {
		return errors.New("media admission credentials expired")
	}
	return nil
}
func (c *client) updateViewer(participant *lksdk.RemoteParticipant, present bool) {
	id := participant.Identity()
	c.mu.Lock()
	if c.closed || !strings.HasPrefix(id, "viewer:") || !strings.HasSuffix(id, ":"+c.session) || len(id) > 512 {
		c.mu.Unlock()
		return
	}
	if present {
		if len(c.viewers) < 8 {
			c.viewers[id] = struct{}{}
		}
	} else {
		delete(c.viewers, id)
	}
	count := len(c.viewers)
	callback := c.options.OnViewers
	c.mu.Unlock()
	if callback != nil {
		callback(count)
	}
}
func (c *client) Join(ctx context.Context, credentials cubee.SessionCredentials) error {
	if err := validateCredentials(credentials); err != nil {
		return err
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	callback := lksdk.NewRoomCallback()
	callback.OnParticipantConnected = func(p *lksdk.RemoteParticipant) { c.updateViewer(p, true) }
	callback.OnParticipantDisconnected = func(p *lksdk.RemoteParticipant) { c.updateViewer(p, false) }
	failed := func() {
		if c.options.OnDisconnected != nil {
			c.options.OnDisconnected()
		}
	}
	callback.OnDisconnected = failed
	callback.OnReconnecting = failed
	room := lksdk.NewRoom(callback)
	c.mu.Lock()
	if c.closed || c.room != nil {
		c.mu.Unlock()
		room.Disconnect()
		return errors.New("media connection already used")
	}
	c.room = room
	c.session = credentials.SessionID
	c.mu.Unlock()
	done := make(chan error, 1)
	go func() {
		done <- room.JoinWithToken(credentials.LiveKitURL, credentials.Token, lksdk.WithAutoSubscribe(false), lksdk.WithConnectTimeout(10*time.Second), lksdk.WithRetransmitBufferSize(128))
	}()
	select {
	case <-ctx.Done():
		c.Close()
		<-done
		room.Disconnect()
		return ctx.Err()
	case err := <-done:
		if err != nil {
			c.Close()
			return errors.New("LiveKit authenticated join failed")
		}
	}
	if err := ctx.Err(); err != nil {
		c.Close()
		return err
	}
	if room.Name() != credentials.Room || room.LocalParticipant.Identity() != credentials.Identity {
		c.Close()
		return errors.New("LiveKit room or identity mismatch")
	}
	track, err := lksdk.NewLocalSampleTrack(webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeH264, ClockRate: 90000, SDPFmtpLine: fmt.Sprintf("level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=%s", c.options.H264Profile)}, lksdk.WithRTCPHandler(func(packet rtcp.Packet) {
		switch packet.(type) {
		case *rtcp.PictureLossIndication, *rtcp.FullIntraRequest:
			if c.options.OnKeyframeRequest != nil {
				_ = c.options.OnKeyframeRequest()
			}
		}
	}))
	if err != nil {
		c.Close()
		return errors.New("cannot construct encoded H264 track")
	}
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		track.Close()
		room.Disconnect()
		return ErrDisconnected
	}
	c.track = track
	c.mu.Unlock()
	_, err = room.LocalParticipant.PublishTrack(track, &lksdk.TrackPublicationOptions{Name: "ipc-camera", Source: livekit.TrackSource_CAMERA, VideoWidth: 1280, VideoHeight: 720})
	if err != nil {
		c.Close()
		return errors.New("H264 track publication failed")
	}
	ticker := time.NewTicker(25 * time.Millisecond)
	defer ticker.Stop()
	for {
		pc := room.LocalParticipant.GetPublisherPeerConnection()
		if pc != nil && pc.ConnectionState() == webrtc.PeerConnectionStateConnected && track.IsBound() {
			break
		}
		select {
		case <-ctx.Done():
			c.Close()
			return ctx.Err()
		case <-ticker.C:
		}
	}
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return ErrDisconnected
	}
	c.joined = true
	c.mu.Unlock()
	for _, p := range room.GetRemoteParticipants() {
		c.updateViewer(p, true)
	}
	return nil
}
func (c *client) PublishH264(ctx context.Context, frame media.Frame) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	key, _, err := media.InspectH264(frame.Payload)
	if err != nil || frame.Kind != media.H264 || frame.Width != 1280 || frame.Height != 720 || frame.DurationUS == 0 {
		return errors.New("invalid complete H264 sample")
	}
	c.mu.Lock()
	if c.closed || !c.joined || c.track == nil || !c.track.IsBound() {
		c.mu.Unlock()
		return ErrDisconnected
	}
	pc := c.room.LocalParticipant.GetPublisherPeerConnection()
	if pc == nil || pc.ConnectionState() != webrtc.PeerConnectionStateConnected {
		c.mu.Unlock()
		return ErrDisconnected
	}
	if c.firstPTS == 0 {
		if !key {
			c.mu.Unlock()
			return errors.New("first H264 sample must be a recoverable IDR")
		}
		c.firstPTS = frame.TimestampUS
	}
	if c.lastPTS != 0 && frame.TimestampUS <= c.lastPTS {
		c.mu.Unlock()
		return errors.New("non-monotonic H264 timestamp")
	}
	delta := frame.TimestampUS - c.firstPTS
	timestamp := c.base + uint32(delta/1000*90+delta%1000*90/1000)
	track := c.track
	c.mu.Unlock()
	if err := track.WriteSample(sample.Sample{Data: frame.Payload, Duration: time.Duration(frame.DurationUS) * time.Microsecond, PacketTimestamp: timestamp}, nil); err != nil {
		return errors.New("encoded H264 sample transmission failed")
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return ErrDisconnected
	}
	c.lastPTS = frame.TimestampUS
	return nil
}
func (c *client) PublishOpus(context.Context, media.Frame) error { return ErrNotImplemented }
func (c *client) Close() error {
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return nil
	}
	c.closed = true
	c.joined = false
	track := c.track
	room := c.room
	c.mu.Unlock()
	if room != nil {
		room.Disconnect()
	}
	if track != nil {
		_ = track.Close()
	}
	return nil
}
