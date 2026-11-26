// Package playback 实现独立录像回放的有界控制，不拥有现场采集通道。
// 所有协议状态由 Run 串行修改，媒体读取仅由一个可取消工作者执行。
package playback

import (
	"context"
	"errors"
	"log/slog"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
)

// Topic 与正式协议保持独立，不扩大语音控制的 1024 字节预算。
const Topic = "cubee.ipc.playback.v1"

// MaxPacket 同时约束 SDK 回调复制与发送 JSON 的完整长度。
const MaxPacket = 4096

// MaxInteger 为客户端可精确表示的最大协议序号。
const MaxInteger uint64 = 9007199254740991

// ErrAwaitKeyframe 表示丢包后当前增量帧不应发送，等待下一组自带参数的 IDR。
var ErrAwaitKeyframe = errors.New("playback waiting for recovery IDR")

// Reader 由读取工作者独占，暂停必须 Close，恢复必须重新 Open。
type Reader interface {
	// Info 只返回当前已复核的真实文件信息。
	Info() recording.PlaybackInfo
	// Next 交付完整 AU，EOF 与介质失效必须区分。
	Next(context.Context) (recording.PlaybackFrame, error)
	// Close 释放固定目录及有界媒体缓存。
	Close() error
}

// Transport 的媒体调用由唯一工作者串行执行，Send 由独立单发送者调用。
type Transport interface {
	// Invalidate 只更新内存门禁，不能在控制回调内等待 SDK 或磁盘。
	Invalidate(uint64)
	// Start 创建新 SID 并成功交付首个 IDR，返回实际 SID。
	Start(context.Context, uint64, media.Frame) (string, error)
	// StartAudio 发布当前代次的标准 Opus 轨道，返回服务端 SID。
	StartAudio(context.Context, uint64) (string, error)
	// Write 只允许当前代次发送，输入载荷借用到返回。
	Write(context.Context, uint64, media.Frame) error
	// Stop 取消发布，返回前关闭轨道；不应断开控制房间。
	Stop() error
	// Send 可靠控制与可丢进度分别传入，错误结束本次会话。
	Send(context.Context, []byte, bool) error
	// Close 幂等断房，用于取消时解除 SDK 网络等待。
	Close() error
}

// AudioEncoder 只接受索引已验证的 raw AAC，每个返回值包含完整 20 ms Opus 包。
type AudioEncoder interface {
	Decode([]byte) ([][]byte, error)
	Close()
}

// InitialPlayback 是平台在建会时指定的首个录像与 UTC 毫秒起播位置。
type InitialPlayback struct {
	RecordingID string `json:"recordingId"`
	PositionAt  string `json:"positionAt"`
}

// Valid 校验逻辑录像标识与定位时间，实际可播区间由读卡工作者检查。
func (p InitialPlayback) Valid() bool {
	_, ok := openingSelection(p.RecordingID, p.PositionAt)
	return ok
}

// Options 在可信建会后冻结，所有字段在创建 Controller 时校验。
// 这里的作用域来自已验证的平台命令，不能由 data 消息替换。
// Options 在整个观看生命周期内只读，避免逐请求回查平台。
// 设备能力与历史音频授权分别保存，许可不会生成尚未实现的编解码器。
// 读取器工厂只在工作者调用，控制循环不直接等待 TF。
type Options struct {
	// Initial 为空时预热控制房间，首次收到选片请求后才读卡。
	Initial InitialPlayback
	// Ready 在本设备已入房且观察到获授权观看者后关闭。等待期间可定位首个 IDR。
	// nil 表示传输已就绪，供已建立控制连接的调用方使用。
	Ready                               <-chan struct{}
	DeviceID, SessionID, ViewerIdentity string
	// 只支持 sd0、通道零的本地全时录像，不能错误映射其他存储。
	StorageID string
	Channel   int
	// ActiveUntil 是观看结束上限，不等同于 JWT 的入房有效期。
	ActiveUntil  time.Time
	AudioAllowed bool
	// OpenAudio 只在请求历史声音且授权、文件均满足时调用；nil 表示无解码能力。
	OpenAudio func(context.Context) (AudioEncoder, error)
	// Open 不接收客户端路径，始终在设备核对过的存储范围查找逻辑身份。
	// 失败由工厂自行释放部分资源；只有 err==nil 才向工作者移交有效 Reader。
	// 错误结果中的类型化 nil 不能作为已打开句柄参与统一 Close。
	Open      func(context.Context, string, time.Time, time.Time) (Reader, error)
	Transport Transport
	// Logger 仅接收控制元数据；nil 使用进程默认日志。
	// 测试可注入独立捕获器，不修改进程全局日志状态。
	Logger *slog.Logger
}

// Range 是按索引精度序列化的 UTC 毫秒区间。
type Range struct {
	StartAt string `json:"startAt"`
	EndAt   string `json:"endAt"`
}

