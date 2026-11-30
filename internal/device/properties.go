// 普通遥测使用顶层属性标识符，不额外添加私有元数据。
// 版本属性由独立可靠报告发送，不混入周期普通采样。
// 普通全量用于校准本期已知且具备执行依据的实际状态。
// 增量只携带实际发生变化的顶层属性。
// networkInfo、recordingSettings 对象和 storageInfo 数组始终整体替换。
// 省略未知字段不会被解释成删除平台旧值。
// false 和零值必须显式编码，不能通过 omitempty 隐去关闭许可。
// 全量周期与增量发送分别调度，属性变化不重置周期。
// 断网普通采样不积压，恢复后按当前状态发送。
// 录像配置是持久意图，不等同于此刻硬件正在写卡。
// 存储故障通过实际存储快照表达，不私自改写用户许可。
// 容量来自内核文件系统统计，不能用标称卡容量替代。
// 未知容量省略，不把读取失败转成零容量事实。
// 只有块设备确实不存在时才能标记 absent。
// 尚无证据的介质损坏不自动推断成 needsFormat。
// 属性接单和最终完成沿用同一个命令 reqId。
// 已有命令身份与重放保护由外层持久日志负责。
// 先校验完整输入与执行能力，再接纳可能改变设备的操作。
// 独立工作者承担文件同步、媒体启停和 SDK 调用。
// 控制循环只接纳后台完成事件，不读取后台可变状态。
// 同一时刻最多执行一个扩展属性操作。
// 摄像头和麦克风操作也要遵守该互斥边界。
// 时区只使用合法 IANA 名称，不接受固定偏移或路径。
// 本地时间显示改变不能修改录像 UTC 索引与历史画面。
// 全时模式保留事件参数，检测只添加标记，不控制全时写入。
// 两种互斥模式都需在执行器准备成功后发布。
// 新录像策略失败后只恢复仍有效的旧许可。
// 全局关闭与设备根退出优先于配置失败回滚。
// 夜视硬件未核实，合法枚举也不能仅靠保存配置回 DONE。
// 通道侦测仅随录像运行，实际分析参数与录像启停许可分别保存。
// 属性控制在唯一控制循环校验和接单，后台执行磁盘与硬件动作。
// 不支持的产品能力明确拒绝，不创建模拟属性或额外 MQTT 元数据。
package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// storageProperty 是单个槽位的完整事实，不含卷路径或内容。
// 容量未知时省略，不能以零值伪装已读取到容量。
type storageProperty struct {
	// ID 固定为本板 TF 槽位，不随卷标和挂载路径变化。
	ID string `json:"storageId"`
	// VolumeID 每次采样取当前挂载已核实的 FAT 序列，缺卡或未知时省略。
	VolumeID string   `json:"volumeId,omitempty"`
	State    string   `json:"state"`
	Total    *float64 `json:"totalMiB,omitempty"`
	Used     *float64 `json:"usedMiB,omitempty"`
	Free     *float64 `json:"freeMiB,omitempty"`
	// Reason 只报告有稳定语义的 FAT 自检失败，不传设备路径、文件名或系统错误。
	Reason string `json:"reason,omitempty"`
}

// inspectTimeZone 只识别实际系统配置，不使用浏览器或固定偏移猜测。
// 当前文件与标准 UTC 数据相符时可以报告 Etc/UTC。
// 只读取设备自己的系统配置。
// 软链接指向标准 zoneinfo 名称时再次验证该 IANA 名称。
// 普通文件需要与已知 TZif 内容匹配。
// 不通过系统当前 UTC 偏移猜测 IANA 地区。
// 夏令时地区在不同日期可能具有不同偏移。
// 无法确认具体名称时省略遥测字段。
// 该探测不会修改系统时钟或时区文件。
func inspectTimeZone(path string) string {
	if name, err := os.Readlink(path); err == nil {
		if n := strings.Index(name, "zoneinfo/"); n >= 0 {
			name = name[n+9:]
			if _, err := zoneData(name); err == nil {
				return name
			}
		}
	}
	actual, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	names := []string{"Etc/UTC"}
	if data, err := os.ReadFile("/etc/timezone"); err == nil {
		names = append([]string{strings.TrimSpace(string(data))}, names...)
	}
	for _, name := range names {
		data, err := zoneData(name)
		if err == nil && bytes.Equal(actual, data) {
			return name
		}
	}
	return ""
}

