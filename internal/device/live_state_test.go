package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

type liveCaptureClient struct{ sent []mqtt.Message }

func (f *liveCaptureClient) Connect(context.Context) error { return nil }
func (f *liveCaptureClient) Close() error                  { return nil }
func (f *liveCaptureClient) Messages() <-chan mqtt.Message { return nil }
func (f *liveCaptureClient) Errors() <-chan error          { return nil }
func (f *liveCaptureClient) Publish(_ context.Context, m mqtt.Message) error {
	f.sent = append(f.sent, m)
	return nil
}
func liveCommand(id, kind, payload string) cubee.Envelope {
	stamp := cubee.Seconds(time.Now().Unix())
	return cubee.Envelope{Timestamp: &stamp, SchemaVersion: 1, RequestID: id, Type: kind, Payload: json.RawMessage(payload)}
}
func testLive(t *testing.T) *liveCoordinator {
	t.Helper()
	journal, err := loadLiveJournal(filepath.Join(t.TempDir(), "control.json"))
	if err != nil {
		t.Fatal(err)
	}
	return &liveCoordinator{root: context.Background(), id: "fixture", topics: cubee.DeviceTopics("fixture"), journal: journal, enabled: true, events: make(chan liveEvent, 8), requests: make(map[string]*liveRequest)}
}
func TestLiveJournalRestartKeepsAcceptedThenFinal(t *testing.T) {
	l := testLive(t)
	e := liveCommand("request", "startLive", `{"sessionId":"session"}`)
	if err := l.journal.record(e, "session", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	accepted := append([]byte(nil), l.journal.Outbox[0]...)
	restarted, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	if err = restarted.recoverPending(); err != nil {
		t.Fatal(err)
	}
	if len(restarted.Outbox) != 2 || !bytes.Equal(restarted.Outbox[0], accepted) || !restarted.isClosed("session") {
		t.Fatal("restart lost phase ACK or ended-session guard")
	}
	var final cubee.CommandAck
	if err = json.Unmarshal(restarted.Outbox[1], &final); err != nil || final.OK || final.Code != "SESSION_ENDED" {
		t.Fatal("pending viewing resumed or incorrectly completed")
	}
	info, err := os.Stat(restarted.path)
	if err != nil || info.Mode().Perm() != 0600 {
		t.Fatal("journal not private")
	}
}
func TestLiveBusyReplayAndMatchingStop(t *testing.T) {
	l := testLive(t)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	l.watch = &liveWatch{session: "one", stream: "sub", ctx: ctx, cancel: cancel, done: make(chan struct{})}
	f := &liveCaptureClient{}
	e := liveCommand("second", "startLive", `{"sessionId":"two","streamType":"sub"}`)
	for i := 0; i < 2; i++ {
		if handled, err := l.command(context.Background(), f, e); !handled || err != nil {
			t.Fatal(err)
		}
	}
	if len(f.sent) != 2 || !bytes.Equal(f.sent[0].Payload, f.sent[1].Payload) {
		t.Fatal("duplicate BUSY changed result")
	}
	var ack cubee.CommandAck
	json.Unmarshal(f.sent[0].Payload, &ack)
	if ack.OK || ack.Code != "BUSY" {
		t.Fatal("preparing viewing not counted")
	}
	if _, err := l.command(context.Background(), f, liveCommand("unmatched", "stopLive", `{"sessionId":"two"}`)); err != nil {
		t.Fatal(err)
	}
	if ctx.Err() != nil {
		t.Fatal("unmatched stop ended active viewing")
	}
	if _, err := l.command(context.Background(), f, liveCommand("matched", "stopLive", `{"sessionId":"one"}`)); err != nil {
		t.Fatal(err)
	}
	if ctx.Err() == nil {
		t.Fatal("matching stop did not cancel")
	}
}
func TestLiveJournalCapacityFailsBeforeMutation(t *testing.T) {
	l := testLive(t)
	for i := 0; i < maxLiveOutbox; i++ {
		l.journal.Outbox = append(l.journal.Outbox, []byte("{}"))
	}
	if err := l.journal.record(liveCommand("new", "startLive", `{}`), "x", true, "ACCEPTED"); !errors.Is(err, errControlCapacity) || len(l.journal.Commands) != 0 {
		t.Fatal("capacity failure mutated admission")
	}
}
func TestLiveResponseRequiresBothCorrelationFields(t *testing.T) {
	l := testLive(t)
	request := &liveRequest{kind: "startLiveSession", response: make(chan cubee.Envelope, 1)}
	l.requests["expected"] = request
	l.resolve(cubee.Envelope{RequestID: "old", Type: "startLiveSession"})
	l.resolve(cubee.Envelope{RequestID: "expected", Type: "getConfig"})
	if len(request.response) != 0 {
		t.Fatal("unrelated response accepted")
	}
	l.resolve(cubee.Envelope{RequestID: "expected", Type: "startLiveSession"})
	if len(request.response) != 1 {
		t.Fatal("matching response lost")
	}
}

func TestLiveRestartNeverResumesCompletedViewing(t *testing.T) {
	l := testLive(t)
	e := liveCommand("request", "startLive", `{"sessionId":"finished"}`)
	if err := l.journal.record(e, "finished", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.finish(e.RequestID, true, "DONE"); err != nil {
		t.Fatal(err)
	}
	restarted, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	if err = restarted.recoverPending(); err != nil || !restarted.isClosed("finished") {
		t.Fatal("restart permitted reuse of old authorized viewing")
	}
	var ack cubee.CommandAck
	json.Unmarshal(restarted.find(e.RequestID).Ack, &ack)
	if !ack.OK || ack.Code != "DONE" {
		t.Fatal("restart rewrote completed command history")
	}
}
