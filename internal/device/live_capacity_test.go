package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
)

func sequencedCommand(n int, kind, payload string) cubee.Envelope {
	e := liveCommand(fmt.Sprintf("command-%d", n), kind, payload)
	stamp := cubee.Seconds(1794844800 + n)
	e.Timestamp = &stamp
	return e
}

func requireLiveCommand(t *testing.T, l *liveCoordinator, f *liveCaptureClient, e cubee.Envelope, code string) []byte {
	t.Helper()
	before := len(f.sent)
	handled, err := l.command(context.Background(), f, e)
	if !handled || err != nil || len(f.sent) <= before {
		t.Fatalf("command %q: handled=%t err=%v acknowledgements=%d", e.RequestID, handled, err, len(f.sent)-before)
	}
	raw := f.sent[len(f.sent)-1].Payload
	var ack cubee.CommandAck
	if err := json.Unmarshal(raw, &ack); err != nil || ack.Code != code || ack.RequestID != e.RequestID || ack.OK != (code == "DONE" || code == "ACCEPTED") {
		t.Fatalf("unexpected command result: %s", raw)
	}
	return append([]byte(nil), raw...)
}

func TestLiveCompletedHistoryContinuesPast128AndRestart(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	first := sequencedCommand(0, "writeProperty", `{"identifier":"cameraEnabled","value":true}`)
	requireLiveCommand(t, l, f, first, "DONE")
	for n := 1; n <= 512; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"finished"}`), "DONE")
		if len(l.journal.Commands) > maxLiveCommands || len(l.journal.Outbox) != 0 {
			t.Fatal("unbounded history or unconfirmed normal result")
		}
	}
	last := sequencedCommand(512, "stopLive", `{"sessionId":"finished"}`)
	expected := append([]byte(nil), l.journal.find(last.RequestID).Ack...)
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	if err = l.connected(context.Background(), f); err != nil {
		t.Fatal(err)
	}
	if len(journal.Commands) != maxLiveCommands || journal.RetiredThrough == 0 || journal.find(first.RequestID) != nil {
		t.Fatal("history not reclaimed or replay boundary not durable")
	}
	if actual := requireLiveCommand(t, l, f, last, "DONE"); !bytes.Equal(actual, expected) {
		t.Fatal("retained duplicate did not replay exact durable result")
	}
	requireLiveCommand(t, l, f, first, "BUSY")
	if journal.find(first.RequestID) != nil || l.changing {
		t.Fatal("retired property command was executed again")
	}
	requireLiveCommand(t, l, f, sequencedCommand(513, "stopLive", `{"sessionId":"finished"}`), "DONE")
	info, err := os.Stat(journal.path)
	if err != nil || info.Size() > maxLiveStateBytes || info.Mode().Perm() != 0600 {
		t.Fatal("journal exceeded private storage budget")
	}
}

func TestLiveRecyclingProtectsPendingUnconfirmedAndActiveViewing(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	pending := sequencedCommand(0, "startLive", `{"sessionId":"preparing"}`)
	active := sequencedCommand(1, "startLive", `{"sessionId":"active"}`)
	if err := l.journal.record(pending, "preparing", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.record(active, "active", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.finish(active.RequestID, true, "DONE"); err != nil {
		t.Fatal(err)
	}
	if err := l.flush(context.Background(), f); err != nil {
		t.Fatal(err)
	}
	for n := 2; n < maxLiveCommands; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"other"}`), "DONE")
	}
	unconfirmed := l.journal.find("command-2")
	queued := append([]byte(nil), unconfirmed.Ack...)
	if err := l.journal.enqueue(queued); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.record(sequencedCommand(128, "stopLive", `{"sessionId":"other"}`), "other", true, "DONE"); err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{pending.RequestID, active.RequestID, unconfirmed.ID} {
		if l.journal.find(id) == nil {
			t.Fatalf("protected command %q evicted", id)
		}
	}
	if l.journal.find("command-3") != nil || !bytes.Equal(l.journal.Outbox[0], queued) || !l.journal.find(pending.RequestID).Pending {
		t.Fatal("incorrect victim or lost pending/queued acknowledgement")
	}
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	if err = l.connected(context.Background(), f); err != nil {
		t.Fatal(err)
	}
	if !journal.isClosed("active") || !journal.isClosed("preparing") || journal.find(pending.RequestID).Pending {
		t.Fatal("restart failed to close old viewings and finalize pending commands")
	}
	if got := journal.find(active.RequestID); !bytes.Contains(got.Ack, []byte(`"DONE"`)) {
		t.Fatal("restart rewrote completed viewing result")
	}
}