// State 对应完整设备事实，空选片和未发布轨道显式返回 null。
// Generation 表示最新设备意图，Phase 描述该意图的执行事实。
// Source、StorageID、Channel 是本次会话冻结值，每个完整状态都返回。
// RecordingID 为空时没有选片，不能从最近媒体轨道猜出默认录像。
// RequestedAt 与 PositionAt 分开，关键帧定位可能早于请求时间。
// WindowEndAt 是本次窗口，Range 是来源的当前真实覆盖。
// Rate、AudioEnabled、GapPolicy 表达明确选项，不替代能力发现。
// HasAudio 未读取时为 null，不能因没有发布音轨就声明文件无声音。
// 两个 TrackSID 只有发布成功后才赋值，取消后必须清空。
// Reason 表示自然结束原因，ErrorCode 表示执行失败。
// NextAvailableAt 只是跳转提示，不能自动授予另一个来源的访问。
type State struct {
	Generation      uint64  `json:"generation"`
	Phase           string  `json:"phase"`
	Source          string  `json:"source"`
	StorageID       string  `json:"storageId"`
	Channel         int     `json:"channel"`
	RecordingID     *string `json:"recordingId"`
	RequestedAt     *string `json:"requestedAt"`
	PositionAt      *string `json:"positionAt"`
	WindowEndAt     *string `json:"windowEndAt"`
	Range           *Range  `json:"range"`
	Rate            int     `json:"rate"`
	AudioEnabled    bool    `json:"audioEnabled"`
	HasAudio        *bool   `json:"hasAudio"`
	GapPolicy       string  `json:"gapPolicy"`
	VideoTrackSID   *string `json:"videoTrackSid"`
	AudioTrackSID   *string `json:"audioTrackSid"`
	Reason          string  `json:"reason,omitempty"`
	ErrorCode       string  `json:"errorCode,omitempty"`
	NextAvailableAt *string `json:"nextAvailableAt,omitempty"`
}

// request 的指针字段区分缺失必填值与合法零值，不把默认值误当授权。
// Schema、Topic、Type 都来自外部，必须与当前数据通道共同核对。
// ID 用于请求幂等，不与 MQTT 建会请求或录像身份混用。
// Seq 只在发送方本次会话内递增，重投保留原值。
// TS 与 Expires 使用浮点秒以保留小数，不是 Unix 毫秒。
// Payload 在外层解析后赋值，不让 JSON 把字节切片解释为 Base64。
type request struct {
	Schema  int     `json:"schemaVersion"`
	Topic   string  `json:"topic"`
	Type    string  `json:"type"`
	ID      string  `json:"reqId"`
	Session string  `json:"sessionId"`
	Device  string  `json:"deviceId"`
	Source  string  `json:"source"`
	Target  string  `json:"target"`
	Seq     uint64  `json:"seq"`
	TS      float64 `json:"ts"`
	Expires float64 `json:"expiresAt"`
	Payload []byte  `json:"-"`
}

// params 只保存协议中明确支持的操作参数，未知可选字段不产生副作用。
// Generation 必须显式出现，合法的零不能与缺字段混淆。
// Play 的指针使 seek 可以要求布尔值，而 open 可以使用默认 true。
// Rate 与 Audio 在 open 中默认一倍速、无声，不绕过授权。
// Position 与 End 必须经 parseAt，不能直接参与时间算术。
type params struct {
	Generation  *uint64 `json:"expectedGeneration"`
	RecordingID string  `json:"recordingId"`
	Position    string  `json:"positionAt"`
	End         string  `json:"endAt"`
	Play        *bool   `json:"play"`
	Rate        *int    `json:"rate"`
	Audio       *bool   `json:"audioEnabled"`
	Gap         string  `json:"gapPolicy"`
}

// stamp 固定 UTC 毫秒表示，不让 time.Time 的可变小数位泄漏到线协议。
func stamp(t time.Time) string { return t.UTC().Format("2006-01-02T15:04:05.000Z") }

// atPointer 为完整状态创建独立字符串值，工作者不会修改它。
func atPointer(t time.Time) *string { s := stamp(t); return &s }

// rangeValue 只返回当前覆盖，不把全部录像索引再次塞进小包。
func rangeValue(r recording.PlaybackRange) *Range {
	return &Range{stamp(r.StartAt), stamp(r.EndAt)}
}

// parseAt 只接受带三位毫秒和 Z 的规范 UTC，排除本地时区及秒/毫秒混用。
func parseAt(s string) (time.Time, error) {
	t, err := time.Parse("2006-01-02T15:04:05.000Z", s)
	if err != nil || stamp(t) != s || t.UnixMicro() < recording.MinUTCUS || t.UnixMicro() >= recording.MaxUTCUS {
		return time.Time{}, errors.New("invalid recording UTC")
	}
	return t, nil
}
