// OSD 文本由设备侧时间规则生成，不使用浏览器时区。
// IANA 时区包含夏令时规则，不能用固定秒偏移替代。
// UTC 墙钟与录像索引不因显示格式设置而调整。
// 十二小时制需要同时输出 AM/PM。
// 显示文本只包含 C 端已支持的固定字符集合。
// 位图布局与字体由 C 媒体层负责，Go 不写厂商缓冲。
// 每秒只有一个更新机会，旧请求未完成时不另起工作者。
// 媒体未运行时不通过显示更新启动采集。
// 已停用摄像头时不会借 OSD 获取新的媒体引用。
// 配置快照发布后不可修改，工作者只读原子指针。
// 时区改变后下一次绘制采用新规则，不改写历史录像画面。
// SDK 执行失败不能在属性操作里回报 DONE。
// 定时更新失败不生成伪造显示状态或重启视频。
// OSD 由独立设备工作者定期更新；RTC、MQTT 和视频帧回调不操作 Region。
// 时区只改变显示转换，录像 UTC 索引和采集单调时间保持各自语义。
package device

import (
	"context"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"log/slog"
	"os"
	"time"
)

// displayZone 保存不可变的时区规则，夏令时仍按每次输入的 UTC 时刻换算。
// 文件身份只用于未显式配置时区时发现 /etc/localtime 被原子替换。
type displayZone struct {
	name     string         // 命名规则缓存使用完整 IANA 名称作为键。
	file     os.FileInfo    // 仅在使用设备本地时区时保留上次文件的元数据。
	location *time.Location // 同一份规则可处理不同日期的冬夏令时间。
}

// displayLocation 由显示事务串行调用，属性改变或本地文件替换后才重新解析。
func (l *liveCoordinator) displayLocation(name string) (*time.Location, error) {
	cached := l.zoneCache
	if name != "" {
		if cached.name == name && cached.location != nil { // 仅改变 12/24 小时格式时继续使用已解析规则。
			return cached.location, nil
		}
		_, loc, err := readZone(name)
		if err != nil {
			return nil, err // 解析失败不会用错误名称污染上次成功的缓存。
		}
		l.zoneCache = displayZone{name: name, location: loc}
		return loc, nil
	}
	info, err := os.Stat(l.timezonePath) // 显式时区为空时才跟踪本地时区文件。
	if err != nil {
		return time.Local, nil
	}
	if cached.file != nil && os.SameFile(info, cached.file) && info.Size() == cached.file.Size() && info.ModTime().Equal(cached.file.ModTime()) { // 识别原子替换，也识别同一 inode 上的内容更新。
		return cached.location, nil
	}
	// 只在读取成功后缓存。缺失或损坏时维持原来的本机时区回退，后续仍可重试。
	data, err := os.ReadFile(l.timezonePath)
	if err != nil {
		return time.Local, nil
	}
	loc, err := time.LoadLocationFromTZData("device-local", data) // 本地文件格式无效时沿用系统时区回退。
	if err != nil {
		return time.Local, nil
	}
	l.zoneCache = displayZone{file: info, location: loc}
	return loc, nil
}

// displayText 将当前时刻格式化为水印，不在逐秒热路径重建 IANA 时区归档。
func (l *liveCoordinator) displayText(state propertyState, now time.Time) (string, error) {
	location, err := l.displayLocation(state.TimeZone)
	if err != nil {
		return "", err
	}
	layout := "2006-01-02 15:04:05"
	if state.TimeFormat == "12h" {
		layout = "2006-01-02 03:04:05 PM"
	}
	return now.In(location).Format(layout), nil
}

// applyDisplay 在显示锁内把完整模式与当前本地时间交给唯一 C 媒体进程。
// 空闲时仅保留配置意图，不获取媒体引用，也不绕过摄像头许可。
// 两层显示属于同一条 H.264 编码输出，直播和录像不分别绘制。
// 调用成功只表示 SDK 接纳；实际画面仍由实板验收确认。
func (l *liveCoordinator) applyDisplay(ctx context.Context, state propertyState) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	// 保存空闲设备配置属于用户意图，硬件应用延后到受许可约束的启动。
	// 测试与尚未装配媒体的路径同样不会凭空制造一个显示执行器。
	if l.camera == nil || !l.camera.Running() {
		return nil
	}
	payload, err := l.displayPayload(state, time.Now())
	if err != nil {
		return err
	}
	// 完整载荷在发送前已生成，控制线程不会读取正在改变的配置结构。
	// 错误沿原路径返回属性事务，不把 socket 写出成功当作 SDK 完成。
	_, err = l.camera.DeviceControl(ctx, media.DeviceOSD, payload)
	return err
}

