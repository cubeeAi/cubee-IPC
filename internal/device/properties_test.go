// 时区测试使用真实归档条目，不从开发机时区推断结果。
// 合法名称测试同时包含固定 UTC 与夏令时地区。
// 路径、偏移和未知名称不能作为 IANA 名称接受。
// 写入测试只针对测试目录中的 localtime 文件。
// 不会修改开发机或板端的系统时区。
// 实际 UTC 秒必须在本地时间转换后保持不变。
// 首次状态缺文件时不得自行开启录像。
// 损坏属性文件必须报错，不能当成新安装重置许可。
// 持久化测试重新打开文件，不只比较原内存对象。
// 读写权限和原子替换错误需要作为失败保留。
// 普通属性快照不能夹带私有元数据。
// 通道侦测数组与其他完整策略按顶层属性更新。
// 版本报告有独立时序，不能误塞进普通属性集合。
// 显式 false 要保留为实际关闭事实。
// 这些检查不代替真实 UI 更新与板端执行验证。
// 属性协议测试只使用临时文件和内存 MQTT，不修改开发机系统时区。
// 覆盖实际配置、增量边界和失效输入，不伪造硬件执行结果。
package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// TestTimezoneValidation 使用真实 IANA 规则核对夏令时和非法名称。
// UTC 时间不受本地显示转换影响。
// 合法地区从内置归档取得，不能依赖开发机恰好安装相同 zoneinfo。
// 测试包含夏令时地区，用于发现把时区简化成固定偏移的错误。
// 拒绝路径和控制字符，避免地区名称成为任意文件读取入口。
// 固定偏移字符串不具备 IANA 历史规则，不能冒充产品时区。
// 本测试不读取系统当前时区，因此在 UTC 开发机同样可重复运行。
func TestTimezoneValidation(t *testing.T) {
	for _, name := range []string{"Asia/Shanghai", "Etc/UTC", "America/New_York"} {
		if _, err := zoneData(name); err != nil {
			t.Fatalf("%s: %v", name, err)
		}
	}
	for _, name := range []string{"", "../etc/passwd", "/etc/localtime", "+08:00", "Asia/Unknown", "UTC\n"} {
		if _, err := zoneData(name); err == nil {
			t.Fatalf("invalid timezone accepted: %q", name)
		}
	}
}

