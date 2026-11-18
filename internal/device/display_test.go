// OSD 回归只使用人工时间、临时属性文件与内存 MQTT。
// 时区来自固定内置 TZif，测试不读取浏览器时区或设置系统墙钟。
// 每种模式同时核对载荷、持久状态和普通遥测，不代表实板成像验收。
// 新字段属于普通属性，测试同时检查它与既有时间字段的独立上报。
// 所有有效命令经过真实持久日志，不能靠直接赋值声称 ACK 语义已经覆盖。
// 负例不会等待硬件，因为类型与枚举边界必须在接单前完成检查。
package device

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
)

// TestDisplayModesAndTimeRules 核对模式关闭、时区跨日和 AM/PM 边界。
// 同一 UTC 时刻必须按不同地区输出不同文本，但不能改变输入时刻。
// 纽约冬夏各取一次，防止把 IANA 时区简化成固定偏移。
// 关闭模式不携带文本，也不要求清空已选择的时区或小时制。
func TestDisplayModesAndTimeRules(t *testing.T) {
	// 表格中的 UTC 输入固定到秒，避免使用执行机器当前时间造成偶发失败。
	// 模式字节与字符串分别比较，能区分协议映射错误和时间转换错误。
	// 每个地区均显式指定，默认宿主机 TZ 不应该影响断言。
	for _, tc := range []struct {
		mode, zone, format, instant, text string
		code                              byte
	}{
		// off 即使保存十二小时制也不能夹带文字，从而保持两层关闭。
		{"off", "Asia/Shanghai", "12h", "2026-11-18T16:15:32Z", "", 0},
		// 上海跨日验证日期与小时一起转换，而非只加一个显示小时偏移。
		{"time", "Asia/Shanghai", "24h", "2026-11-18T16:15:32Z", "2026-11-19 00:15:32", 1},
		// 午夜必须是 12 AM，不能输出 00 AM 或丢掉上午标记。
		{"timeLogo", "Asia/Shanghai", "12h", "2026-11-18T16:15:32Z", "2026-11-19 12:15:32 AM", 2},
		// 正午是 12 PM，与午夜同为十二点但含义不同。
		{"timeLogo", "Etc/UTC", "12h", "2026-11-18T12:00:00Z", "2026-11-18 12:00:00 PM", 2},
		// 冬季偏移采用当地真实标准时，不能复用夏季偏移。
		{"time", "America/New_York", "24h", "2026-01-18T12:00:00Z", "2026-01-18 07:00:00", 1},
		// 夏季仍使用相同 IANA 名称，规则变化必须由 TZif 决定。
		{"time", "America/New_York", "24h", "2026-07-18T12:00:00Z", "2026-07-18 08:00:00", 1},
	} {
		t.Run(tc.mode+tc.zone+tc.instant, func(t *testing.T) {
			// 使用严格 RFC3339 构造绝对时刻，测试日期不是设备启动时间。
			// 解析失败直接结束，避免零值时间掩盖布局错误。
			now, err := time.Parse(time.RFC3339, tc.instant)
			if err != nil {
				t.Fatal(err)
			}
			state := propertyState{OSDMode: tc.mode, TimeZone: tc.zone, TimeFormat: tc.format}
			// 保存完整副本，以确认显示构造没有修改独立用户设置。
			// 同一实例可以随后切换模式，所有权仍属于属性事务。
			original := state
			payload, err := (&liveCoordinator{}).displayPayload(state, now)
			if err != nil || len(payload) < 1 || payload[0] != tc.code || string(payload[1:]) != tc.text {
				t.Fatalf("wrong OSD payload: %v %q", err, payload)
			}
			// 本地格式改变不允许影响 UTC 时间；这里同时检查结构与输入值。
			// 仅字符串正确不足以证明没有把转换结果写回状态。
			if state != original || now.Format(time.RFC3339) != tc.instant {
				t.Fatal("display changed time settings or UTC instant")
			}
		})
	}
}

