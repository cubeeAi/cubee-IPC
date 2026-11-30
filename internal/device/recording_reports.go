// 发送者属于一次 MQTT 连接，断线后必须结束这一工作者。
// 新的连接只在旧工作者退出后再建立自己的发送者。
// 本地录像工作者不依赖该连接的取消信号。
// 待发包已经随磁盘事实冻结，不在重连时重新生成时间。
// 每次扫描最多返回八条逻辑记录。
// 分包按原始顺序逐一发送，不在内存里堆积所有历史。
// 真实 Publish 确认后才提交下一待发序号。
// 进度提交失败允许重复发送，不能跳过未确认事实。
// 临时发送失败保留当前游标和磁盘进度，稍后有界重试。
// 卡故障不创建新的扫描协程，也不在日志里输出索引原文。
// 扫描耗时和网络等待分别受上下文限制。
// 每轮只使用一个顺序发送者，避免用尽 MQTT 在途额度。
// 封面流程沿用同一有限连接工作者，但 SDK 抓图在另一线程。
// 平台的最终封面核验不由发送成功推断。
// 录像索引由独立发送工作者补报，不在视频或磁盘回调里等待网络。
// 每条原始事件已随完成索引持久冻结，重连只恢复原字节和身份。
package device

import (
	"context"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"log/slog"
	"time"
)

// sendRecordingReports 属于一次 MQTT 连接，退出必须等待工作者释放。
// 扫描与网络均有截止时间，最多八条索引快照驻留内存。
func (l *liveCoordinator) sendRecordingReports(ctx context.Context, client mqtt.Client) {
	options, err := l.recordingConfig.Options(l.recordingRoot)
	if err != nil {
		return
	}
	cursor := ""
	ticker := time.NewTicker(5 * time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}
		if l.deletions.formatting() {
			cursor = ""
			continue
		}
		scan, cancel := context.WithTimeout(ctx, 3*time.Second)
		batch, next, err := l.catalog.ScanReports(scan, options.Storage, cursor)
		cancel()
		if err != nil {
			// 扫描失败时保留当前游标，已落盘的封面仍可独立补报。
			batch = nil
		}
	reports:
		for _, item := range batch {
			for part := item.Part; part < len(item.Packets); part++ {
				if l.deletions.formatting() {
					break reports
				}
				send, cancel := context.WithTimeout(ctx, 5*time.Second)
				err = client.Publish(send, mqtt.Message{Topic: l.topics.Event, Payload: item.Packets[part], QoS: 1})
				cancel()
				if err != nil {
					break reports
				}
				if err = recording.MarkReportSent(options.Storage, item.FileID, part+1); err != nil {
					slog.Warn("recording report progress not committed")
					break reports
				}
			}
		}
		// 当前页全部报告处理完才推进游标；失败不能越过未确认分包。
		if err == nil {
			cursor = next
		}
		if ctx.Err() != nil {
			return
		}
		// 沿用同一发送者的在途额度。封面允许与索引乱序到达，按 recordingId 关联。
		l.sendCovers(ctx, client)
	}
}
