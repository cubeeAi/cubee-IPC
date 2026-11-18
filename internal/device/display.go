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
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"os"
	"time"
)

// displayText 使用设备实际时区输出固定宽度时间文本。
// 12 小时制必须带 AM/PM，不能仅去掉二十四小时信息。
func (l *liveCoordinator) displayText(state propertyState, now time.Time) (string, error) {
	location := time.Local
	if state.TimeZone != "" {
		data, err := zoneData(state.TimeZone)
		if err != nil {
			return "", err
		}
		location, err = time.LoadLocationFromTZData(state.TimeZone, data)
		if err != nil {
			return "", err
		}
	} else if data, err := os.ReadFile(l.timezonePath); err == nil {
		if actual, err := time.LoadLocationFromTZData("device-local", data); err == nil {
			location = actual
		}
	}
	layout := "2006-01-02 15:04:05"
	if state.TimeFormat == "12h" {
		layout = "2006-01-02 03:04:05 PM"
	}
	return now.In(location).Format(layout), nil
}

// observeDisplay 仅在已有媒体运行且显示属性已真实接通过时更新。
// 每秒最多一次请求，SDK 超时期间不会创建第二个更新工作者。
func (l *liveCoordinator) observeDisplay(ctx context.Context) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case now := <-ticker.C:
			// 主循环发布的是完成后的不可变快照，工作者不能写回属性结构。
			// 每轮重新取快照，使时区更新无需停掉采集或重建 RTC 房间。
			// 失败的定时绘制留待下一轮，不把它反向修改成持久配置成功。
			state := l.display.Load()
			if state == nil || state.TimeFormat == "" || !l.camera.Running() {
				continue
			}
			text, err := l.displayText(*state, now)
			if err != nil {
				continue
			}
			work, cancel := context.WithTimeout(ctx, 1500*time.Millisecond)
			_, _ = l.camera.DeviceControl(work, media.DeviceClock, []byte(text))
			cancel()
		}
	}
}
