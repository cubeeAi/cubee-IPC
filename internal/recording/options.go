// Package recording 管理本地全时录像、可恢复分片、时间索引与循环覆盖。
// 本包只接收完整编码 AU，不解码或重新编码视频，也不创建网络服务。
package recording

import (
	"context"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// 固定预算同时限制单个 AU、GOP、索引及文件规模。
// GOP 超限后丢弃未提交 GOP，等待新 IDR，不保留损坏参考链。
const (
	// MaxGOPBytes 限制压缩载荷；封装器另加固定头部预算。
	// 所有槽位与工作者暂存都必须在此上限外另行核算。
	MaxGOPBytes = 1024 * 1024
	// MaxGOPFrames 防止极短帧时长导致样本对象数量失控。
	MaxGOPFrames = 120
	// MaxIndexBytes 限制单个 JSON 快照的序列化和读取内存。
	MaxIndexBytes = 512 * 1024
	// MaxParts 限制每文件的分片数量，与时间限制同时生效。
	MaxParts = 512
	// DefaultSegmentSeconds 将缺省文件目标设为十分钟，减少正常索引上报频率。
	// 该值只补缺省，不覆盖用户已经保存的显式目标。
	DefaultSegmentSeconds = 600
	// MaxSegmentSeconds 与物模型 clipDurationSec 的新上限保持一致。
	MaxSegmentSeconds = 900
	// MaxIndexDurationUS 给最大十五分钟目标留一个完整 GOP 的对齐余量。
	// 实际轮转仍按目标、字节与分片预算中最先命中的条件执行。
	MaxIndexDurationUS = (MaxSegmentSeconds + 2) * 1000000
	// MaxFileBytes 为现有两秒 GOP 留出十五分钟文件空间，仍低于 FAT32 上限。
	// 这里只提高磁盘文件预算，不扩大 AU、GOP、队列或常驻媒体缓存。
	MaxFileBytes = 512 * 1024 * 1024
	// MinUTCUS 排除未校时的 1970 年，避免无意义录像进入时间轴。
	MinUTCUS int64 = 1577836800000000
	// MaxUTCUS 同时约束 UTC 算术范围，当前格式支持至 2100 年。
	MaxUTCUS int64 = 4102444800000000
)

// Options 是本地显式录像配置，不代表新增平台属性已经上线。
// 首版只执行 continuous；event 保留为互斥枚举并明确拒绝启用。
type Options struct {
	// Catalog 由设备协调器共享。独立写者在打开目录时建立自己的工作状态。
	Catalog *Catalog
	// Standby 可选，由设备存储侧持有已恢复的空闲写者。
	Standby *StandbyStore
	// Detection 独立于拍摄和录像许可，只对当前录像工作者生效。
	Detection DetectionConfig
	// recoveryContext 仅由 Runner 传递本代退出意图，普通查询不携带此字段。
	// nil 保留独立 OpenStore 的同步语义；取消不会缩减持久数据校验范围。
	recoveryContext context.Context
	// OnRecording 只接纳轻量通知，不得执行磁盘或 SDK 操作。
	OnRecording func(Index)

	// Audio 只表示本代真实音轨，用户意图与麦克风许可由设备层求交集。
	Audio bool
	// OpenAudio 从设备共享器取得引用，不能另建 AI 或媒体进程。
	OpenAudio func(context.Context) (*media.Audio, error)

	// Storage 必须指向已挂载、已准备的真实录像目录。
	Storage storage.Options
	// AutoMount 是独立的显式授权；设备启动观察者和 Runner 共用准备事务。
	// OpenStore、Query 和 Locate 不依据该字段产生挂载或目录写入。
	AutoMount *storage.MountIdentity
	// ResolveMountIdentity 替换同一张已登记卡完成格式化后的卷号，其他挂载约束保留。
	ResolveMountIdentity func(storage.MountIdentity) storage.MountIdentity
	// PrepareStorage 可与设备开机观察者共享 FAT 检查结果；独立 Runner 默认仅挂载。
	PrepareStorage func(context.Context, storage.Options, storage.MountIdentity) (bool, error)
	// Mode 不能同时取两个值，也不接受未约定的第三种模式。
	Mode string
	// Event 保存已经通过协议范围校验的预录、延录和窗口结束条件。
	Event EventOptions
	// SegmentSeconds 为目标文件长度，切分发生在完整 GOP 边界。
	SegmentSeconds int
	// MaxBytes 为应用配额；零表示采用文件系统容量的 UsagePercent。
	MaxBytes uint64
	// ReserveBytes 为索引与新片段保留实际可用空间。
	ReserveBytes uint64
	// UsagePercent 和 MaxSegments 分别限制容量水位和目录规模。
	UsagePercent int
	MaxSegments  int
	// SyncInterval 控制媒体和索引的持久提交节拍。
	SyncInterval time.Duration
}

// Validate 在访问文件或硬件前核对全部预算和模式。
// 两种模式共用存储限额，无效模式在取得采集引用前失败。
func (o Options) Validate() error {
	if err := o.Detection.validate(); err != nil {
		return err
	}
	if err := o.Storage.Validate(); err != nil {
		return err
	}
	if o.AutoMount != nil {
		if err := o.AutoMount.Validate(o.Storage); err != nil {
			return err
		}
	}
	if o.Mode != "continuous" && o.Mode != "events" {
		return errors.New("invalid recording mode")
	}
	if !o.Event.valid() {
		return errors.New("invalid event recording window settings")
	}
	if o.SegmentSeconds < 1 || o.SegmentSeconds > MaxSegmentSeconds {
		return errors.New("recording segment seconds must be within 1..900")
	}
	if o.UsagePercent < 1 || o.UsagePercent > 98 {
		return errors.New("recording usage percent must be within 1..98")
	}
	// 配额以 uint64 表示，ARMv7 上也不得截成 int。
	// 下限须足以容纳至少一组当前文件及待追加 GOP，超限明确失败。
	if o.MaxBytes != 0 && (o.MaxBytes < 4*1024*1024 || o.MaxBytes > 1<<40) {
		return errors.New("recording quota must be zero or within 4 MiB..1 TiB")
	}
	if o.ReserveBytes < 4*1024*1024 || o.ReserveBytes > 16<<30 {
		return errors.New("recording reserve must be within 4 MiB..16 GiB")
	}
	if o.MaxSegments < 2 || o.MaxSegments > 16384 {
		return errors.New("recording segment count must be within 2..16384")
	}
	// 同步节拍不是 SDK 回调周期，也不是物理断电丢失承诺。
	// 这里只限定工作者可接受范围，真实持久性由介质和文件系统共同决定。
	if o.SyncInterval < time.Second || o.SyncInterval > 30*time.Second {
		return errors.New("recording sync interval must be within 1s..30s")
	}
	return nil
}
