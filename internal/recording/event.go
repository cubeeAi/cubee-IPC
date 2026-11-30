package recording

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"io"
	"os"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// activeEventFile 是持有目录写锁者的单一事务记录。即使在两个物理文件之间断电，
// 也能区分需要收口的事件与已经确认、仅剩部分媒体的历史事件。
const activeEventFile = "active-event"

// lastEventFile 记录最近一次收口的唯一 ID，让未共享内存目录的只读者识别并发发布。
const lastEventFile = "last-event"

// newRecordingID 分配独立于时钟、挂载和物理文件名的 128 位业务身份。
func newRecordingID() (string, error) {
	var random [16]byte                             // 原始熵与编码后的身份长度分开，避免截短十六进制字符串。
	if _, err := rand.Read(random[:]); err != nil { // 取随机数失败时不能退化成时钟派生 ID。
		return "", err
	}
	return "rec-" + hex.EncodeToString(random[:]), nil // 格式与旧全时段的业务身份一致。
}

// readEventMarker 从本地固定事务名称读取单一身份。坏标记是恢复错误，不能另分配身份。
func readEventMarker(dir directory, name string) (string, error) {
	file, err := dir.Open(name, false)  // 文件名由调用者从两个受管常量中选择。
	if errors.Is(err, os.ErrNotExist) { // 只有 ENOENT 表示当前卡上没有这类事务。
		return "", nil
	}
	if err != nil {
		return "", err
	}
	data, err := io.ReadAll(io.LimitReader(file, 37))     // 合法 ID 为 36 字节，多读取一字节检查尾随内容。
	if err = errors.Join(err, file.Close()); err != nil { // 错误路径也归还普通文件句柄。
		return "", err
	}
	// 带触发快照的标记在身份后追加换行与 JSON。目录扫描只读取固定宽度的身份。
	if len(data) == 37 && data[36] == '\n' {
		data = data[:36]
	}
	if !businessID.Match(data) { // 与成员索引共用完整匹配规则。
		return "", errors.New("invalid active recording event")
	}
	return string(data), nil
}

// BeginEvent 在写入首个 GOP 之前调用。同一窗口的重复调用返回原业务身份，延录时长由引擎决定。
// 返回成功前同步事务标记；以后的每个媒体检查点都可在重启后归属同一个事件。
func (s *Store) BeginEvent() (string, error) {
	return s.beginEvent(nil)
}

// beginEvent 在同一次原子替换里持久化身份与可选触发事实。更新失败仍保留上个成功快照。
func (s *Store) beginEvent(trigger *eventTrigger) (string, error) {
	if s.failed || s.options.Mode != "events" {
		return "", errors.New("recording store is not ready for events")
	}
	id := s.eventID
	if id != "" && trigger == nil {
		return id, nil
	}
	if id == "" {
		var err error
		id, err = newRecordingID()
		if err != nil {
			return "", err
		}
	}
	data, err := encodeEventMarker(id, trigger)
	if err != nil {
		return "", err
	}
	tmp := activeEventFile + ".tmp" // 临时名不会被恢复器解释为活动录像。
	if err = s.dir.Remove(tmp); err != nil && !errors.Is(err, os.ErrNotExist) {
		return "", err
	}
	file, err := s.dir.Open(tmp, true) // 排他打开，防止复用上次短写留下的数据。
	if err != nil {
		return "", err
	}
	_, err = file.Write(data) // 首次触发与录制身份一起落盘，避免断电后只剩空窗口。
	if err == nil {
		err = file.Sync() // 发布名字前持久化文件内容。
	}
	if err = errors.Join(err, file.Close()); err != nil {
		return "", err
	}
	if err = s.dir.Rename(tmp, activeEventFile, s.eventID != ""); err != nil { // 只允许当前事务更新本窗口的早期检测。
		return "", err
	}
	if err = s.dir.Sync(); err != nil { // 目录同步完成后标记才能作为媒体归属的前置条件。
		s.failed = true // 标记可能已可见，必须由恢复确定后续动作。
		return "", err
	}
	s.eventID = id
	if trigger != nil {
		s.trigger = *trigger
	}
	return id, nil
}