func TestLiveProtectedFullHistoryReturnsBusyAndKeepsServing(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	for n := 0; n < maxLiveCommands; n++ {
		e := sequencedCommand(n, "startLive", fmt.Sprintf(`{"sessionId":"view-%d"}`, n))
		if err := l.journal.record(e, fmt.Sprintf("view-%d", n), true, "DONE"); err != nil {
			t.Fatal(err)
		}
		if err := l.flush(context.Background(), f); err != nil {
			t.Fatal(err)
		}
	}
	before, _ := json.Marshal(l.journal)
	requireLiveCommand(t, l, f, sequencedCommand(128, "stopLive", `{"sessionId":"other"}`), "BUSY")
	after, _ := json.Marshal(l.journal)
	if !bytes.Equal(before, after) {
		t.Fatal("full protected history was mutated")
	}
	old := sequencedCommand(0, "startLive", `{"sessionId":"view-0"}`)
	expected := append([]byte(nil), l.journal.find(old.RequestID).Ack...)
	if got := requireLiveCommand(t, l, f, old, "DONE"); !bytes.Equal(got, expected) {
		t.Fatal("full history broke duplicate replay")
	}
	l.journal.closeSession("view-0")
	requireLiveCommand(t, l, f, sequencedCommand(129, "stopLive", `{"sessionId":"other"}`), "DONE")
	requireLiveCommand(t, l, f, old, "BUSY")
}

func TestLiveAcknowledgementCapacityReservesFinalResults(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	for n := 0; n < maxLiveOutbox/2; n++ {
		if err := l.journal.record(sequencedCommand(n, "stopLive", `{"sessionId":"x"}`), "x", true, "ACCEPTED"); err != nil {
			t.Fatal(err)
		}
	}
	before, _ := json.Marshal(l.journal)
	requireLiveCommand(t, l, f, sequencedCommand(128, "stopLive", `{"sessionId":"x"}`), "BUSY")
	after, _ := json.Marshal(l.journal)
	if !bytes.Equal(before, after) {
		t.Fatal("reserved final result slots consumed by new action")
	}
	for n := 0; n < maxLiveOutbox/2; n++ {
		if err := l.journal.finish(fmt.Sprintf("command-%d", n), true, "DONE"); err != nil {
			t.Fatal(err)
		}
	}
	if len(l.journal.Outbox) != maxLiveOutbox || l.journal.pendingCount() != 0 {
		t.Fatal("missing accepted/final result")
	}
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	f.sent = nil
	requireLiveCommand(t, l, f, sequencedCommand(0, "stopLive", `{"sessionId":"x"}`), "DONE")
	if len(f.sent) != maxLiveOutbox+1 || len(journal.Outbox) != 0 {
		t.Fatal("full outbox lost results or duplicate could not drain it")
	}
	for n := 0; n < maxLiveOutbox/2; n++ {
		var accepted, final cubee.CommandAck
		json.Unmarshal(f.sent[n].Payload, &accepted)
		json.Unmarshal(f.sent[n+maxLiveOutbox/2].Payload, &final)
		if accepted.RequestID != final.RequestID || accepted.Code != "ACCEPTED" || final.Code != "DONE" {
			t.Fatal("ACK phases reordered")
		}
	}
	requireLiveCommand(t, l, f, sequencedCommand(129, "stopLive", `{"sessionId":"x"}`), "DONE")
}