// TestOSDPersistenceAndMigration 区分新设备默认与旧设备显示状态。
// 新安装采用用户选择的 timeLogo/24h，旧缺模式不能突然开启品牌。
// 持久格式版本继续为一；新可选字段不破坏现有录像和时区选择。
// 非法枚举、空串及 null 均不能恢复成一个看似合法的关闭状态。
// 恢复后再保存并重新打开文件，验证迁移只发生一次且跨重启保持。
// 所有案例使用完整录像对象，避免旧录像校验错误遮住 OSD 迁移错误。
// 明确关闭和旧缺字段分开覆盖，不能用新默认值替代二者。
// 新增字段的范围校验必须在每次恢复时执行，本地文件也不是可信输入。
func TestOSDPersistenceAndMigration(t *testing.T) {
	for _, tc := range []struct {
		name, mode, format, want string
		create, invalid          bool
	}{
		// 文件不存在才是新安装；单纯缺少 osdMode 属于旧格式迁移。
		{name: "new", want: "timeLogo"},
		// 旧版没有时间格式时原本不会定时绘制，升级保持这个事实。
		{name: "legacy-hidden", create: true, want: "off"},
		// 旧时间显示只迁移成 time，不能顺带给用户开启品牌。
		{name: "legacy-clock", create: true, format: "12h", want: "time"},
		// 显式 off 优先于已保存的 12h，重启不能因格式存在重新开启。
		{name: "explicit-off", create: true, mode: `"off"`, format: "12h", want: "off"},
		// 新版本明确选择 timeLogo 后，重启必须保留这一选择。
		{name: "explicit-logo", create: true, mode: `"timeLogo"`, format: "24h", want: "timeLogo"},
		{name: "bad-mode", create: true, mode: `"logo"`, invalid: true},
		{name: "empty", create: true, mode: `""`, invalid: true},
		{name: "null", create: true, mode: `null`, invalid: true},
		{name: "number", create: true, mode: `2`, invalid: true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "properties")
			// 临时文件通过真正 JSON 编码写出，模拟设备属性快照。
			// 每个案例目录独立，不借用前一个案例迁移后的模式。
			if tc.create {
				stored := map[string]any{"schemaVersion": 1, "recordingSettings": recording.DefaultSettings(), "timeZone": "America/New_York"}
				// RawMessage 保留 null/数字等原始类型，使严格恢复验证能够发现它。
				// 不能把所有负例预先编码成字符串而削弱类型边界。
				if tc.mode != "" {
					stored["osdMode"] = json.RawMessage(tc.mode)
				}
				if tc.format != "" {
					stored["timeFormat"] = tc.format
				}
				raw, err := json.Marshal(stored)
				if err != nil {
					t.Fatal(err)
				}
				if err = os.WriteFile(path, raw, 0600); err != nil {
					t.Fatal(err)
				}
			}
			// 恢复入口与正式启动一致；不直接调用迁移中的局部分支。
			// 新默认不得改变录像采集许可，显示与现场录制分别授权。
			state, err := loadProperties(path, config.Config{})
			if tc.invalid {
				if err == nil {
					t.Fatal("invalid persisted mode accepted")
				}
				return
			}
			if err != nil || state.OSDMode != tc.want || state.Recording.Enabled {
				t.Fatalf("migration changed permission or OSD mode: %+v %v", state, err)
			}
			// 旧明确地区和小时制独立保留，不被产品默认上海或 24h 覆盖。
			// 在 time 和 off 下都必须满足同样的兼容约束。
			if tc.create && (state.TimeZone != "America/New_York" || state.TimeFormat != tc.format) {
				t.Fatal("migration overwrote timezone or time format")
			}
			if err = saveProperties(path, state); err != nil {
				t.Fatal(err)
			}
			// 重新打开检查的是实际磁盘字节，防止只在内存补了模式字段。
			// 已迁移快照含显式模式，第二次恢复不应再次推断显示状态。
			restored, err := loadProperties(path, config.Config{})
			if err != nil || restored != state {
				t.Fatal("OSD did not survive persistence", err)
			}
		})
	}
}