// displayPayload 生成模式与当前本地时间的有界载荷，不读写硬件。
// now 由调用者提供，便于核对跨日、夏令时及十二小时制边界。
// off 只含一个模式字节，不清除保留的时区与小时制选择。
func (l *liveCoordinator) displayPayload(state propertyState, now time.Time) ([]byte, error) {
	// 兼容没有模式字段的旧内存状态，持久恢复会显式迁移该字段。
	mode := state.OSDMode
	if mode == "" {
		mode = "off"
		if state.TimeFormat != "" {
			mode = "time"
		}
	}
	// 映射仅属于私有 CCP1，不把数值模式作为新的 MQTT 枚举发送。
	// 未知字符串拒绝，不能被归为默认开启或默认关闭。
	var value byte
	switch mode {
	case "off":
		value = 0
	case "time":
		value = 1
	case "timeLogo":
		value = 2
	default:
		return nil, errors.New("invalid OSD display mode")
	}
	// 关闭需要显式模式字节，不能复用空载荷而丢失命令版本语义。
	// 除当前模式外，不把字体、位图地址或本机路径放进 IPC。
	payload := []byte{value}
	if value != 0 {
		text, err := l.displayText(state, now)
		if err != nil {
			return nil, err
		}
		// 标准布局固定为 19/22 字节，包含 AM/PM 时仍小于协议 32 字节上限。
		payload = append(payload, text...)
	}
	return payload, nil
}

// prepareDisplay 是进程启动阶段的有界设置钩子，尚无媒体消费者。
// 首次启动与采集重建均恢复已提交的模式，不依赖恰好赶上下一秒。
// 钩子不能重新启停进程；失败由启动路径取消并回收当前候选。
func (l *liveCoordinator) prepareDisplay(ctx context.Context) error {
	l.displayMu.Lock()
	defer l.displayMu.Unlock()
	state := l.display.Load()
	if state == nil {
		return errors.New("OSD configuration unavailable at media startup")
	}
	// Process 已收到可恢复 IDR，但还没有允许共享角色订阅。
	// 此调用只借用运行实例，不会递归进入持有中的媒体启动锁。
	return l.applyDisplay(ctx, *state)
}

// refreshDisplay 在取得锁后读取快照，防止排队中的旧任务重放旧模式。
// 事务成功已经发布新快照，因此 MQTT 完成事件尚未处理也不会回退。
// 同一锁还约束时区变更，系统 TZif 与显示文本不会由两个任务交错更新。
func (l *liveCoordinator) refreshDisplay(ctx context.Context) error {
	l.displayMu.Lock()
	defer l.displayMu.Unlock()
	// 快照必须在锁内加载，排队的任务不得携带修改前的旧指针。
	// 运行检查也不会为已经停止的媒体重建 Region。
	state := l.display.Load()
	if state == nil || l.camera == nil || !l.camera.Running() {
		return nil
	}
	return l.applyDisplay(ctx, *state)
}

// observeDisplay 每秒最多更新一次，慢 SDK 不会产生并发绘制任务。
// 根上下文退出停止定时器；故障最多每分钟记录一次，不记录时间文本。
// 媒体关闭或未授权时不创建新引用，重建由启动钩子负责恢复覆盖层。
func (l *liveCoordinator) observeDisplay(ctx context.Context) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	var warned time.Time
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			work, cancel := context.WithTimeout(ctx, 1500*time.Millisecond)
			err := l.refreshDisplay(work)
			cancel()
			// 错误计时使用真实持续时间，设备校时不会制造无限日志。
			// 日志只含固定说明，避免意外输出时间载荷或底层媒体内容。
			if err != nil && ctx.Err() == nil && time.Since(warned) >= time.Minute {
				slog.Warn("OSD update failed; retry remains bounded")
				warned = time.Now()
			}
		}
	}
}