// ordinaryTelemetry 保存当前连接使用的网络观测值与普通属性发送基线。
// 即使设备没有配置摄像头执行器，也可以独立报告真实网络状态。
type ordinaryTelemetry struct {
	network      *networkInfo
	lastOrdinary map[string]json.RawMessage
}

// ordinaryFields 返回本协调器所有已知普通字段，供状态读取和已有调用者使用。
func (l *liveCoordinator) ordinaryFields() map[string]any {
	return l.ordinaryTelemetry.fields(l)
}

// fields 返回可证实的完整普通状态；版本有独立上报时机。
// 通道侦测回报已持久化的策略；停录时不将配置误报为正在采集。
// 调用者是唯一控制循环，无需给属性结构再加并发写锁。
// 摄像头和麦克风字段表达当前已接纳的许可。
// 录像完整策略只有初始化完成后才加入。
// 存储快照缺失时不造空数组覆盖平台状态。
// 显示和夜视属性需要已有真实执行依据。
// 每次返回新的 map，编码器不会修改持久状态。
// 对象成员顺序不承担业务语义。
func (o *ordinaryTelemetry) fields(l *liveCoordinator) map[string]any {
	fields := make(map[string]any)
	if o.network != nil {
		fields["networkInfo"] = o.network
	}
	if l == nil {
		return fields
	}
	fields["cameraEnabled"] = l.enabled
	fields["microphoneEnabled"] = l.microphone.Load()
	if l.properties.SchemaVersion != 0 {
		fields["recordingSettings"] = l.properties.Recording
		fields["detectionSettings"] = l.properties.Detection
	}
	if l.storageSnapshot != nil {
		fields["storageInfo"] = l.storageSnapshot
	}
	if l.properties.TimeZone != "" {
		fields["timeZone"] = l.properties.TimeZone
	}
	if l.properties.OSDMode != "" {
		fields["osdMode"] = l.properties.OSDMode
	}
	if l.properties.TimeFormat != "" {
		fields["timeFormat"] = l.properties.TimeFormat
	}
	if l.properties.NightVisionMode != "" {
		fields["nightVisionMode"] = l.properties.NightVisionMode
	}
	return fields
}

// publishOrdinary 全量带全部已知普通属性，增量仅带变化顶层值。
func (l *liveCoordinator) publishOrdinary(ctx context.Context, client mqtt.Client, full bool) error {
	return l.ordinaryTelemetry.publish(ctx, client, l.topics.Telemetry, l, full)
}

// publish 按顶层属性编码；对象和数组整体替换，省略顶层键不表示删除。
// full 表示周期校准，false 表示变化增量。
// 对比对象是该连接最近已发送的完整普通快照。
// 每个顶层对象先独立编码后比较。
// 只有发生变化的顶层键进入增量包。
// 元数据不参与属性差异判断。
// 没有变化时不发送仅含元数据的空包。
// 生成时刻使用当前 Unix 秒。
// 最终字节大小检查在完整 JSON 编码之后。
// 普通 QoS 0 不等待业务 ACK。
// 发布失败不更新已发送比较基线。
// 成功之后整体更换比较快照。
// 本函数不能重置全量定时器。
// 重连由连接循环建立新的基线。
// 不会缓存断网期间每个过期普通采样。
func (o *ordinaryTelemetry) publish(ctx context.Context, client mqtt.Client, topic string, l *liveCoordinator, full bool) error {
	snapshot := make(map[string]json.RawMessage)
	fields := make(map[string]json.RawMessage)
	for name, value := range o.fields(l) {
		data, err := json.Marshal(value)
		if err != nil {
			return err
		}
		snapshot[name] = data
		if full || !bytes.Equal(data, o.lastOrdinary[name]) {
			fields[name] = data
		}
	}
	// 全量快照同时包含默认通知模式和已启用的导出协议能力。
	if full {
		fields["notificationMode"] = json.RawMessage(`"off"`)
		if l != nil && l.exportAvailable {
			fields["recordingExportVersion"], _ = json.Marshal(recordingExportVersion)
		}
	}
	if len(fields) == 0 {
		return nil
	}
	fields["schemaVersion"] = json.RawMessage("1")
	fields["ts"], _ = json.Marshal(time.Now().Unix())
	data, err := json.Marshal(fields)
	if err != nil || len(data) > 16384 {
		return errors.New("ordinary telemetry exceeds payload budget")
	}
	if err = client.Publish(ctx, mqtt.Message{Topic: topic, Payload: data, QoS: 0}); err != nil {
		return err
	}
	o.lastOrdinary = snapshot
	return nil
}