// eventPart 记录首尾连续区间的内侧边界，用于跨文件扩展回放区间。
// 文件内的缺口仍由该文件的精确 GOP 表定位。目录无需常驻所有分片。
type eventPart struct {
	retired            bool             // 视频已循环淘汰，仅参与逻辑时间和检测事实的冻结。
	id                 string           // 物理 ID 只用于固定目录内定位。
	volumeID           string           // 从已落盘索引取值，即使该成员的媒体已被回收。
	codec              media.VideoCodec // 保留历史缺省值，恢复活动事件仍可重建旧冻结包。
	start, end         int64            // UTC 微秒，右端点属于下一个采样区间。
	headEnd, tailStart int64            // 首个连续区间的右端与末个连续区间的左端。
}

// describeEventPart 只为已完成的非空事件段构建边界；全时段沿用单文件寻址。
func describeEventPart(index Index) *eventPart {
	if index.Mode != "events" || !index.Complete || len(index.Fragments) == 0 { // 没有 GOP 的初始化文件也可能存在完成前的快照。
		return nil
	}
	p := &eventPart{id: index.ID, volumeID: index.VolumeID, codec: index.VideoCodec, start: index.StartUTCUS, end: index.EndUTCUS, headEnd: index.EndUTCUS, tailStart: index.StartUTCUS} // 默认整个文件连续，后续只在遇到真实缺口时修正。
	for n := 1; n < len(index.Fragments); n++ {                                                                                                                                          // 首个分片没有前驱，不参与连续性比较。
		end, start := int64(index.Fragments[n-1].EndUS), int64(index.Fragments[n].StartUS)
		if !ContinuousCoverage(end, start) {
			if p.tailStart == p.start { // 只有首个缺口能够决定最左区间的终点。
				p.headEnd = p.start + end
			}
			p.tailStart = p.start + start // 用最后一次遇到的缺口确定可向后段连接的尾区间。
		}
	}
	return p
}

// EndEvent 在引擎冲洗最后一个 GOP 并收回异步写者后调用。先发布全部媒体，再落可靠发件箱，
// 最后推进完成标记。空事件没有已提交事实，正常清除标记；没有活动事件时可安全重试。
func (s *Store) EndEvent(reason string) error {
	return s.endEvent(nil, reason)
}

// endEvent 仅在开卡恢复时服从恢复上下文。正常停录可能已经取消采集，仍须提交已有的媒体事实。
func (s *Store) endEvent(ctx context.Context, reason string) (err error) {
	if s.eventID == "" { // 允许停录、引擎收口和 Close 连续调用。
		return nil
	}
	defer func() {
		if err != nil {
			s.failed = true // 任一中间状态均交给同一套开卡恢复，不在活跃写者上继续追加。
		}
	}()
	if err = s.Finish(reason); err != nil { // 此后所有成员都有可独立复核的媒体与完整索引。
		return err
	}
	var parts []eventPart            // 按值复制时间摘要；目录发布后不借用历史切片。
	for _, clip := range s.history { // 历史排序同时用于循环回收和事件成员顺序。
		if clip.logical == s.eventID {
			if clip.event == nil { // 同一身份出现在其他模式时保留原件并报冲突。
				return errors.New("event identity conflicts with continuous recording")
			}
			parts = append(parts, *clip.event)
		}
	}
	// 同一事件内按 UTC 顺序写入；被循环覆盖的成员必为当前可播成员的前缀。
	reportParts := parts
	if len(s.retired) > 0 {
		reportParts = append(s.retired, parts...)
	}
	if len(reportParts) != 0 || len(s.trigger.Marks) != 0 {
		if err = s.saveEventReport(ctx, reportParts); err != nil { // 发件箱满时保留活动标记，空间释放后可在开卡时重试。
			return err
		}
	}
	if err = s.dir.Rename(activeEventFile, lastEventFile, true); err != nil { // 原子移动同时撤销活动状态和更新冷扫描的版本。
		return err
	}
	if err = s.dir.Sync(); err != nil {
		return err
	}
	if len(parts) != 0 {
		s.catalog.publishEvent(s.dir.Identity(), s.eventID, parts) // 热目录在同一把锁下发布所有成员。
	}
	if err = s.forgetRetired(); err != nil {
		return err
	}
	s.trigger = eventTrigger{}
	s.eventID, s.eventEnd = "", 0 // 下一窗口重新建立 UTC 边界，允许事件之间校时。
	return nil
}