// TestOSDPropertiesWhileIdle 验证没有媒体引用时保存设置，不隐式开启采集。
// 每条命令走正式 writeProperty、接单日志、后台保存和最终状态上报。
// 先关闭 OSD，再切十二小时制和地区，重新开启时必须复用这些设置。
// 本用例的 camera 为 nil，任何意外启动/直接硬件访问都会使测试失败。
// 控制事件前的快照也必须已发布，避免秒级任务在接单后恢复旧模式。
// 测试使用独立临时 localtime，不触碰宿主机 /etc/localtime。
func TestOSDPropertiesWhileIdle(t *testing.T) {
	// 无硬件协调器仍拥有真实幂等日志，测试不是只改一个字段后比较。
	// 私有属性目录和时区路径都在 testing 管理的临时空间。
	live := testLive(t)
	root := t.TempDir()
	live.propertiesPath = filepath.Join(root, "properties")
	live.timezonePath = filepath.Join(root, "localtime")
	live.properties = propertyState{SchemaVersion: 1, Recording: recording.DefaultSettings(), OSDMode: "timeLogo", TimeZone: "Etc/UTC", TimeFormat: "24h"}
	initial := live.properties
	// 初始快照与控制循环状态独立复制，模拟生产只读发布边界。
	// 后台不能直接修改这份已经发布的对象。
	live.display.Store(&initial)
	client := &liveCaptureClient{}
	// 连续操作共用同一状态，才能发现切换模式意外重置其他设置的问题。
	// 最后一个 time 还验证从带品牌模式返回仅时间的属性语义。
	steps := []struct{ id, name, value string }{
		{"hide", "osdMode", `"off"`},
		{"format", "timeFormat", `"12h"`},
		{"zone", "timeZone", `"Asia/Shanghai"`},
		{"show", "osdMode", `"timeLogo"`},
		{"clock", "osdMode", `"time"`},
	}
	for _, step := range steps {
		// 每步使用不同 reqId，避免被外层幂等重放遮住真实配置执行。
		// 每条输入都保持现有 identifier/value 结构，不发明新的设置消息。
		command := liveCommand(step.id, "writeProperty", `{"identifier":"`+step.name+`","value":`+step.value+`}`)
		if err := live.property(context.Background(), client, command); err != nil {
			t.Fatal(err)
		}
		select {
		// 只有后台完成事件能推进控制状态，不能把 ACCEPTED 当成最终完成。
		// 三秒期限同时防止保存工作者或事件投递永久挂起测试。
		case event := <-live.events:
			if event.err != nil {
				t.Fatal(event.err)
			}
			// 此时主循环尚未 handle，快照仍必须已经是持久提交后的值。
			// 这覆盖旧秒级工作者在完成事件之前重放旧配置的窗口。
			if current := live.display.Load(); current == nil || *current != *event.properties {
				t.Fatal("display snapshot publication lagged behind transaction")
			}
			if err := live.handle(context.Background(), client, event); err != nil {
				t.Fatal(err)
			}
		case <-time.After(3 * time.Second):
			t.Fatal("OSD property did not finish")
		}
		// 关闭期间的格式和地区操作只改变保留配置，不改变显示许可。
		// 下一步显式开启后再使用这些值，而不是使用初始默认。
		if step.id == "format" || step.id == "zone" {
			if live.properties.OSDMode != "off" {
				t.Fatal("time setting re-enabled hidden OSD")
			}
		}
	}
	if live.properties.OSDMode != "time" || live.properties.TimeFormat != "12h" || live.properties.TimeZone != "Asia/Shanghai" {
		t.Fatal("OSD modes overwrote existing time choices")
	}
	// 通过真实遥测编码再核对三个独立顶层属性，不能只检查内存字段。
	if err := live.publishOrdinary(context.Background(), client, true); err != nil {
		t.Fatal(err)
	}
	var fields map[string]any
	if err := json.Unmarshal(client.sent[len(client.sent)-1].Payload, &fields); err != nil {
		t.Fatal(err)
	}
	if fields["osdMode"] != "time" || fields["timeFormat"] != "12h" || fields["timeZone"] != "Asia/Shanghai" {
		t.Fatal("OSD ordinary telemetry missing independent properties")
	}
}