// observeStorage 独占慢速预检，以固定间隔投递完整快照。
// 工作在设备根上下文内，离线不积压采样，也不会触发格式化。
// 工作者数量与设备实例绑定。
// 自动准备只选择已登记的 TF 身份。
// Probe 始终只读。启动入口可以在任何录像、回放或删除持有卷之前准备介质。
// 状态事件包含完整数组，供主循环整体替换。
// 容量计算使用 MiB 而不是十进制 MB。
// 已用块与可用块各按内核事实计算。
// 缺卡只有明确不存在的错误才能成立。
// 队列拥塞时等待一个有限事件槽，不另起采样任务。
// 根上下文取消同时打断事件投递和下一周期等待。
// 定时器在工作者返回时释放。
func (l *liveCoordinator) observeStorage(ctx context.Context) {
	options, err := l.recordingConfig.Options(l.recordingRoot)
	if err != nil {
		return
	}
	warmed := false // 卡离线或写者接管后清除，避免空闲时重复打开目录探测。
	ticker := time.NewTicker(15 * time.Second)
	defer ticker.Stop()
	for {
		report, probeErr := storage.Probe(options.Storage)
		if options.AutoMount != nil && !l.deletions.formatting() &&
			(report.Reason == "device_not_mounted" || errors.Is(probeErr, os.ErrNotExist)) {
			identity := l.deletions.currentMount(*options.AutoMount)
			_, prepareErr := l.prepareStartupStorage(ctx, options.Storage, identity)
			var fatErr *storage.FATCheckError
			if errors.As(prepareErr, &fatErr) {
				probeErr = prepareErr
			} else {
				// 即使录像工作者抢先完成挂载，也上报本次重新核实的结果。
				report, probeErr = storage.Probe(options.Storage)
			}
		}
		value := storageTelemetry(report, probeErr)
		select {
		case l.events <- liveEvent{kind: "storage", storage: []storageProperty{value}}:
		case <-ctx.Done():
			return
		}
		// 停录的历史卡没有 Store 恢复流程，利用已有观察者在会话开始前建立寻址表。
		// 已登记代际只核对挂载，换卡时才解析历史；观察者与根上下文一起退出。
		runner := l.recording.Load()
		if value.State != "ready" || l.deletions.formatting() || (runner != nil && !runner.Idle()) {
			warmed = false
		} else if !warmed {
			if warm, cancel := l.deletions.allowStorageWarmup(ctx); warm != nil {
				err := l.catalog.WarmPlayback(warm, options.Storage)
				warmed = err == nil && warm.Err() == nil
				cancel()
				if err != nil && ctx.Err() == nil {
					slog.Debug("historical recording catalog unavailable")
				}
			}
		}
		select {
		case <-ticker.C:
		case <-ctx.Done():
			return
		}
	}
}

// storageTelemetry 以单次介质探测生成完整卡槽快照，换卡后不沿用旧字段。
// 已用和可用分别取 Bfree 与 Bavail 对应的空间，非就绪时省略容量。
func storageTelemetry(report storage.Report, err error) storageProperty {
	value := storageProperty{ID: "sd0", State: "error"}
	if err != nil {
		var fatErr *storage.FATCheckError
		if errors.As(err, &fatErr) {
			value.Reason = fatErr.Reason
		} else if errors.Is(err, os.ErrNotExist) {
			value.State = "absent"
		}
		return value
	}
	// 已确认的卷即使写满，也仍是当前卡槽的挂载卷。
	value.VolumeID = report.VolumeID
	if report.Ready {
		value.State = "ready"
		total := float64(report.TotalBytes) / (1024 * 1024)
		used := float64(report.UsedBytes) / (1024 * 1024)
		free := float64(report.AvailableBytes) / (1024 * 1024)
		value.Total, value.Used, value.Free = &total, &used, &free
	}
	return value
}

