// 用真实临时文件和真实目录同步测试删除，只以替身提供挂载身份。
// 测试范围包含活跃逻辑窗口、已结束跨文件录像和历史卷缺省。
// 跨文件用例建立相邻的第二个逻辑窗口以验证物理文件隔离。
// 同一目标重复删除必须在可确认卷和索引状态的前提返回成功。
// 不涉及真实 TF 卡或外部网络。
package recording

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

// TestDeleteLogicalRecording 验证跨文件事件按整个业务 ID 删除，其他事件和活跃录像保留。
func TestDeleteLogicalRecording(t *testing.T) {
	// 建立一个持有排他目录锁的事件录像写者。目录归 testing 清理。
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	defer s.Close() // 退出时释放目录写锁及所有媒体句柄。
	// 注入明确卷号，确保索引写入原始卷号而不是伪造快照。
	const volume = "01AB32CD"
	s.dir.(*testDirectory).volumeID = volume // 随后探测到有效卷仍不能补造旧索引的归属。
	target, err := s.BeginEvent()            // 先取逻辑身份，再提交多个媒体成员。
	requireEventOK(t, err)
	writeEventGOP(t, s, MinUTCUS, 0)                                                        // 真实写入可以被读取器查到的合法物理片段。
	writeEventGOP(t, s, MinUTCUS, 1000000)                                                  // 第二次写入触发分片轮转。
	if code := s.deleteRecording(t.Context(), volume, target); code != "RECORDING_ACTIVE" { // 活跃逻辑录像中已轮转段也要保留。
		t.Fatalf("active recording: %q", code)
	}
	requireEventOK(t, s.EndEvent("inactive"))
	targetClips := append([]closedClip(nil), s.history...) // 复制受管文件标识用于后续检查。
	// 文件成员数量来自真实轮转后的历史，避免只删单个文件也错误通过。
	if len(targetClips) != 2 {
		t.Fatalf("expected two physical members, got %d", len(targetClips))
	}
	// 封面删到实际图片，独立待发录像事实仍沿用原消息身份。
	for _, clip := range targetClips {
		requireEventOK(t, os.WriteFile(filepath.Join(path, clip.id+".jpg"), []byte("fixture"), 0600))
	}
	other, err := s.BeginEvent() // 建立另一个应该保留的独立逻辑段。
	requireEventOK(t, err)
	writeEventGOP(t, s, MinUTCUS+4000000, 0) // 时间边界刻意与目标分开。
	requireEventOK(t, s.EndEvent("inactive"))
	if code := s.deleteRecording(t.Context(), "0BADCAFE", target); code != "VOLUME_MISMATCH" { // 相同 ID 换卷后必须被明确拒绝。
		t.Fatalf("wrong volume: %q", code)
	}
	if len(s.history) != 3 { // 失败确认不能将任何目标成员从可见范围摘除。
		t.Fatal("wrong volume changed history")
	}
	if code := s.deleteRecording(t.Context(), "01ab32cd", target); code != "" { // 十六进制大小写不改变实际卷。
		t.Fatalf("logical recording delete failed: %q", code)
	}
	if code := s.deleteRecording(t.Context(), volume, target); code != "" { // 同卷复查缺项视为幂等成功。
		t.Fatalf("deleted recording replay failed: %q", code)
	}
	// 检查其他业务段和实际配额一起保留，回收大小取物理媒体及索引。
	if len(s.history) != 1 || s.history[0].logical != other || s.used != s.history[0].bytes {
		t.Fatal("deleted recording affected another logical recording")
	}
	for _, clip := range targetClips {
		// 分开检查正式索引、最终媒体、图片和中间墓碑全部退出受管目录。
		for _, suffix := range []string{".mp4", ".idx", ".jpg", ".deleting"} {
			if _, err := os.Stat(filepath.Join(path, clip.id+suffix)); !errors.Is(err, os.ErrNotExist) {
				t.Fatalf("left %s after deletion: %v", suffix, err)
			}
		}
	}
	if _, err := os.Stat(filepath.Join(path, s.history[0].id+".mp4")); err != nil { // 检查真实文件，避免只保留内存摘要。
		t.Fatal("removed non-target media", err)
	}
}