// TestOSDRejectsInvalidJSONTypes 确认无效输入在接单和持久化之前被拒绝。
// null 不能让 Unmarshal 保留旧字符串并错误确认，数字与组合开关也非法。
// 拒绝不应该排入后台事件，更不能改变原显示快照。
// 每组构造新的协调器及请求身份，确保负例不会命中先前 ACK 缓存。
// 拒绝必须出现在后台启动前，所以不需要提供可写属性路径。
// 原状态故意都是合法非空值，专门发现 null 解码后沿用旧值的错误。
func TestOSDRejectsInvalidJSONTypes(t *testing.T) {
	for _, name := range []string{"osdMode", "timeFormat", "timeZone"} {
		for _, value := range []string{`null`, `2`, `true`, `""`, `"logo"`, `{}`} {
			live := testLive(t)
			live.properties = propertyState{SchemaVersion: 1, OSDMode: "time", TimeFormat: "24h", TimeZone: "Etc/UTC"}
			// 保存合法原状态，失败后它和属性执行槽都应保持原样。
			// 负例不能因为旧值有效就被解释成一次成功的幂等设置。
			before := live.properties
			client := &liveCaptureClient{}
			command := liveCommand("invalid", "writeProperty", `{"identifier":"`+name+`","value":`+value+`}`)
			if err := live.property(context.Background(), client, command); err != nil {
				t.Fatal(err)
			}
			record := live.journal.find("invalid")
			// 读取日志中真实编码的最终 ACK，核对错误种类而非只看返回 nil。
			// 协议处理函数返回 nil 仅表示错误已通过业务回执正常表达。
			var ack struct {
				OK   bool   `json:"ok"`
				Code string `json:"code"`
			}
			if record == nil || json.Unmarshal(record.Ack, &ack) != nil || ack.OK || ack.Code != "BAD_PAYLOAD" {
				t.Fatal("invalid input did not receive BAD_PAYLOAD")
			}
			if record == nil || record.Pending || live.propertyChanging || len(live.events) != 0 || live.properties != before {
				t.Fatal("invalid display input entered execution")
			}
		}
	}
}

// BenchmarkDisplayTimeZone 衡量已配置 IANA 时区的逐秒刷新路径，用固定 UTC 排除输入差异。
// 初次解析另行发生在首次刷新，稳态结果包含最终水印字符串的分配。
func BenchmarkDisplayTimeZone(b *testing.B) {
	l := &liveCoordinator{}
	state := propertyState{TimeZone: "Asia/Shanghai", TimeFormat: "24h"} // 命名时区走嵌入归档路径。
	now := time.Unix(1700000000, 0)
	if _, err := l.displayText(state, now); err != nil { // 先预热，只比较长期运行时的逐秒成本。
		b.Fatal(err)
	}
	b.ReportAllocs() // 同时报告每次分配的字节数与次数。
	for b.Loop() {
		if _, err := l.displayText(state, now); err != nil {
			b.Fatal(err)
		}
	}
}

// TestDisplayZoneReplacement 覆盖同一协调器的本地时区文件原子替换和命名时区回切。
// 两次调用使用同一 UTC 时刻，小时变化只能来自规则替换。
func TestDisplayZoneReplacement(t *testing.T) {
	path := filepath.Join(t.TempDir(), "localtime") // 只操作测试目录里的时区文件。
	l := &liveCoordinator{timezonePath: path}       // 复用同一对象才能验证缓存失效。
	now := time.Date(2026, 1, 18, 12, 0, 0, 0, time.UTC)
	for _, tc := range []struct{ zone, want string }{{"Etc/UTC", "12:00:00"}, {"Asia/Shanghai", "20:00:00"}} {
		data, err := zoneData(tc.zone) // 按生产内嵌规则生成 TZif 字节。
		if err != nil {
			t.Fatal(err)
		}
		// 设备写属性采用同一原子文件发布路径，inode 改变后旧规则必须失效。
		if err = atomicPropertyFile(path, data, 0600); err != nil {
			t.Fatal(err)
		}
		text, err := l.displayText(propertyState{}, now) // 空名称要求观察本地时区文件的更新。
		if err != nil || !strings.HasSuffix(text, tc.want) {
			t.Fatalf("%s %s %v", tc.zone, text, err)
		}
	}
	// 显式配置优先于已有本地文件缓存。
	text, err := l.displayText(propertyState{TimeZone: "Etc/UTC"}, now)
	if err != nil || !strings.HasSuffix(text, "12:00:00") {
		t.Fatal(text, err)
	}
}