// extendedProperty 校验支持范围后才持久接单，耗时工作只占一个槽位。
// 同一请求的幂等仍由外层 command 处理，后台只回传独立结果。
// raw 必须对应当前产品属性类型。
// 完整录像对象先校验八字段存在性。
// 支持范围检查发生在持久接单之前。
// 只读或未实现属性不会进入执行队列。
// 同一时刻的资源变更通过 BUSY 收口。
// 接单阶段落盘后才允许启动后台。
// 后台持有本次配置独立副本。
// 媒体和文件操作使用设备根上下文派生的有限预算。
// 网络连接断开不会擅自改变该持久配置操作。
// 时区写入失败不能伪造系统已经应用。
// 属性快照提交失败需要恢复原系统时区。
// 真实执行成功后才允许公布新的属性副本。
// 完成结果只投递给唯一控制循环。
// 工作者不直接修改命令表或发送 DONE。
// 根退出时迟到结果不能重新启动设备资源。
func (l *liveCoordinator) extendedProperty(ctx context.Context, client mqtt.Client, e cubee.Envelope, name string, raw json.RawMessage) error {
	next := l.properties
	if next.SchemaVersion == 0 {
		next = propertyState{SchemaVersion: 1, Recording: recording.DefaultSettings(), Detection: recording.DefaultDetectionSettings(l.recordingConfig.Detection.Enabled)}
	}
	switch name {
	case "timeZone":
		if bytes.Equal(bytes.TrimSpace(raw), []byte("null")) || json.Unmarshal(raw, &next.TimeZone) != nil {
			return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
		if _, err := zoneData(next.TimeZone); err != nil {
			return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
	case "detectionSettings":
		if err := next.Detection.UnmarshalJSON(raw); err != nil {
			if errors.Is(err, recording.ErrDetectionChannel) {
				return l.final(ctx, client, e, "", false, "UNSUPPORTED")
			}
			return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
	case "recordingSettings":
		settings, err := recording.ParseSettings(raw)
		if err != nil {
			return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
		next.Recording = settings
	case "timeFormat":
		if bytes.Equal(bytes.TrimSpace(raw), []byte("null")) || json.Unmarshal(raw, &next.TimeFormat) != nil || (next.TimeFormat != "12h" && next.TimeFormat != "24h") {
			return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
	// 三态开关和时间设置分别保存，不能把小时制修改解释为开启 OSD。
	// 旧状态没有小时制时只在明确选择模式后补二十四小时格式。
	case "osdMode":
		// null 不能沿用旧值变成成功；枚举仅接受三个明确字符串。
		if bytes.Equal(bytes.TrimSpace(raw), []byte("null")) || json.Unmarshal(raw, &next.OSDMode) != nil ||
			(next.OSDMode != "off" && next.OSDMode != "time" && next.OSDMode != "timeLogo") {
			return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
		if next.TimeFormat == "" {
			next.TimeFormat = "24h"
		}
	case "nightVisionMode":
		// 本期明确不实现夜视，合法枚举也不能仅保存配置就返回成功。
		return l.nightProperty(ctx, client, e, raw)
	default:
		return l.final(ctx, client, e, "", false, "UNSUPPORTED")
	}
	if name == "timeFormat" && next.OSDMode == "" {
		next.OSDMode = "time"
	}
	if l.propertyChanging || l.changing || l.microphoneChanging {
		return l.final(ctx, client, e, "", false, "BUSY")
	}
	if err := l.journal.record(e, "", true, "ACCEPTED"); err != nil {
		return err
	}
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	l.propertyChanging = true
	work, cancel := context.WithTimeout(l.root, 20*time.Second)
	l.propertyCancel = cancel
	done := make(chan struct{})
	l.propertyDone = done
	cameraAllowed := l.enabled
	previousProperties := l.properties
	previousRecorder := l.recording.Load()
	previousRecordingAllowed := previousRecorder != nil && previousRecorder.Allowed()
	go func() {
		defer close(done)
		defer cancel()
		// 显示事务与秒级更新共用锁；锁覆盖执行、保存及快照发布。
		// 因此定时任务不会在关闭完成与控制事件接纳之间重放旧显示。
		displayChange := name == "timeZone" || name == "timeFormat" || name == "osdMode"
		if displayChange {
			l.displayMu.Lock()
			defer l.displayMu.Unlock()
		}
		var result error
		var previousZone []byte
		zoneMissing, zoneAttempted, recordingApplied := false, false, false
		detectionApplied := false
		if name == "timeZone" {
			previousZone, result = os.ReadFile(l.timezonePath)
			if errors.Is(result, os.ErrNotExist) {
				zoneMissing, result = true, nil
			}
		}
		if name == "timeZone" {
			var data []byte
			if result == nil {
				data, result = zoneData(next.TimeZone)
			}
			if result == nil {
				zoneAttempted = true
				result = atomicPropertyFile(l.timezonePath, data, 0644)
			}
		} else if name == "detectionSettings" {
			// 没有正在写入的录像时仅提交意图，绝不为设置单独获取摄像头。
			if previousRecorder != nil {
				result = previousRecorder.SetDetection(work, next.Detection)
				detectionApplied = result == nil
			}
		} else if !displayChange {
			result = l.applyRecording(work, next.Recording, next.Detection, cameraAllowed)
			recordingApplied = result == nil
		}
		if result == nil && displayChange {
			result = l.applyDisplay(work, next)
		}
		// 硬件或系统配置成功后，属性文件仍需独立持久提交。
		// 这一顺序的失败窗口必须执行回滚，不能把新目标提前发布给主循环。
		// 接单日志与属性文件分开，崩溃后的未完成命令仍按既有幂等流程收口。
		if result == nil {
			if err := os.MkdirAll(filepath.Dir(l.propertiesPath), 0700); err != nil {
				result = err
			} else {
				result = saveProperties(l.propertiesPath, next)
			}
		}
		// 只有本次录像切换已经成功才需要此处回滚。
		// 启动本身失败由 applyRecording 收口，不能重复重建失败候选。
		// 回滚只恢复先前持久意图，不再次给新配置发布成功状态。
		if result != nil && detectionApplied {
			// 持久化失败时，用原通道策略在同一录像任务中恢复硬件。
			cleanup, stop := context.WithTimeout(l.root, 5*time.Second)
			result = errors.Join(result, previousRecorder.SetDetection(cleanup, previousProperties.Detection))
			stop()
		}
		if result != nil && recordingApplied {
			result = errors.Join(result, l.rollbackRecording(previousRecorder, l.recording.Load(), previousRecordingAllowed))
		}
		if result != nil && name == "recordingSettings" {
			slog.Warn("recording settings change failed", "request_id", e.RequestID, "mode", next.Recording.Mode, "error", result)
		}
		if result != nil && displayChange {
			// 原模式包含是否显示品牌，回滚不能仅恢复一段时间文本。
			// 关闭期间不启动媒体，已经停止的采集也不为回滚重新开启。
			cleanup, stop := context.WithTimeout(context.Background(), 2*time.Second)
			result = errors.Join(result, l.applyDisplay(cleanup, previousProperties))
			stop()
		}
		if result != nil && zoneAttempted {
			// 首次没有系统 localtime 时，失败后恢复“缺文件”而非留下未确认时区。
			// 读取旧文件失败会在修改前停止，不能用空字节覆盖未知原状态。
			if zoneMissing {
				if err := os.Remove(l.timezonePath); err != nil && !errors.Is(err, os.ErrNotExist) {
					result = errors.Join(result, err)
				}
			} else {
				result = errors.Join(result, atomicPropertyFile(l.timezonePath, previousZone, 0644))
			}
		}
		// 快照先于完成事件发布，锁释放后秒级工作者立刻读取已提交的新模式。
		// 主循环仍独占普通属性与业务日志，工作者不直接生成 DONE。
		if result == nil && displayChange {
			l.display.Store(&next)
		}
		select {
		case l.events <- liveEvent{kind: "property", request: e.RequestID, properties: &next, err: result}:
		case <-l.root.Done():
		}
	}()
	return nil
}

// nightProperty 核对夜视枚举；本期夜视不实现时明确返回不支持。
// color 已移除，不能回退或保存成黑白模式。
func (l *liveCoordinator) nightProperty(ctx context.Context, client mqtt.Client, e cubee.Envelope, raw json.RawMessage) error {
	var value string
	if err := json.Unmarshal(raw, &value); err != nil {
		return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	if value != "infrared" && value != "off" && value != "color" {
		return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	return l.final(ctx, client, e, "", false, "UNSUPPORTED")
}

// recordingOptions 在开机恢复、麦克风许可变更及 MQTT 切换时构造同一完整策略。
// 本机决定介质与配额，录像模式和窗口取持久属性，音轨还须经过全局隐私许可。
func (l *liveCoordinator) recordingOptions(settings recording.Settings) (recording.Options, error) {
	local := l.recordingConfig
	local.Enabled = settings.Enabled
	local.Mode = settings.Mode
	local.SegmentSeconds = settings.ClipDurationSec
	options, err := local.Options(l.recordingRoot)
	if err != nil {
		return options, err
	}
	options.Event = settings.EventOptions()
	options.Audio = settings.AudioEnabled && l.microphone.Load()
	options.OpenAudio = l.sharedAudio.Open
	options.OnRecording = l.queueCover
	options.Catalog = &l.catalog
	options.Standby = &l.standbyStore
	if l.deletions != nil {
		options.ResolveMountIdentity = l.deletions.currentMount
	}
	if l.storageStartup != nil {
		options.PrepareStorage = l.prepareStartupStorage
	}
	return options, nil
}

// prepareStartupStorage 在格式化任务持有介质时不发起挂载或检查。
func (l *liveCoordinator) prepareStartupStorage(ctx context.Context, options storage.Options, identity storage.MountIdentity) (bool, error) {
	if l.deletions.formatting() {
		return false, errors.New("recording storage is formatting")
	}
	return l.storageStartup.Prepare(ctx, options, identity)
}

// applyRecording 先收口旧写入器，再按完整策略准备唯一新写入器。
// 失败保持旧策略；隐私关闭不会因为存储故障重新开启采集。
// 用户策略与存储配额继续分别建模。
// 实际音轨是录像意图和麦克风总许可的交集。
// 旧写入器退出后才允许建立新写入器。
// 关闭策略即使保留旧对象也不允许继续持有采集引用。
// 全时模式等待首个非空持久分片；事件模式等待可采集、可检测的待命状态。
// 只创建后台任务不能作为就绪条件。
// 失败后恢复的只能是此前仍有效的旧意图。
// 根退出优先于恢复旧录像。
// 原子指针只发布已完成准备的候选对象。
// 缺卡或初始化错误不会保存成成功的新策略。
func (l *liveCoordinator) applyRecording(ctx context.Context, settings recording.Settings, detection recording.DetectionSettings, cameraAllowed bool) error {
	options, err := l.recordingOptions(settings)
	if err != nil {
		return err
	}
	// options 保留本地不变的介质和配额，只从正式策略选择片长与实际音轨。
	// 新策略不会修改旧对象参数，因此故障时可以恢复原持久许可。
	// Pause 完成文件后转交同一存储，下一段会建立新的业务身份和初始化。
	previous := l.recording.Load()
	wasAllowed := previous != nil && previous.Allowed()
	var carried *recording.Store
	if previous != nil {
		carried, err = previous.Pause(ctx)
		if err != nil {
			return errors.Join(fmt.Errorf("pause previous recording: %w", err), l.rollbackRecording(previous, nil, wasAllowed))
		}
	}
	// 停录保持已验证的历史摘要供删除使用。复用前仍核对当前挂载，
	// 下一次录制和删除在同一排他锁下择一接管。
	if !settings.Enabled || !cameraAllowed {
		if err = l.standbyStore.Park(carried); err != nil {
			return errors.Join(fmt.Errorf("park previous recording store: %w", err), l.rollbackRecording(previous, nil, wasAllowed))
		}
		carried = nil
	}
	if !settings.Enabled {
		return nil
	}
	candidate, err := recording.NewRunnerWithStore(l.root, l.camera, options, carried)
	if err != nil && carried != nil {
		err = errors.Join(err, carried.Close())
	}
	if err == nil {
		err = candidate.SetDetection(ctx, detection)
	}
	if err == nil && cameraAllowed {
		err = candidate.StartReady(ctx)
	}
	if err != nil {
		return errors.Join(fmt.Errorf("prepare recording mode %s: %w", settings.Mode, err),
			l.rollbackRecording(previous, candidate, wasAllowed))
	}
	l.recording.Store(candidate)
	return nil
}

// rollbackRecording 恢复上一个已确认的录像意图。候选先取消，再移交已验证的存储；
// 若内核 I/O 尚未返回，旧工作者只登记启动，在候选完成前不会取得采集或 TF 写锁。
func (l *liveCoordinator) rollbackRecording(previous, candidate *recording.Runner, wasAllowed bool) error {
	var result error
	resume := wasAllowed && l.root.Err() == nil
	if candidate != nil && candidate != previous {
		cleanup, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		carried, err := candidate.Pause(cleanup)
		cancel()
		result = err
		if !resume && carried != nil {
			result = errors.Join(result, carried.Close())
			carried = nil
		}
		if previous != nil {
			result = errors.Join(result, previous.RestoreAfter(candidate, carried))
		} else if !candidate.Idle() {
			// 安装前没有旧写入器时，保留仍持有资源的候选供后续收口。
			l.recording.Store(candidate)
			return result
		}
	}
	l.recording.Store(previous)
	if resume {
		result = errors.Join(result, previous.SetAllowed(l.root, true))
	}
	return result
}
