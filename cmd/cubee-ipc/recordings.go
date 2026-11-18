// 本地索引查询只读介质，不连接平台、不启动摄像头或录像。
// 输出稳定标识与时间范围，后续客户端回放授权不在此入口伪造。
package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
)

// recordingQuery 复用显式配置中的介质身份和目录。
// RFC3339 必须含时区，避免开发机和板卡的本地时区改变查询范围。
func recordingQuery(ctx context.Context, cfg config.Config, seek, from, to string, limit int, cursor string) error {
	// 配置缺少 recording 时仍可用默认介质身份进行只读历史查询。
	// 读取选项不改变 enabled，运行查询不会在无人观看时启动录像。
	// 调用者已将此模式与 --connect 及各媒体探测模式互斥。
	local := config.RecordingConfig{}
	if cfg.Recording != nil {
		local = *cfg.Recording
	}
	// 复用录制侧路径和预算校验，查询者不能另指定任意媒体绝对路径。
	// 正式命令通过带截止时间的上下文约束分页扫描。
	options, err := local.Options(cfg.Storage.RecordingRoot)
	if err != nil {
		return err
	}
	// 接受 RFC3339Nano 的显式时区，统一换成 UTC 微秒与索引比较。
	// 不使用设备当前本地时区，也不根据日期字符串猜测一天的范围。
	// 时间格式失败在访问文件系统之前返回。
	parse := func(value string) (int64, error) {
		stamp, err := time.Parse(time.RFC3339Nano, value)
		if err != nil {
			return 0, errors.New("recording query requires RFC3339 timestamps with timezone")
		}
		return stamp.UnixMicro(), nil
	}
	// 两种结果仅在成功完成查询后统一编码，错误不会输出半个成功对象。
	// 列表返回实际覆盖摘要，seek 返回恢复点；二者均不含原始媒体内容。
	// CLI 不创建持久读锁，因此结果对应文件可能在之后被循环覆盖淘汰。
	// 未来远程读者应处理此失效并取得正式短期授权，而非相信永久路径。
	// 本地查询无需 device-secret，不能为了查索引读取或打印平台鉴权材料。
	var result any
	// seek 与列表使用同一个结果写出通道；任何定位错误都保持非零退出。
	// 返回 ID、初始化长度和完整分片范围，后续播放器无需从头扫描 MP4。
	if seek != "" {
		target, err := parse(seek)
		if err != nil {
			return err
		}
		result, err = recording.Locate(ctx, options.Storage, target)
		if err != nil {
			return fmt.Errorf("locate recording: %w", err)
		}
	} else {
		// 列表上下界都必须提供且可解析；反向或超限范围由 Query 统一拒绝。
		// 分页大小与稳定游标沿用录制目录的有界查询约定。
		lower, err := parse(from)
		if err != nil {
			return err
		}
		upper, err := parse(to)
		if err != nil {
			return err
		}
		result, err = recording.Query(ctx, options.Storage, lower, upper, limit, cursor)
		if err != nil {
			return fmt.Errorf("list recordings: %w", err)
		}
	}
	// 输出不包含平台凭据或媒体载荷；写出失败不得报告查询通过。
	// 标准输出只编码一份完整 JSON，日志与错误不能混成伪成功数据。
	// 实际媒体读取、远程鉴权及 HTTP Range 并未由该命令实现。
	// 写 stdout 失败必须返回调用者，不能仅打印后继续报告成功。
	return json.NewEncoder(os.Stdout).Encode(result)
}
