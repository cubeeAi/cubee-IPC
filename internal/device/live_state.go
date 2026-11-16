package device

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
)

var errControlState = errors.New("durable control state unavailable")

const maxLiveCommands = 128
const maxLiveOutbox = 64
const maxLiveStateBytes = 256 * 1024

type savedLiveCommand struct {
	ID          string          `json:"id"`
	Fingerprint string          `json:"fingerprint"`
	Kind        string          `json:"kind"`
	Session     string          `json:"session,omitempty"`
	Pending     bool            `json:"pending"`
	Updated     int64           `json:"updated"`
	Ack         json.RawMessage `json:"ack"`
}
type liveJournal struct {
	SchemaVersion int                `json:"schemaVersion"`
	CameraAllowed bool               `json:"cameraAllowed"`
	Commands      []savedLiveCommand `json:"commands"`
	Closed        []string           `json:"closed"`
	Outbox        []json.RawMessage  `json:"outbox"`
	path          string
}

func loadLiveJournal(path string) (*liveJournal, error) {
	if !filepath.IsAbs(path) {
		return nil, errors.New("absolute control_state_file is required for live commands")
	}
	journal := &liveJournal{SchemaVersion: 1, CameraAllowed: true, path: path}
	file, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return journal, nil
	}
	if err != nil {
		return nil, errors.New("cannot open control journal")
	}
	data, readErr := io.ReadAll(io.LimitReader(file, maxLiveStateBytes+1))
	closeErr := file.Close()
	if readErr != nil || closeErr != nil || len(data) > maxLiveStateBytes {
		return nil, errors.New("cannot read bounded control journal")
	}
	if err := cubee.DecodeJSON(data, journal); err != nil || journal.SchemaVersion != 1 || len(journal.Commands) > maxLiveCommands || len(journal.Outbox) > maxLiveOutbox || len(journal.Closed) > 512 {
		return nil, errors.New("invalid control journal")
	}
	journal.path = path
	seen := make(map[string]bool)
	for _, c := range journal.Commands {
		if len(c.ID) == 0 || len(c.ID) > 256 || seen[c.ID] || len(c.Fingerprint) != 64 || len(c.Kind) > 64 || len(c.Session) > 128 || len(c.Ack) > 1024 {
			return nil, errors.New("invalid saved command")
		}
		var ack cubee.CommandAck
		if err := cubee.DecodeJSON(c.Ack, &ack); err != nil || ack.SchemaVersion != 1 || ack.RequestID != c.ID || len(ack.Code) > 64 || ack.Message != "" {
			return nil, errors.New("invalid stored acknowledgement")
		}
		seen[c.ID] = true
	}
	for _, ack := range journal.Outbox {
		var checked cubee.CommandAck
		if err := cubee.DecodeJSON(ack, &checked); err != nil || checked.SchemaVersion != 1 || len(checked.RequestID) == 0 || len(checked.RequestID) > 256 || len(checked.Code) > 64 || checked.Message != "" {
			return nil, errors.New("invalid acknowledgement outbox input")
		}
		if len(ack) == 0 || len(ack) > 1024 {
			return nil, errors.New("invalid saved acknowledgement")
		}
	}
	return journal, nil
}
func (j *liveJournal) save() error {
	data, err := json.Marshal(j)
	if err != nil || len(data) > maxLiveStateBytes {
		return fmt.Errorf("%w: control journal exceeds budget", errControlState)
	}
	directory := filepath.Dir(j.path)
	if err := os.MkdirAll(directory, 0700); err != nil {
		return fmt.Errorf("%w: cannot create private control state directory", errControlState)
	}
	file, err := os.CreateTemp(directory, ".cubee-control-*")
	if err != nil {
		return fmt.Errorf("%w: cannot create control transaction", errControlState)
	}
	name := file.Name()
	defer os.Remove(name)
	if err := file.Chmod(0600); err != nil {
		file.Close()
		return fmt.Errorf("%w: cannot restrict control transaction", errControlState)
	}
	if _, err = file.Write(data); err == nil {
		err = file.Sync()
	}
	closeErr := file.Close()
	if err != nil || closeErr != nil {
		return fmt.Errorf("%w: cannot persist control transaction", errControlState)
	}
	if err := os.Rename(name, j.path); err != nil {
		return fmt.Errorf("%w: cannot commit control transaction", errControlState)
	}
	dir, err := os.Open(directory)
	if err != nil {
		return fmt.Errorf("%w: cannot open control directory for durability", errControlState)
	}
	syncErr := dir.Sync()
	closeErr = dir.Close()
	if syncErr != nil || closeErr != nil {
		return fmt.Errorf("%w: cannot sync control directory", errControlState)
	}
	return nil
}
func liveFingerprint(e cubee.Envelope) string {
	var compact bytes.Buffer
	if err := json.Compact(&compact, e.Payload); err != nil {
		return ""
	}
	hash := sha256.Sum256(append([]byte(e.Type+"\x00"), compact.Bytes()...))
	return hex.EncodeToString(hash[:])
}
func (j *liveJournal) find(id string) *savedLiveCommand {
	for i := range j.Commands {
		if j.Commands[i].ID == id {
			return &j.Commands[i]
		}
	}
	return nil
}
func (j *liveJournal) ackBytes(id string, ok bool, code string) ([]byte, error) {
	return json.Marshal(cubee.CommandAck{SchemaVersion: 1, RequestID: id, OK: ok, Code: code, Timestamp: time.Now().Unix()})
}
func (j *liveJournal) enqueue(ack []byte) error {
	for _, old := range j.Outbox {
		if bytes.Equal(old, ack) {
			return nil
		}
	}
	if len(j.Outbox) >= maxLiveOutbox {
		return fmt.Errorf("%w: acknowledgement outbox exhausted", errControlState)
	}
	j.Outbox = append(j.Outbox, append([]byte(nil), ack...))
	return nil
}
func (j *liveJournal) record(e cubee.Envelope, session string, ok bool, code string) error {
	if len(j.Outbox) >= maxLiveOutbox {
		return fmt.Errorf("%w: acknowledgement capacity exhausted", errControlState)
	}
	old := j.find(e.RequestID)
	if old == nil {
		if len(j.Commands) >= maxLiveCommands {
			return fmt.Errorf("%w: command capacity exhausted", errControlState)
		}
		j.Commands = append(j.Commands, savedLiveCommand{ID: e.RequestID, Fingerprint: liveFingerprint(e), Kind: e.Type, Session: session})
		old = &j.Commands[len(j.Commands)-1]
	}
	ack, err := j.ackBytes(e.RequestID, ok, code)
	if err != nil {
		return err
	}
	if err := j.enqueue(ack); err != nil {
		return err
	}
	old.Ack = ack
	old.Pending = code == "ACCEPTED" && ok
	old.Updated = time.Now().Unix()
	return j.save()
}
func (j *liveJournal) finish(id string, ok bool, code string) error {
	if len(j.Outbox) >= maxLiveOutbox {
		return fmt.Errorf("%w: acknowledgement capacity exhausted", errControlState)
	}
	old := j.find(id)
	if old == nil {
		return errors.New("cannot finish unknown command")
	}
	if !old.Pending {
		return nil
	}
	ack, err := j.ackBytes(id, ok, code)
	if err != nil {
		return err
	}
	if err := j.enqueue(ack); err != nil {
		return err
	}
	old.Ack = ack
	old.Pending = false
	old.Updated = time.Now().Unix()
	return j.save()
}
func (j *liveJournal) isClosed(session string) bool {
	for _, old := range j.Closed {
		if old == session {
			return true
		}
	}
	return false
}
func (j *liveJournal) closeSession(session string) {
	if session == "" || j.isClosed(session) {
		return
	}
	if len(j.Closed) == 512 {
		j.Closed = j.Closed[1:]
	}
	j.Closed = append(j.Closed, session)
}
func (j *liveJournal) recoverPending() error {
	// Completed admission does not authorize resuming a viewing after restart.
	for _, c := range j.Commands {
		if c.Kind == "startLive" {
			var ack cubee.CommandAck
			if json.Unmarshal(c.Ack, &ack) == nil && ack.OK && (ack.Code == "ACCEPTED" || ack.Code == "DONE") {
				j.closeSession(c.Session)
			}
		}
	}
	if err := j.save(); err != nil {
		return err
	}
	for i := range j.Commands {
		c := j.Commands[i]
		if !c.Pending {
			continue
		}
		if c.Kind == "startLive" {
			j.closeSession(c.Session)
		}
		if err := j.finish(c.ID, false, "SESSION_ENDED"); err != nil {
			return err
		}
	}
	return nil
}
