// 本文件检查本地录像开启条件和资源预算，不访问设备或连接平台。
// 旧配置缺省不能因新增字段而开始录像，互斥模式也不能静默降级。
// 自动挂载字段只登记本地权限，配置转换不会立即执行存储准备。
package config

import (
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// TestRecordingRequiresExplicitMode 验证开启意图和模式必须同时明确。
// 未启用的旧配置可获得查询默认值，但该过程本身没有录制副作用。
// event 是后续功能，当前拒绝它比悄悄改成 continuous 更准确。
func TestRecordingRequiresExplicitMode(t *testing.T) {
	// 配置转换是纯计算，不应为了验证缺省模式访问板端路径。
	// 因此主机结果只证明参数合同，不代表任何 TF 就绪结论。
	root := "/mnt/mmcblk0p1/cubee/recordings"
	// 缺省模式仅服务关闭状态及只读查询，默认同步和空间预算必须有界。
	options, err := (RecordingConfig{}).Options(root)
	if err != nil || options.Mode != "continuous" || options.SegmentSeconds != 600 || options.SyncInterval != 5*time.Second || options.ReserveBytes != 256*1024*1024 {
		t.Fatal(options, err)
	}
	// 启用时漏写模式属于配置错误，不能根据旧字段推断用户隐私意图。
	if _, err = (RecordingConfig{Enabled: true}).Options(root); err == nil {
		t.Fatal("enabled recording accepted implicit mode")
	}
	// 单值模式拒绝未实现值与组合值，不创建并行的两套录制器。
	for _, mode := range []string{"event", "continuous,event", "both"} {
		if _, err = (RecordingConfig{Enabled: true, Mode: mode}).Options(root); err == nil {
			t.Fatal("unsupported mode accepted", mode)
		}
	}
}

// TestRecordingExplicitSegmentOverridesDefault 验证新默认不会覆盖已有显式值。
// 升级只补缺省，短片调试配置和用户原有六十秒策略继续有效。
// 上下界都经过 Options 校验，不把六百秒当成固定且不可配置的片长。
func TestRecordingExplicitSegmentOverridesDefault(t *testing.T) {
	for _, seconds := range []int{1, 60, 600, 900} {
		options, err := (RecordingConfig{SegmentSeconds: seconds}).Options("/mnt/mmcblk0p1/cubee/recordings")
		if err != nil || options.SegmentSeconds != seconds {
			t.Fatalf("explicit segment %d changed: %v", seconds, err)
		}
	}
}

// TestRecordingRejectsUnsafeBudgets 覆盖会影响内存、同步和实际落盘目标的边界。
// 每个案例只改变一个条件，错误须在取得任何存储或硬件前返回。
// 测试使用配置值，不把人工目录或模拟容量当作板卡验收。
func TestRecordingRejectsUnsafeBudgets(t *testing.T) {
	cases := []RecordingConfig{
		// 极小配额无法同时承载当前片段、下一个 GOP 和原子索引替换。
		{MaxBytes: 1},
		// 文件长度、目录数量和同步频率分别限制不同资源，不能互相替代。
		{SegmentSeconds: 901}, {MaxSegments: 1}, {SyncSeconds: 31},
		// 容量水位不可用到百分之百，预留空间也不可小于最小值。
		{UsagePercent: 100}, {ReserveBytes: 1},
		// 根分区和相对目录均不属于专用 TF 目标。
		{MountPoint: "/"}, {Device: "mmcblk0p1"},
	}
	for _, cfg := range cases {
		cfg.Enabled, cfg.Mode = true, "continuous"
		if _, err := cfg.Options("/mnt/mmcblk0p1/cubee/recordings"); err == nil {
			t.Fatal("unsafe configuration accepted", cfg)
		}
	}
}

// TestRecordingAutoMountIsExplicitAndCopied 验证旧配置不获得自动挂载权限。
// 显式对象也只转换成不可变参数，不在配置阶段执行介质操作。
// 身份副本避免调用者修改配置后悄悄改变工作者可挂载的卡。
func TestRecordingAutoMountIsExplicitAndCopied(t *testing.T) {
	// 旧配置已经部署，新增字段缺省必须保持其原来的存储行为。
	// 这个检查防止升级后把未授权介质自动挂载为录像卡。
	cfg := RecordingConfig{Enabled: true, Mode: "continuous"}
	options, err := cfg.Options("/mnt/mmcblk0p1/cubee/recordings")
	if err != nil || options.AutoMount != nil {
		t.Fatal(options, err)
	}
	// 空对象必须失败，自动挂载不接受“任意已经插入的卡”。
	cfg.AutoMount = &storage.MountIdentity{}
	if _, err = cfg.Options("/mnt/mmcblk0p1/cubee/recordings"); err == nil {
		t.Fatal("accepted wildcard card identity")
	}
	// 合法身份被独立复制；本用例仍不读取任何真实设备。
	cfg.AutoMount = &storage.MountIdentity{CardCID: "00112233445566778899aabbccddeeff", VolumeID: "1234abcd", StartSector: 32768, Sectors: 244244480}
	options, err = cfg.Options("/mnt/mmcblk0p1/cubee/recordings")
	if err != nil {
		t.Fatal(err)
	}
	// 转换完成后改变配置对象，工作选项仍应保留原登记身份。
	// 后台不得因外部可变指针而在未重新授权时接受另一张卡。
	cfg.AutoMount.CardCID = "ffeeddccbbaa99887766554433221100"
	if options.AutoMount.CardCID == cfg.AutoMount.CardCID {
		t.Fatal("options borrowed mutable identity")
	}
}
