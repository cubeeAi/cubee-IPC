// Package main 提供设备主控与互斥的现场诊断入口。
// 默认模式只加载配置，实际连接必须由命令行显式选择。
// MQTT 控制、媒体采集和启动证据检查具有各自的退出路径。
// 诊断成功只代表所选检查通过，不代表其他硬件功能可用。
package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"os"
	"os/signal"
	"syscall"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/device"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// main 解析运行模式，并把进程信号转换为可取消的上下文。
// 参数冲突使用退出码 2，配置或运行失败使用退出码 1。
// 正常退出及收到取消信号后结束控制循环不报告为业务故障。
func main() {
	// 配置路径可以替换，默认使用无凭据样例。
	// 运行模式均默认关闭，启动程序不会隐式上线。
	path := flag.String("config", "configs/device.example.json", "device configuration path")
	connect := flag.Bool("connect", false, "connect configured MQTT controls and optional real camera/LiveKit")
	// 连接诊断包含应用层 getConfig，超过握手检查。
	// hold 只观察同一条已认证连接。
	probe := flag.Bool("probe-mqtt", false, "verify MQTT TLS, subscriptions and getConfig, then exit without telemetry or media")
	hold := flag.Duration("probe-hold", 0, "observe the diagnostic MQTT connection after getConfig, up to 10m")
	probeMedia := flag.Bool("probe-media", false, "verify real C/Go capture and requested IDR without platform connections")
	probeBoot := flag.Bool("probe-boot", false, "read actual OS boot UUID and supported reset evidence without network or media")
	// 本地回看索引诊断与联网/采集模式互斥，默认不开启。
	recordList := flag.Bool("recording-list", false, "list committed recording intervals without network or capture")
	recordSeek := flag.String("recording-seek", "", "locate a committed recording at an RFC3339 timestamp")
	recordFrom := flag.String("recording-from", "", "inclusive RFC3339 query start")
	recordTo := flag.String("recording-to", "", "exclusive RFC3339 query end")
	recordLimit := flag.Int("recording-limit", 128, "recording page size within 1..128")
	recordAfter := flag.String("recording-after", "", "opaque recording cursor from the previous page")
	flag.Parse()
	// 必须区分没有提供 seek 与显式提供空值，空参数不能静默落入默认模式。
	// 列表范围和分页参数只服务于列表，不能与定位或联网模式混用。
	// 参数关系先于配置读取，非法调用不会意外连接平台或启动采集。
	seekSelected := false
	flag.Visit(func(value *flag.Flag) {
		if value.Name == "recording-seek" {
			seekSelected = true
		}
	})
	// 控制、诊断与两种查询入口互斥，避免同一进程同时接管控制与采集诊断。
	// 保活观察只服务于 MQTT 诊断，且必须落在规定的时间预算内。
	// 先检查参数关系，再读取配置或访问任何设备资源。
	modes := 0
	for _, selected := range []bool{*connect, *probe, *probeMedia, *probeBoot, *recordList, seekSelected} {
		if selected {
			modes++
		}
	}
	// 模式数与观察预算先统一校验。
	// 非法组合返回参数错误，不进入任何诊断分支。
	if modes > 1 || *hold < 0 || *hold > device.MaxProbeHold || *hold != 0 && !*probe ||
		!*recordList && (*recordFrom != "" || *recordTo != "" || *recordAfter != "" || *recordLimit != 128) ||
		seekSelected && *recordSeek == "" {
		fmt.Fprintln(os.Stderr, "choose one control, diagnostic or recording-query mode; --probe-hold requires --probe-mqtt; recording range/cursor flags require --recording-list")
		os.Exit(2)
	}

	// 启动诊断直接读取内核证据，因此不依赖应用配置。
	// 输出仅包含实际启动标识与可识别的复位原因。
	// 无法获取真实证据时退出，不生成替代标识。
	if *probeBoot {
		info, err := device.InspectBoot()
		if err != nil {
			fmt.Fprintln(os.Stderr, "boot diagnostic:", err)
			os.Exit(1)
		}
		// 启动信息按一个 JSON 对象输出，便于脚本读取。
		// 输出失败也视为本次诊断失败。
		if err = json.NewEncoder(os.Stdout).Encode(info); err != nil {
			os.Exit(1)
		}
		return
	}
	// 所有需要设备配置的模式共用同一套严格校验。
	// 配置读取失败时停止，防止带着不完整参数启动子进程或网络。
	cfg, err := config.Load(*path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "configuration:", err)
		os.Exit(1)
	}

	// 历史查询独立于 enabled，停止录像后仍可列出已提交文件。
	// 显式配置仅确定介质身份，不因此授予任何远程播放权限。
	// SIGTERM 和超时共同约束扫描，底层内核 I/O 阻塞仍须如实保留限制。
	// 成功仅代表元数据查询，不代表已经发送视频到客户端。
	// 命令行错误写 stderr，stdout 保持单份 JSON 便于调用方解析。
	// 查询返回即结束本进程，不进入后面的网络或媒体诊断分支。
	// 没有新增 MQTT topic 或平台消息，协议合同继续沿用正式定义。
	if *recordList || seekSelected {
		// 查询受取消与十秒预算约束，不创建媒体进程或读取设备密钥。
		ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
		defer stop()
		query, cancel := context.WithTimeout(ctx, 10*time.Second)
		defer cancel()
		if err := recordingQuery(query, cfg, *recordSeek, *recordFrom, *recordTo, *recordLimit, *recordAfter); err != nil {
			fmt.Fprintln(os.Stderr, "recording query:", err)
			os.Exit(1)
		}
		return
	}

	if *connect || *probe || *probeMedia {
		// SIGINT 和 SIGTERM 统一取消子任务。
		// 正常返回时释放信号订阅，具体资源由各模块按上下文回收。
		ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
		// 退出时注销信号监听，防止后台资源残留。
		defer stop()
		// 媒体诊断独占本次采集进程，验证完整帧和主动请求的 IDR。
		// 统计结果只记录帧数、字节数和编码配置，不记录音视频内容。
		if *probeMedia {
			// 只有真实探测返回成功才记录通过。
			// 失败保留采集诊断上下文，不输出媒体内容。
			result, err := media.Probe(ctx, cfg.Media.Executable, cfg.Media.BoardConfig, cfg.Media.SocketPath)
			if err != nil {
				fmt.Fprintln(os.Stderr, "C/Go capture diagnostic:", err)
				os.Exit(1)
			}
			slog.Info("C/Go real capture and IDR diagnostic passed", "frames", result.Frames, "keyframes", result.Keyframes, "encoded_bytes", result.Bytes, "video_codec", result.Codec, "h264_profile", result.Profile)
			return
		}
		// MQTT 诊断只检查 TLS、订阅及 getConfig 合同。
		// 观察时长结束即断开；成功日志不宣称硬件采集或遥测已通过。
		if *probe {
			// 该调用自带连接与请求预算。
			// 日志使用已校验的平台字段，不回显鉴权消息。
			platform, err := device.ProbeFor(ctx, cfg, *hold)
			if err != nil {
				fmt.Fprintln(os.Stderr, "MQTT diagnostic:", err)
				os.Exit(1)
			}
			slog.Info("MQTT TLS、订阅与 getConfig 诊断通过；未上报硬件状态", "device_id", cfg.DeviceID, "product_key", platform.ProductKey, "telemetry_interval_sec", platform.TelemetryIntervalSec, "connection_observed_for", *hold)
			return
		}
		// 正式模式交由设备层管理重连、命令及会话。
		// 上下文取消属于有序退出，其他错误向调用者明确报告。
		if err := device.Run(ctx, cfg); err != nil && !errors.Is(err, context.Canceled) {
			fmt.Fprintln(os.Stderr, "MQTT control:", err)
			os.Exit(1)
		}
		return
	}

	// 未选择执行模式时到此返回，便于离线核对配置文件。
	slog.Info("配置已加载；未建立网络或媒体连接", "device_id", cfg.DeviceID)
}