// TestDeleteLegacyRecordingWithoutVolume 验证联调时当前卷可删除缺少原卷号的已完成录像。
// 目录来自私有临时根，卷号由替身提供，媒体和索引使用正常 Store 提交。
func TestDeleteLegacyRecordingWithoutVolume(t *testing.T) {
	s := openTestStore(t, t.TempDir(), testOptions())
	defer s.Close()
	const volume = "01AB32CD"
	writeEventGOP(t, s, MinUTCUS, 0)
	requireEventOK(t, s.Finish("inactive"))
	clip := s.history[0]
	// 真实历史索引仍没有原卷号，当前挂载卷必须先通过正常核对。
	s.dir.(*testDirectory).volumeID = volume
	if code := s.deleteRecording(t.Context(), "0BADCAFE", clip.logical); code != "VOLUME_MISMATCH" {
		t.Fatalf("wrong mounted volume accepted: %q", code)
	}
	if code := s.deleteRecording(t.Context(), volume, clip.logical); code != "" {
		t.Fatalf("legacy recording deletion failed: %q", code)
	}
	// 核对实际目录结果，避免仅改变上报状态也通过用例。
	if _, err := readIndex(s.dir, clip.id); !errors.Is(err, os.ErrNotExist) {
		t.Fatal("legacy index remained after successful deletion", err)
	}
}

// noRecoveryScanDirectory 带真实目录句柄，但一旦被请求全量枚举就让测试失败。
type noRecoveryScanDirectory struct {
	directory
}

// Names 捕获同一挂载的删除重开 Store 时任何意外的恢复扫描。
func (d noRecoveryScanDirectory) Names(func(string) error) error {
	return errors.New("unexpected directory recovery for standby store")
}

// TestStoppedRecordingReusesStoreAcrossDeletions 验证正常停录交出的锁及摘要跨命令复用。
// 两批实际删除不同文件。相同卷号重新挂载时必须释放旧对象并执行新一轮恢复。
func TestStoppedRecordingReusesStoreAcrossDeletions(t *testing.T) {
	const volume = "01AB32CD"
	path := t.TempDir()
	options := testOptions()
	options.Standby = &StandbyStore{}
	defer options.Standby.Close()

	store := openTestStore(t, path, options)
	store.dir.(*testDirectory).volumeID = volume
	// 先以真实录像写者完成两个逻辑段，再把已结束的 Store 交给存储侧。
	for i := range 2 {
		writeEventGOP(t, store, MinUTCUS+int64(i)*4000000, 0)
		requireEventOK(t, store.Finish("stop"))
	}
	targets := append([]closedClip(nil), store.history...)
	requireEventOK(t, options.Standby.Park(store))

	for _, target := range targets {
		probe := newTestDirectory(t, path)
		probe.volumeID = volume
		batch, err := openDeletionStore(noRecoveryScanDirectory{probe}, options)
		requireEventOK(t, err)
		if batch != store {
			t.Fatal("deletion batch did not borrow the stopped recorder's store")
		}
		if code := batch.deleteRecording(t.Context(), volume, target.logical); code != "" {
			t.Fatalf("deletion returned %q", code)
		}
		if _, err := os.Stat(filepath.Join(path, target.id+".idx")); !errors.Is(err, os.ErrNotExist) {
			t.Fatal("the selected recording index was not removed", err)
		}
		requireEventOK(t, options.Standby.Park(batch))
	}

	next := newTestDirectory(t, t.TempDir())
	next.volumeID = volume // 相同 FAT 序列不能掩盖挂载代际变化。
	recovered, err := openDeletionStore(next, options)
	requireEventOK(t, err)
	defer recovered.Close()
	if recovered == store || recovered.dir.Identity() != next.Identity() {
		t.Fatal("a new mount reused the previous mount's store")
	}

	// 旧卷锁已归还。此处重新打开验证释放行为，不依赖旧 Store 的内部标志。
	previous := openTestStore(t, path, options)
	requireEventOK(t, previous.Close())
}
