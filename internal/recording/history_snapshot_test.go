package recording

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// snapshotTestDirectory 提供真实目录和文件时间，只模拟无法从开发机取得的 FAT 卷号。
type snapshotTestDirectory struct {
	*testDirectory
	indexReads int
}

// FileStamp 走真实临时文件的元数据，支持验证索引快照命中和替换后回退。
func (d *snapshotTestDirectory) FileStamp(name string) (storage.FileStamp, error) {
	info, err := os.Lstat(filepath.Join(d.path, name))
	if err != nil {
		return storage.FileStamp{}, err
	}
	return storage.FileStamp{Size: info.Size(), Modified: info.ModTime().UnixNano()}, nil
}

// Open 统计正式索引的真实读取次数。快速恢复仍可读取待发送事件及目录快照。
func (d *snapshotTestDirectory) Open(name string, create bool) (*os.File, error) {
	if !create && strings.HasSuffix(name, ".idx") {
		d.indexReads++
	}
	return d.testDirectory.Open(name, create)
}

// openSnapshotTestStore 重新获取真实 flock，模拟进程内存全部丢失后的打开。
func openSnapshotTestStore(t *testing.T, path string, options Options) (*Store, *snapshotTestDirectory) {
	t.Helper()
	dir := &snapshotTestDirectory{testDirectory: newTestDirectory(t, path)}
	dir.volumeID = "01AB32CD"
	s, err := openStore(dir, options)
	if err != nil {
		_ = dir.Close()
		t.Fatal(err)
	}
	return s, dir
}

// TestHistorySnapshotSurvivesRestart 验证停录后的新进程只读汇总目录，且回放复用同份快照。
func TestHistorySnapshotSurvivesRestart(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	s, _ := openSnapshotTestStore(t, path, options)
	writeEventGOP(t, s, MinUTCUS, 0)
	requireEventOK(t, s.Finish("stop"))
	old := s.history[0]
	requireEventOK(t, s.Close())

	s, dir := openSnapshotTestStore(t, path, options)
	if dir.indexReads != 0 || len(s.history) != 1 || s.history[0].logical != old.logical || s.used != old.bytes {
		t.Fatalf("unexpected warm recovery: reads=%d members=%d", dir.indexReads, len(s.history))
	}
	paths, err := scanPlaybackIndexes(t.Context(), dir)
	requireEventOK(t, err)
	if dir.indexReads != 0 || paths[old.logical].physical != old.id {
		t.Fatal("playback failed to use the verified snapshot")
	}
	requireEventOK(t, s.Close())
}

// TestHistorySnapshotRecoversChangesAndCorruption 验证中断期间新增的正式片由磁盘补全，
// 快照损坏时恢复原有检查，实际删除的录像不会凭旧快照重新出现。
func TestHistorySnapshotRecoversChangesAndCorruption(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	s, _ := openSnapshotTestStore(t, path, options)
	for i := range 2 {
		writeEventGOP(t, s, MinUTCUS+int64(i)*4000000, 0)
		requireEventOK(t, s.Finish("stop"))
	}
	old, keep := s.history[0], s.history[1]
	requireEventOK(t, s.Close())

	s, _ = openSnapshotTestStore(t, path, options)
	if code := s.deleteRecording(t.Context(), s.dir.VolumeID(), old.logical); code != "" {
		t.Fatal(code)
	}
	writeEventGOP(t, s, MinUTCUS+8000000, 0)
	requireEventOK(t, s.Finish("stop"))
	added := s.history[1]
	// 模拟异常退出，只归还 OS 句柄，跳过有序关闭时的汇总目录同步。
	requireEventOK(t, s.lock.Close())
	requireEventOK(t, s.dir.Close())

	s, dir := openSnapshotTestStore(t, path, options)
	if dir.indexReads != 1 || len(s.history) != 2 || s.history[0].id != keep.id || s.history[1].id != added.id {
		t.Fatalf("unexpected reconciliation: reads=%d history=%v", dir.indexReads, s.history)
	}
	requireEventOK(t, s.Close())
	requireEventOK(t, os.WriteFile(filepath.Join(path, historySnapshotName), []byte("torn"), 0600))
	s, dir = openSnapshotTestStore(t, path, options)
	defer s.Close()
	if dir.indexReads != 2 || len(s.history) != 2 {
		t.Fatalf("invalid snapshot did not fall back: reads=%d members=%d", dir.indexReads, len(s.history))
	}
}