func TestLiveLegacyJournalMigrationKeepsRetiredRequestIDs(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	for n := 0; n < maxLiveCommands; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"old"}`), "DONE")
		l.journal.Commands[n].IssuedAt = 0
	}
	l.journal.SchemaVersion = 1
	if err := l.journal.save(); err != nil {
		t.Fatal(err)
	}
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil || journal.SchemaVersion != 2 {
		t.Fatalf("migration failed: %v", err)
	}
	l.journal = journal
	for n := maxLiveCommands; n < maxLiveCommands*3; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"new"}`), "DONE")
	}
	journal, err = loadLiveJournal(journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	if len(journal.LegacyRetired) != maxLiveCommands {
		t.Fatal("legacy replay guards lost")
	}
	replay := sequencedCommand(0, "stopLive", `{"sessionId":"old"}`)
	stamp := cubee.Seconds(253402300799)
	replay.Timestamp = &stamp
	requireLiveCommand(t, l, f, replay, "BUSY")
	if journal.find(replay.RequestID) != nil {
		t.Fatal("legacy request executed after eviction and restart")
	}
}

func TestLiveSameSecondSaturationAndOutOfOrderReplay(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	stamp := cubee.Seconds(1794844800)
	for n := 0; n < maxLiveCommands; n++ {
		e := sequencedCommand(n, "stopLive", `{"sessionId":"old"}`)
		e.Timestamp = &stamp
		requireLiveCommand(t, l, f, e, "DONE")
	}
	next := sequencedCommand(128, "stopLive", `{"sessionId":"old"}`)
	next.Timestamp = &stamp
	requireLiveCommand(t, l, f, next, "BUSY")
	later := sequencedCommand(129, "stopLive", `{"sessionId":"old"}`)
	requireLiveCommand(t, l, f, later, "DONE")
	requireLiveCommand(t, l, f, next, "BUSY")
	retained := sequencedCommand(1, "stopLive", `{"sessionId":"old"}`)
	retained.Timestamp = &stamp
	requireLiveCommand(t, l, f, retained, "DONE")
	retained.Payload = json.RawMessage(`{"sessionId":"different"}`)
	requireLiveCommand(t, l, f, retained, "BAD_PAYLOAD")
	requireLiveCommand(t, l, f, sequencedCommand(130, "stopLive", `{"sessionId":"new"}`), "DONE")
}

func TestLiveJournalByteCapacityRejectsBeforeMutation(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	rejected := false
	for n := 0; n < maxLiveCommands; n++ {
		e := sequencedCommand(n, "stopLive", `{"sessionId":"old"}`)
		e.RequestID = strings.Repeat("\x01", 140) + fmt.Sprintf("-%d", n)
		session := strings.Repeat("\"", 128)
		e.Payload, _ = json.Marshal(map[string]string{"sessionId": session})
		before, _ := json.Marshal(l.journal)
		err := l.journal.record(e, session, true, "DONE")
		if errors.Is(err, errControlCapacity) {
			after, _ := json.Marshal(l.journal)
			if !bytes.Equal(before, after) {
				t.Fatal("byte-budget rejection mutated committed state")
			}
			requireLiveCommand(t, l, f, e, "BUSY")
			rejected = true
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		if _, err := loadLiveJournal(l.journal.path); err != nil {
			t.Fatal(err)
		}
		if err = l.flush(context.Background(), f); err != nil {
			t.Fatal(err)
		}
	}
	if !rejected {
		t.Fatal("fixture did not exercise byte budget")
	}
	requireLiveCommand(t, l, f, sequencedCommand(129, "stopLive", `{"sessionId":"small"}`), "DONE")
}

func TestLivePersistenceFailureStillStopsBeforeAction(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	parent := filepath.Join(t.TempDir(), "not-directory")
	if err := os.WriteFile(parent, []byte("x"), 0600); err != nil {
		t.Fatal(err)
	}
	l.journal.path = filepath.Join(parent, "journal.json")
	handled, err := l.command(context.Background(), f, sequencedCommand(1, "writeProperty", `{"identifier":"cameraEnabled","value":false}`))
	if !handled || !errors.Is(err, errControlState) || l.changing || len(f.sent) != 0 || len(l.journal.Commands) != 0 {
		t.Fatal("real storage failure was downgraded or action admitted")
	}
}
