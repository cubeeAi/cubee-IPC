package device

import (
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

const (
	// storageFormatEventBudget 预留三个有界进度包和新卷身份。
	storageFormatEventBudget = 6 * 1024
	formatEventID            = "storageFormatProgress"
)

// storageFormatJob 只存卡外。DONE 后根据持久阶段恢复验证，不能重新擦除介质。
type storageFormatJob struct {
	Stage   string                 `json:"stage,omitempty"`
	Old     string                 `json:"oldVolumeId,omitempty"`
	Cutoff  string                 `json:"formatCutoffAt,omitempty"`
	New     *storage.MountIdentity `json:"newMount,omitempty"`
	Reports []json.RawMessage      `json:"reports,omitempty"`
}

// finished 决定是否释放介质操作限制。未确认的终态包仍留在日志。
func (j *storageFormatJob) finished() bool { return j.Stage == "succeeded" || j.Stage == "failed" }

// storageFormatProgress 是正式事件载荷。仅在设备确认的新卷上报告成功。
type storageFormatProgress struct {
	OperationID string `json:"operationId"`
	StorageID   string `json:"storageId"`
	Stage       string `json:"stage"`
	OldVolume   string `json:"oldVolumeId,omitempty"`
	NewVolume   string `json:"newVolumeId,omitempty"`
	Failure     string `json:"failureReason,omitempty"`
	Cutoff      string `json:"formatCutoffAt,omitempty"`
}

// storageFormatEvent 保留原事件时间和去重身份，重连时直接重发字节。
type storageFormatEvent struct {
	EventID   string                `json:"eventId"`
	MessageID string                `json:"messageId"`
	Type      string                `json:"eventType"`
	Timestamp int64                 `json:"timestamp"`
	Params    storageFormatProgress `json:"params"`
}

// formatMessageID 同一 reqId 的每个阶段只生成一个有界事件身份。
func formatMessageID(id, stage string) string {
	return fmt.Sprintf("format-%x:%s", sha256.Sum256([]byte(id)), stage)
}

// validStoredFormat 校验已保存的状态和未确认进度包。ACK 语义由通用日志校验。
func validStoredFormat(cmd savedLiveCommand) bool {
	j := cmd.Format
	if j == nil {
		return !cmd.Pending
	}
	if len(j.Reports) > 3 || (j.Old != "" && !storage.ValidVolumeID(j.Old)) ||
		(j.Old != "") != (j.Cutoff != "") {
		return false
	}
	if j.Cutoff != "" {
		stamp, err := time.Parse(mediaUTCMillis, j.Cutoff)
		if err != nil || stamp.UTC().Format(mediaUTCMillis) != j.Cutoff {
			return false
		}
	}
	switch j.Stage {
	case "":
		return j.Old == "" && j.New == nil && len(j.Reports) == 0
	case "formatting":
		if j.Old == "" || j.New != nil {
			return false
		}
	case "verifying", "succeeded":
		if j.Old == "" || j.New == nil || !storage.ValidVolumeID(j.New.VolumeID) {
			return false
		}
	case "failed":
	default:
		return false
	}
	if cmd.Pending {
		return false
	}
	last := 0
	for i, raw := range j.Reports {
		var event storageFormatEvent
		if len(raw) > 1536 || json.Unmarshal(raw, &event) != nil || event.EventID != formatEventID ||
			event.Type != "info" || event.Timestamp <= 0 || event.Params.OperationID != cmd.ID ||
			event.Params.StorageID != "sd0" || event.MessageID != formatMessageID(cmd.ID, event.Params.Stage) ||
			(i == len(j.Reports)-1 && event.Params.Stage != j.Stage) {
			return false
		}
		p := event.Params
		if p.OldVolume != j.Old {
			return false
		}
		rank := 0
		switch p.Stage {
		case "formatting":
			rank = 1
		case "verifying":
			rank = 2
		case "succeeded":
			rank = 3
			if j.New == nil || p.NewVolume != j.New.VolumeID || p.Cutoff != j.Cutoff {
				return false
			}
		case "failed":
			rank = 3
			if !validDeletionText(p.Failure, 128) {
				return false
			}
		}
		if rank <= last || (p.Stage != "succeeded" && (p.NewVolume != "" || p.Cutoff != "")) ||
			(p.Stage != "failed" && p.Failure != "") {
			return false
		}
		last = rank
	}
	return true
}

// registerFormat 只在无并发介质写入时接纳已校验的 sd0 操作。调用者持日志锁。
func (d *deletionService) registerFormat(e cubee.Envelope, coordinatorBusy bool) (string, error) {
	var p struct {
		Storage string `json:"storageId"`
	}
	code := "ACCEPTED"
	var job *storageFormatJob
	switch {
	case len(e.MediaConnection) != 0 || cubee.DecodeJSON(e.Payload, &p) != nil || !validDeletionText(p.Storage, 32):
		code = "BAD_PAYLOAD"
	case p.Storage != "sd0":
		code = "STORAGE_UNAVAILABLE"
	case coordinatorBusy:
		return "BUSY", nil
	default:
		for _, c := range d.journal.Commands {
			if c.Format != nil || (c.Deletion != nil && c.Deletion.Processed < len(c.Deletion.Payload.RecordingIDs)) {
				return "BUSY", nil
			}
		}
		job = &storageFormatJob{}
	}
	err := d.journal.recordStorageJob(e, "", job != nil, code, nil, job)
	if err == nil {
		if job != nil && d.warmCancel != nil {
			d.warmCancel()
		}
		notifyDeletion(d.send)
	}
	return "", err
}

// allowStorageWarmup 将独立只读预热与格式化接单互斥，释放已有读引用后正常卸载。
func (d *deletionService) allowStorageWarmup(ctx context.Context) (context.Context, context.CancelFunc) {
	if d == nil {
		return context.WithCancel(ctx)
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.formatActive() {
		return nil, nil
	}
	warm, cancel := context.WithCancel(ctx)
	d.warmCancel = cancel
	return warm, func() {
		cancel()
		d.mu.Lock()
		d.warmCancel = nil
		d.mu.Unlock()
	}
}

// formatActive 返回已提交且未结束的格式化操作。调用者持任务锁。
func (d *deletionService) formatActive() bool {
	for _, cmd := range d.journal.Commands {
		if cmd.Format != nil && !cmd.Format.finished() {
			return true
		}
	}
	return false
}

// formatting 为控制和后台读者检查当前介质是否可开启新工作。
func (d *deletionService) formatting() bool {
	if d == nil {
		return false
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.formatActive()
}

// currentMount 只把本机格式化确认的新卷绑定回原登记的同一块卡和分区。
func (d *deletionService) currentMount(configured storage.MountIdentity) storage.MountIdentity {
	d.mu.Lock()
	defer d.mu.Unlock()
	if m := d.journal.FormattedMount; m != nil && strings.EqualFold(configured.CardCID, m.CardCID) &&
		configured.StartSector == m.StartSector && configured.Sectors == m.Sectors {
		configured.VolumeID = m.VolumeID
	}
	return configured
}

// advanceFormat 在唯一磁盘工作者接管后保存 DONE，再安排进度和实际介质操作。
func (d *deletionService) advanceFormat(ctx context.Context, id string, pending bool, job storageFormatJob) bool {
	if !pending {
		// 重启可能发生在任何一条磁盘指令后。只有已登记的新卷可继续验证。
		if job.Stage == "verifying" && job.New != nil {
			err := d.verifyFormat(ctx, *job.New)
			return ctx.Err() == nil && d.finishFormat(id, err, "VERIFY_FAILED")
		}
		return ctx.Err() == nil && d.finishFormat(id, errors.New("format operation interrupted"), "INTERRUPTED")
	}
	d.mu.Lock()
	if d.failure != nil {
		d.mu.Unlock()
		return false
	}
	d.failure = d.journal.finish(id, true, "DONE")
	ok := d.failure == nil
	d.mu.Unlock()
	if !ok {
		return false
	}
	notifyDeletion(d.send)
	err := d.executeFormat(ctx, func(stage string, identity storage.MountIdentity) error {
		return d.saveFormatStage(id, stage, identity, "")
	})
	return ctx.Err() == nil && d.finishFormat(id, err, "FORMAT_FAILED")
}

// finishFormat 发布业务终态，失败原因不包含设备路径或工具输出。
func (d *deletionService) finishFormat(id string, failure error, reason string) bool {
	stage := "succeeded"
	if failure != nil {
		slog.Warn("storage format did not complete", "error", failure)
		stage = "failed"
	} else {
		reason = ""
	}
	return d.saveFormatStage(id, stage, storage.MountIdentity{}, reason) == nil
}

// saveFormatStage 按顺序持久提交冻结的阶段报文和必要的卡身份，再通知网络工作者。
func (d *deletionService) saveFormatStage(id, stage string, identity storage.MountIdentity, reason string) error {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.failure != nil {
		return d.failure
	}
	job := d.journal.find(id).Format
	now := time.Now()
	switch stage {
	case "formatting":
		job.Old = identity.VolumeID
		job.Cutoff = now.UTC().Format(mediaUTCMillis)
	case "verifying":
		job.New = &identity
		d.journal.FormattedMount = &identity
	}
	p := storageFormatProgress{OperationID: id, StorageID: "sd0", Stage: stage, OldVolume: job.Old, Failure: reason}
	if stage == "succeeded" {
		if job.New == nil {
			return errors.New("format success requires a verified new volume")
		}
		p.NewVolume, p.Cutoff = job.New.VolumeID, job.Cutoff
	}
	raw, err := json.Marshal(storageFormatEvent{formatEventID, formatMessageID(id, stage), "info", now.UnixMilli(), p})
	if err != nil || len(raw) > 1536 {
		d.failure = fmt.Errorf("%w: storage format event exceeds protocol budget", errControlState)
		return d.failure
	}
	job.Stage = stage
	job.Reports = append(job.Reports, raw)
	d.failure = d.journal.save()
	if d.failure == nil {
		notifyDeletion(d.send)
	}
	return d.failure
}

// withFormatStorage 暂停录像、归还持久目录的排他锁并执行介质操作。
// 正常维护与失败退出都恢复此前的录像意图，摄像头关闭时不启动采集。
func (l *liveCoordinator) withFormatStorage(ctx context.Context, execute func(context.Context) (storage.Report, error)) error {
	task, cancel := context.WithTimeout(ctx, 3*time.Minute)
	defer cancel()
	if runner := l.recording.Load(); runner != nil {
		resume := runner.Allowed()
		if resume {
			defer func() {
				if ctx.Err() == nil {
					if err := runner.SetAllowed(ctx, true); err != nil {
						slog.Warn("recording resume after storage maintenance failed", "error", err)
					}
				}
			}()
		}
		stop, stopCancel := context.WithTimeout(task, 15*time.Second)
		carried, err := runner.Pause(stop)
		stopCancel()
		if err != nil {
			return err
		}
		if carried != nil {
			if err = carried.Close(); err != nil {
				return err
			}
		}
	}
	if err := l.standbyStore.Release(); err != nil {
		return err
	}
	report, err := execute(task)
	if err != nil {
		return err
	}
	select {
	case l.events <- liveEvent{kind: "storage", storage: []storageProperty{storageTelemetry(report, nil)}}:
	default: // 周期观察者仍会刷新当前存储属性。
	}
	return nil
}