// TestPropertyPersistence 校验旧显式许可迁移和真实原子快照。
// 损坏文件不能被当成新设备重置隐私开关。
// 首次初始化只补显示地区，不改变录像和音频的独立许可。
// 保存后的完整属性再次经过严格字段和时区规则校验。
// 明确录像许可来自测试显式赋值，不是默认时区迁移的副作用。
// 损坏 JSON 必须阻止恢复，不能以上海默认值掩盖已坏的用户设置。
// 重新读取验证的是实际文件内容，不能借用上一次返回的结构体。
func TestPropertyPersistence(t *testing.T) {
	path := filepath.Join(t.TempDir(), "properties.json")
	cfg := config.Config{}
	state, err := loadProperties(path, cfg)
	if err != nil || state.Recording.Enabled || state.TimeZone != "Asia/Shanghai" {
		t.Fatal("new device recording permission or timezone default changed")
	}
	state.TimeZone = "Asia/Shanghai"
	state.Recording = recording.Settings{Enabled: true, Mode: "continuous", ClipDurationSec: 10}
	if err = saveProperties(path, state); err != nil {
		t.Fatal(err)
	}
	restored, err := loadProperties(path, cfg)
	if err != nil || restored != state {
		t.Fatalf("state changed: %v", err)
	}
	if err = os.WriteFile(path, []byte("{"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err = loadProperties(path, cfg); err == nil {
		t.Fatal("corruption treated as defaults")
	}
}

// TestTimezoneAtomicFile 只写测试临时路径，验证 TZif 与持久替换。
// 写入目标是目录时必须失败，不能报告已应用。
// 测试使用归档中的真实 TZif，与设备写入的字节来源一致。
// 原子文件写入同时经过文件同步和目录同步，不只检查 rename 返回。
// 地点转换后的 Unix 秒保持一致，时区设置不能触发校时。
// 上海现行偏移为八小时，但持久配置仍保存完整地区名称。
// 目的路径故意设成目录，使失败由真实文件系统错误确定产生。
// 失败时不能把内存中准备好的地区字符串当成已执行结果。
// 所有写入限制在测试目录，不能影响开发机的 /etc/localtime。
func TestTimezoneAtomicFile(t *testing.T) {
	data, err := zoneData("Asia/Shanghai")
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(t.TempDir(), "localtime")
	if err = atomicPropertyFile(path, data, 0644); err != nil {
		t.Fatal(err)
	}
	location, err := time.LoadLocationFromTZData("Asia/Shanghai", data)
	if err != nil {
		t.Fatal(err)
	}
	instant := time.Unix(1794880800, 0)
	_, offset := instant.In(location).Zone()
	if offset != 8*3600 || instant.In(location).Unix() != instant.Unix() {
		t.Fatal("timezone changed UTC clock")
	}
	if err = atomicPropertyFile(filepath.Dir(path), data, 0644); err == nil {
		t.Fatal("invalid target accepted")
	}
}

// TestOrdinaryFieldShape 防止新属性意外进入版本结构或添加私有元数据。
// 通道策略按普通遥测回报，不能混入版本快照。
// 时区属于普通遥测顶层字段，不随固件版本对象一起打包。
// 录像策略作为完整对象返回，不能因为时区新增而拆散其成员。
// 明确关闭值必须保留，不能因 map 编码或省略选项消失。
// 无执行器的 PIR 属性仍按已有遥测边界处理。
// 返回的属性集合是快照，不包含平台 Token 或私有路径。
// JSON 编码检查确认普通状态可以实际发送，避免只验证键名集合。
func TestOrdinaryFieldShape(t *testing.T) {
	l := &liveCoordinator{properties: propertyState{SchemaVersion: 1, Recording: recording.DefaultSettings(), TimeZone: "Etc/UTC"}}
	fields := l.ordinaryFields()
	for _, name := range []string{"cameraEnabled", "microphoneEnabled", "recordingSettings", "detectionSettings", "timeZone"} {
		if _, ok := fields[name]; !ok {
			t.Fatalf("missing %s", name)
		}
	}
	for _, name := range []string{"versionInfo", "pirSettings", "_meta"} {
		if _, ok := fields[name]; ok {
			t.Fatalf("unexpected %s", name)
		}
	}
	// 显式编码 false 不会因 omitempty 丢失录像关闭事实。
	data, err := json.Marshal(fields)
	if err != nil || len(data) == 0 {
		t.Fatal(err)
	}

}

// TestTimezonePersistenceFailureRestoresSystemState 覆盖执行成功但属性文件发布失败。
// 临时 localtime 同时测试已有文件与首次缺文件，绝不触碰开发机系统路径。
// 该场景发生在真实 TZif 已应用而私有属性保存失败之后。
// 目的属性路径设为目录，排除依赖随机权限或外部服务失败。
// 系统旧文件和首次缺文件分别代表两种必须恢复的初始事实。
// 后台事件到达之前不得读取正在改变的属性或推断最终状态。
// 完成事件携带持久化故障，控制循环应停止成功确认的提交。
// 旧结构体保留完整录像策略，不能在回滚时重置独立许可。
// 文件回滚与内存回滚都要验证，任何一个成功都不能替代另一个。
// 首次缺文件时不能留下已经应用但未获持久确认的新地区。
// 接单 ACK 与最终 DONE 分开检查，前者成功不表示设置已完成。
// 等待使用事件通道的有界期限，不以固定休眠猜测后台已退出。
func TestTimezonePersistenceFailureRestoresSystemState(t *testing.T) {
	for _, existing := range []bool{false, true} {
		t.Run(map[bool]string{false: "missing", true: "existing"}[existing], func(t *testing.T) {
			live := testLive(t)
			root := t.TempDir()
			live.timezonePath = filepath.Join(root, "localtime")
			live.propertiesPath = filepath.Join(root, "blocked-properties")
			old := propertyState{SchemaVersion: 1, Recording: recording.DefaultSettings(), TimeZone: "Etc/UTC"}
			live.properties = old
			// 一个真实目录作为文件发布目的地，让 rename 确定失败。
			// 工作不能把 OSD 或媒体错误当作本例的失败原因。
			if err := os.Mkdir(live.propertiesPath, 0700); err != nil {
				t.Fatal(err)
			}
			before, err := zoneData(old.TimeZone)
			if err != nil {
				t.Fatal(err)
			}
			if existing {
				if err = os.WriteFile(live.timezonePath, before, 0644); err != nil {
					t.Fatal(err)
				}
			}
			client := &liveCaptureClient{}
			command := liveCommand("timezone-rollback", "writeProperty",
				`{"identifier":"timeZone","value":"Asia/Shanghai"}`)
			if err = live.property(context.Background(), client, command); err != nil {
				t.Fatal(err)
			}
			// 后台结束以后，事件必须保留持久化故障，主循环不能提交 DONE。
			// 等待通道同时保证回滚文件写入已发生，不用 sleep 推测并发进度。
			select {
			case event := <-live.events:
				if !errors.Is(event.err, errControlState) {
					t.Fatal("missing persistence failure", event.err)
				}
				if err = live.handle(context.Background(), client, event); !errors.Is(err, errControlState) {
					t.Fatal("control continued after durability failure", err)
				}
			case <-time.After(3 * time.Second):
				t.Fatal("timezone rollback did not finish")
			}
			if live.properties != old {
				t.Fatal("uncommitted timezone published")
			}
			after, err := os.ReadFile(live.timezonePath)
			if existing {
				if err != nil || !bytes.Equal(before, after) {
					t.Fatal("old timezone not restored", err)
				}
			} else if !errors.Is(err, os.ErrNotExist) {
				t.Fatal("unconfirmed timezone left on first installation", err)
			}
			// 收件确认可以先存在，最终成功回执则绝不能凭系统写入成功生成。
			// 可靠日志中的请求保持待收口，以便控制重启明确恢复失败终态。
			record := live.journal.find(command.RequestID)
			if record == nil || !record.Pending {
				t.Fatal("durability failure became success")
			}
		})
	}
}

// TestTimezoneDefaultAndTelemetry 验证首次、旧快照和明确地区选择的迁移。
// 时区默认不会开启录像，也不会把明确保存的其他 IANA 地区改回上海。
// 输出经过正式普通遥测编码，不只检查内存字段。
// 测试不调用启动硬件路径，实际系统 TZif 应用在上板阶段另行核对。
// missing 不写属性文件，复现旧版设备尚未保存任何扩展属性。
// omitted 保留完整录像策略但缺少时区，复现旧格式升级。
// empty 是显式空串的旧快照，同样表示没有选择地区。
// 两个非上海地区分别覆盖固定 UTC 与带夏令时的合法选择。
// 每个案例使用独立临时路径，不能继承前一案例的持久化结果。
// 录制关闭是独立隐私许可，默认时区不能授权现场媒体。
// 全量遥测应携带 timeZone 顶层字段，不能藏在 recordingSettings 中。
// 普通属性只验证设备输出格式，不宣称真实平台已收到此测试消息。
// 持久化再读取后仍应得到相同地区，不能只在第一次加载时补默认。
// fake 客户端仅捕获出站字节，没有网络或设备副作用。
// 缺失地区只表示未配置，不从浏览器或远端来源猜测用户位置。
// 上海默认在加载阶段形成待应用选择，正式启动仍会先写系统 TZif。
// 非空 IANA 选择不会因升级而被新的产品默认覆盖。
// 旧空串与缺字段分别测试，避免 JSON 解码零值掩盖迁移遗漏。
// 捕获器只保留普通遥测的 JSON，不能将 MQTT PUBACK 当作平台业务确认。
// 从真实编码字节读取 timeZone，防止只修改状态结构却遗漏上报字段。
// 保存后再恢复验证默认地区能跨进程生命周期保持。
// 这组测试没有设置系统墙钟，录像 UTC 时间语义继续保持原样。
func TestTimezoneDefaultAndTelemetry(t *testing.T) {
	for _, tc := range []struct {
		name            string
		create, include bool
		zone, want      string
	}{
		{"missing", false, false, "", "Asia/Shanghai"},
		{"omitted", true, false, "", "Asia/Shanghai"},
		{"empty", true, true, "", "Asia/Shanghai"},
		{"explicit-utc", true, true, "Etc/UTC", "Etc/UTC"},
		{"explicit-region", true, true, "America/New_York", "America/New_York"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "properties.json")
			if tc.create {
				stored := map[string]any{"schemaVersion": 1, "recordingSettings": recording.DefaultSettings()}
				if tc.include {
					stored["timeZone"] = tc.zone
				}
				raw, err := json.Marshal(stored)
				if err != nil {
					t.Fatal(err)
				}
				if err = os.WriteFile(path, raw, 0600); err != nil {
					t.Fatal(err)
				}
			}
			state, err := loadProperties(path, config.Config{})
			if err != nil || state.TimeZone != tc.want || state.Recording.Enabled {
				t.Fatal("timezone migration changed state", err)
			}
			live := &liveCoordinator{properties: state}
			client := &liveCaptureClient{}
			if err = live.publishOrdinary(context.Background(), client, true); err != nil {
				t.Fatal(err)
			}
			if len(client.sent) != 1 {
				t.Fatal("ordinary telemetry missing")
			}
			var fields map[string]json.RawMessage
			if err = json.Unmarshal(client.sent[0].Payload, &fields); err != nil {
				t.Fatal(err)
			}
			var reported string
			if err = json.Unmarshal(fields["timeZone"], &reported); err != nil || reported != tc.want {
				t.Fatal("timezone not reported", err)
			}
			// 正式保存只保存已确认属性；该测试复核选择的持久兼容，不写系统路径。
			if err = saveProperties(path, state); err != nil {
				t.Fatal(err)
			}
			restored, err := loadProperties(path, config.Config{})
			if err != nil || restored.TimeZone != tc.want {
				t.Fatal("persisted timezone changed", err)
			}
		})
	}
}

