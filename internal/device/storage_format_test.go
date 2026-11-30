package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"path/filepath"
	"reflect"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// formatTestIdentities 分离卡的物理身份与格式化后可更换的 FAT 卷号。
func formatTestIdentities() (storage.MountIdentity, storage.MountIdentity) {
	old := storage.MountIdentity{CardCID: "00112233445566778899aabbccddeeff", StartSector: 32768, Sectors: 244244480, VolumeID: "01AB32CD"}
	fresh := old
	fresh.VolumeID = "52BC37DE"
	return old, fresh
}

// TestStorageFormatAcknowledgesStartBeforeProgress 验证真实卡外日志和 MQTT 发布顺序。
// 工作者在接单确认出队前不能触碰卡，DONE 表示启动，最后成功由验证后的事件报告。
func TestStorageFormatAcknowledgesStartBeforeProgress(t *testing.T) {
	old, fresh := formatTestIdentities()
	d, err := loadDeletionService(filepath.Join(t.TempDir(), "storage-journal"))
	if err != nil {
		t.Fatal(err)
	}
	cmd := liveCommand("format-unit", "formatStorage", `{"storageId":"sd0"}`)
	warm, cancelWarm := d.allowStorageWarmup(t.Context())
	defer cancelWarm()
	if code, err := d.registerStorage(cmd, false); code != "" || err != nil {
		t.Fatal(code, err)
	}
	if warm.Err() == nil || d.advance(t.Context(), false) {
		t.Fatal("format reached media before accept publication or left a warmup reader")
	}
	if code, _ := d.register(deletionCommand(t, "won't-delete-during-format", 1)); code != "BUSY" {
		t.Fatal("deletion admitted during formatting", code)
	}
	d.executeFormat = func(ctx context.Context, advance func(string, storage.MountIdentity) error) error {
		if err := advance("formatting", old); err != nil {
			return err
		}
		return advance("verifying", fresh)
	}
	root, stop := context.WithCancel(t.Context())
	defer func() { stop(); <-d.done }()
	go d.run(root)

	var ordered []string
	var succeeded storageFormatEvent
	topics := cubee.DeviceTopics("unit")
	network, hangup := context.WithTimeout(t.Context(), 3*time.Second)
	defer hangup()
	wire := &deleteWire{publish: func(m mqtt.Message) error {
		if m.QoS != 1 {
			t.Fatal("format used unreliable QoS")
		}
		if m.Topic == topics.CommandAck {
			var ack cubee.CommandAck
			if err := json.Unmarshal(m.Payload, &ack); err != nil || !ack.OK || ack.RequestID != cmd.RequestID {
				t.Fatalf("invalid format ACK: %s", m.Payload)
			}
			ordered = append(ordered, ack.Code)
			return nil
		}
		var event storageFormatEvent
		if err := json.Unmarshal(m.Payload, &event); err != nil || m.Topic != topics.Event ||
			event.Params.OldVolume != old.VolumeID || event.Params.OperationID != cmd.RequestID ||
			event.MessageID != formatMessageID(cmd.RequestID, event.Params.Stage) {
			t.Fatalf("invalid format progress: %s", m.Payload)
		}
		ordered = append(ordered, event.Params.Stage)
		if event.Params.Stage == "succeeded" {
			succeeded = event
			hangup()
		}
		return nil
	}}
	if err := d.sendPending(network, wire, topics); !errors.Is(err, context.Canceled) {
		t.Fatal("send did not reach terminal progress", err)
	}
	if !reflect.DeepEqual(ordered, []string{"ACCEPTED", "DONE", "formatting", "verifying", "succeeded"}) {
		t.Fatalf("unexpected stages: %v", ordered)
	}
	if _, err := time.Parse(mediaUTCMillis, succeeded.Params.Cutoff); err != nil || succeeded.Params.NewVolume != fresh.VolumeID {
		t.Fatalf("new volume or cutoff missing: %+v", succeeded.Params)
	}
	if d.currentMount(old) != fresh || d.formatting() {
		t.Fatal("formatted card state did not resume normal access")
	}
	if code, err := d.registerStorage(cmd, true); code != "" || err != nil {
		t.Fatal("duplicate command did not replay original DONE", code, err)
	}
	d.mu.Lock()
	if saved := d.journal.find(cmd.RequestID); saved.Format != nil || !bytes.Contains(saved.Ack, []byte("DONE")) {
		t.Fatal("duplicate command created another format")
	}
	d.mu.Unlock()
}

// TestStorageFormatRecoveryNeverRepeatsWipe 恢复已开始的命令时只尝试确认持久的新卷，
// 其它不确定阶段报告中断。任务恢复以实际重读卡外文件为起点。
func TestStorageFormatRecoveryNeverRepeatsWipe(t *testing.T) {
	old, fresh := formatTestIdentities()
	for _, verifying := range []bool{false, true} {
		name := "interrupted"
		if verifying {
			name = "verifying"
		}
		t.Run(name, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "storage-journal")
			d, err := loadDeletionService(path)
			if err != nil {
				t.Fatal(err)
			}
			cmd := liveCommand("format-resume", "formatStorage", `{"storageId":"sd0"}`)
			if code, err := d.registerStorage(cmd, false); err != nil || code != "" {
				t.Fatal(code, err)
			}
			if err := d.journal.finish(cmd.RequestID, true, "DONE"); err != nil {
				t.Fatal(err)
			}
			if err := d.saveFormatStage(cmd.RequestID, "formatting", old, ""); err != nil {
				t.Fatal(err)
			}
			if verifying {
				if err := d.saveFormatStage(cmd.RequestID, "verifying", fresh, ""); err != nil {
					t.Fatal(err)
				}
			}
			// 两条已确认的应答被正常出队；阶段报告仍留在持久发件箱中。
			d.journal.Outbox = nil
			if err := d.journal.save(); err != nil {
				t.Fatal(err)
			}
			d, err = loadDeletionService(path)
			if err != nil {
				t.Fatal(err)
			}
			d.verifyFormat = func(_ context.Context, identity storage.MountIdentity) error {
				if !verifying || identity != fresh {
					t.Fatal("format recovery selected an unverified card", identity)
				}
				return nil
			}
			// executeFormat 未安装测试替身。恢复路径一旦试图擦除即失败。
			if !d.advance(t.Context(), false) {
				t.Fatal("format recovery did not produce a terminal phase")
			}
			job := d.journal.find(cmd.RequestID).Format
			want := "failed"
			if verifying {
				want = "succeeded"
			}
			if job.Stage != want || !validStoredFormat(*d.journal.find(cmd.RequestID)) {
				t.Fatalf("recovered phase=%s, want %s", job.Stage, want)
			}
		})
	}
}