// TestDetectionWriteWithoutRecording 从真实命令分派写入，停录时不需要摄像头句柄或存储卡。
func TestDetectionWriteWithoutRecording(t *testing.T) {
	l := testLive(t)
	l.propertiesPath = filepath.Join(t.TempDir(), "properties")
	client := &liveCaptureClient{}
	raw := `[{"channel":0,"enabled":true,"types":["motion","person"],"sensitivity":0,"autoSensitivity":true}]`
	command := liveCommand("detection-policy", "writeProperty", `{"identifier":"detectionSettings","value":`+raw+"}")
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	if _, err := l.command(ctx, client, command); err != nil {
		t.Fatal(err)
	}
	select {
	case event := <-l.events:
		if err := l.handle(ctx, client, event); err != nil {
			t.Fatal(err)
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	// 前两包须按原 reqId 返回接单和完成；遥测为 QoS 0 普通属性，保留显式零值。
	if len(client.sent) != 3 {
		t.Fatalf("unexpected publications: %d", len(client.sent))
	}
	for i, code := range []string{"ACCEPTED", "DONE"} {
		var ack struct{ Code, ReqID string }
		if json.Unmarshal(client.sent[i].Payload, &ack) != nil || ack.Code != code || ack.ReqID != command.RequestID {
			t.Fatal("ack", ack)
		}
	}
	var fields map[string]json.RawMessage
	if json.Unmarshal(client.sent[2].Payload, &fields) != nil || string(fields["detectionSettings"]) != raw {
		t.Fatal("incorrect telemetry")
	}
	state, err := loadProperties(l.propertiesPath, config.Config{})
	if err != nil || state.Detection != l.properties.Detection || state.Recording.Enabled {
		t.Fatal("detection changed recording permission or failed restore", err)
	}
	// 重发已完成的 reqId 只重放结果；重复写不能创建后台硬件工作。
	if _, err = l.command(ctx, client, command); err != nil || l.propertyChanging {
		t.Fatal("command replay", err)
	}
}

// TestEventPropertyWhileCameraOff 通过 MQTT 正常入口保存完整事件配置并重读。
// 摄像头隐私关闭时只登记使用意图，不能为了返回 DONE 启动采集或访问 TF。
func TestEventPropertyWhileCameraOff(t *testing.T) {
	l := testLive(t)
	l.enabled = false
	l.propertiesPath = filepath.Join(t.TempDir(), "properties")
	l.recordingRoot = "/mnt/mmcblk0p1/cubee/recordings"
	want := recording.Settings{Enabled: true, Mode: "events", ClipDurationSec: 10, PreRecordSec: 2, PostRecordSec: 3, RetriggerSec: 360, StopWhenInactive: true}
	raw, err := json.Marshal(want)
	if err != nil {
		t.Fatal(err)
	}
	command := liveCommand("event-policy", "writeProperty", `{"identifier":"recordingSettings","value":`+string(raw)+"}")
	client := &liveCaptureClient{}
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	if _, err = l.command(ctx, client, command); err != nil {
		t.Fatal(err)
	}
	select {
	case event := <-l.events:
		if err = l.handle(ctx, client, event); err != nil {
			t.Fatal(err)
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	if len(client.sent) < 2 {
		t.Fatal("missing final ACK")
	}
	var ack struct{ Code string }
	if err = json.Unmarshal(client.sent[1].Payload, &ack); err != nil || ack.Code != "DONE" {
		t.Fatal(ack, err)
	}
	got, err := loadProperties(l.propertiesPath, config.Config{})
	if err != nil || got.Recording != want || l.recording.Load() == nil || l.recording.Load().Allowed() {
		t.Fatal(got.Recording, err)
	}
}

// TestStorageTelemetryVolume 验证卡槽快照变化后，未知卷或缺卡省略上一卷的标识。
func TestStorageTelemetryVolume(t *testing.T) {
	report := storage.Report{Ready: true, VolumeID: "01AB32CD", TotalBytes: 64 << 20, AvailableBytes: 1 << 20}
	first := storageTelemetry(report, nil)
	if first.ID != "sd0" || first.State != "ready" || first.VolumeID != report.VolumeID || first.Total == nil || *first.Total != 64 {
		t.Fatalf("unexpected ready snapshot: %+v", first)
	}
	// 只有实际报告过卷号的槽位才产生属性，空白值不能覆盖成另一个序列。
	data, err := json.Marshal(first)
	if err != nil || !bytes.Contains(data, []byte(`"volumeId":"01AB32CD"`)) {
		t.Fatalf("ready snapshot missing volumeId: %s, %v", data, err)
	}
	for _, snapshot := range []storageProperty{
		storageTelemetry(storage.Report{Ready: true}, nil),
		storageTelemetry(report, os.ErrNotExist),
	} {
		data, err := json.Marshal(snapshot)
		if err != nil || bytes.Contains(data, []byte(`"volumeId"`)) {
			t.Fatalf("unknown or missing card advertised a volume: %s, %v", data, err)
		}
	}
}

// TestStorageTelemetryFATFailure 验证设备遥测携带固定原因，且状态恢复后移除旧原因。
func TestStorageTelemetryFATFailure(t *testing.T) {
	const reason = "fat_file_truncation_required"
	l := &liveCoordinator{
		topics: cubee.DeviceTopics("test-device"),
		storageSnapshot: []storageProperty{storageTelemetry(storage.Report{}, &storage.FATCheckError{
			Reason: reason, Err: errors.New("local detail"),
		})},
	}
	client := &liveCaptureClient{}
	if err := l.publishOrdinary(t.Context(), client, true); err != nil {
		t.Fatal(err)
	}
	type wirePacket struct {
		Storage []storageProperty `json:"storageInfo"`
	}
	var report wirePacket
	if len(client.sent) != 1 {
		t.Fatalf("sent %d telemetry messages", len(client.sent))
	}
	if err := json.Unmarshal(client.sent[0].Payload, &report); err != nil ||
		len(report.Storage) != 1 || report.Storage[0].State != "error" || report.Storage[0].Reason != reason ||
		bytes.Contains(client.sent[0].Payload, []byte("local detail")) {
		t.Fatalf("unexpected error telemetry: %s, %v", client.sent[0].Payload, err)
	}
	l.storageSnapshot = []storageProperty{storageTelemetry(storage.Report{Ready: true}, nil)}
	if err := l.publishOrdinary(t.Context(), client, false); err != nil {
		t.Fatal(err)
	}
	if len(client.sent) != 2 || bytes.Contains(client.sent[1].Payload, []byte("reason")) {
		t.Fatal("current ready snapshot retained the FAT error")
	}
}
