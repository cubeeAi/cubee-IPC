// 回放映射只缓存身份，不能把目录或媒体描述符跨暂停保留。
// 本文件验证快速定位路径仍会发现实际删除，不靠缓存冒充资源存在。
package recording

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// noPlaybackEnumeration 只在测试中禁止再次扫描目录。
// 它仍把文件打开交给真实临时目录，不能伪造索引或样本。
// 产品代码不能通过配置选择该替身。
// 第二次打开如果退回全目录查找，测试会明确失败。
type noPlaybackEnumeration struct{ directory }

// Names 模拟不允许重复枚举，真实可用性核验仍由 Open 完成。
// 失败不是合法空目录，防止扫描路径无声绕开该断言。
func (d noPlaybackEnumeration) Names(func(string) error) error {
	return errors.New("unexpected repeated recording directory scan")
}

// TestPlaybackSourceReusesIdentityWithoutKeepingMedia 验证同片拖动不重复扫描。
// 首次打开来自真实 Engine 生成的完整录像与业务身份。
// 暂停用 Close 释放实际目录，缓存只留下两条身份字符串。
// 第二次允许读取正式 idx，但禁止重新枚举整卡。
// 目标时间仍由读取器重新校验，并定位到当前合法 IDR。
// 随后删除 idx，第三次打开必须报告不存在。
// 缓存命中不能跳过存在性、摘要、范围或初始化验证。
// 没有挂载、格式化或用户媒体参与测试。
func TestPlaybackSourceReusesIdentityWithoutKeepingMedia(t *testing.T) {
	path, index, start := playbackFixture(t)
	ctx := context.Background()
	source := &PlaybackSource{open: func() (directory, error) { return newTestDirectory(t, path), nil }}
	first, err := source.Open(ctx, index.RecordingID, start, time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	if err = first.Close(); err != nil {
		t.Fatal(err)
	}
	// 禁止扫描但保留真实读取，明确区分寻址缓存与媒体保留。
	// 若只是复用已打开 Reader，这里的再次 Close 与删除断言会暴露问题。
	source.open = func() (directory, error) { return noPlaybackEnumeration{newTestDirectory(t, path)}, nil }
	second, err := source.Open(ctx, index.RecordingID, start.Add(1500*time.Millisecond), time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	if !second.Info().Position.Equal(start.Add(time.Second)) {
		t.Fatal("cached identity changed seek semantics")
	}
	if err = second.Close(); err != nil {
		t.Fatal(err)
	}
	// 缓存不能授权跳过循环删除事实，即使物理媒体还未删也不能再开。
	// idx 不存在与普通读取错误分别报告，不将其当作可播空文件。
	if err = os.Remove(filepath.Join(path, index.ID+".idx")); err != nil {
		t.Fatal(err)
	}
	if _, err = source.Open(ctx, index.RecordingID, start, time.Time{}); PlaybackCode(err) != "RECORDING_NOT_FOUND" {
		t.Fatalf("cached identity revived deleted recording: %v", err)
	}
}

// TestPlaybackArchiveHitWhileWriterRestarts 验证当前写者释放索引管理权后，
// 已索引的旧录像仍可直接读到 IDR，无需等当前目录重新扫描。
func TestPlaybackArchiveHitWhileWriterRestarts(t *testing.T) {
	path, index, start := playbackFixture(t)
	archive := &PlaybackSource{
		open:        func() (directory, error) { return newTestDirectory(t, path), nil },
		catalog:     new(Catalog),
		archiveScan: make(chan struct{}, 1),
	}
	if err := archive.Warm(t.Context()); err != nil {
		t.Fatal(err)
	}
	activePath := t.TempDir()
	current := &PlaybackSource{
		open:    func() (directory, error) { return noPlaybackEnumeration{newTestDirectory(t, activePath)}, nil },
		catalog: new(Catalog),
	}
	dir := newTestDirectory(t, activePath)
	generation := dir.Identity()
	if err := dir.Close(); err != nil {
		t.Fatal(err)
	}
	current.catalog.replacePlayback(generation, make(playbackPaths))
	current.catalog.releaseWriter(generation)

	// 重启期间当前目录冷扫描会使此用例失败，旧目录命中必须在冷扫描之前完成。
	reader, err := current.OpenWithArchive(t.Context(), index.RecordingID, start, time.Time{}, archive)
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	first, err := reader.Next(t.Context())
	if err != nil || first.Frame.Flags&media.FlagKeyframe == 0 {
		t.Fatalf("archive recovery frame: %v", err)
	}
}

// TestIndexedArchiveSkipsActiveDirectory 验证当前录像正常写入时，旧 ID 不需要打开当前目录，
// 同时已有旧索引可直接读取，不等待仅用于冷扫描的名额。
func TestIndexedArchiveSkipsActiveDirectory(t *testing.T) {
	path, index, start := playbackFixture(t)
	archive := &PlaybackSource{
		open:        func() (directory, error) { return newTestDirectory(t, path), nil },
		catalog:     new(Catalog),
		archiveScan: make(chan struct{}, 1),
	}
	if err := archive.Warm(t.Context()); err != nil {
		t.Fatal(err)
	}
	archive.archiveScan <- struct{}{} // 模拟其他读取正在占用冷扫描入口。
	defer func() { <-archive.archiveScan }()
	current := &PlaybackSource{
		open: func() (directory, error) {
			t.Fatal("indexed archive lookup opened the active directory")
			return nil, os.ErrNotExist
		},
		catalog: new(Catalog),
	}
	current.catalog.replacePlayback(t.TempDir(), make(playbackPaths))

	ctx, cancel := context.WithTimeout(t.Context(), time.Second)
	defer cancel()
	reader, err := current.OpenWithArchive(ctx, index.RecordingID, start.Add(time.Second), time.Time{}, archive)
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	first, err := reader.Next(ctx)
	if err != nil || first.Frame.Flags&media.FlagKeyframe == 0 || !first.At.Equal(start.Add(time.Second)) {
		t.Fatalf("archive seek frame: at=%s err=%v", first.At, err)
	}
}

// TestOpenWithArchiveKeepsCurrentMatch 验证当前目录已登记的 ID 仍按自己的索引回放。
func TestOpenWithArchiveKeepsCurrentMatch(t *testing.T) {
	path, index, start := playbackFixture(t)
	current := &PlaybackSource{
		open:    func() (directory, error) { return newTestDirectory(t, path), nil },
		catalog: new(Catalog),
	}
	if err := current.Warm(t.Context()); err != nil {
		t.Fatal(err)
	}
	// 即使两份内存索引都有相同 ID，当前目录仍应优先，不能打开旧目录。
	archive := &PlaybackSource{
		open: func() (directory, error) {
			t.Fatal("current recording unnecessarily opened the archive")
			return nil, os.ErrNotExist
		},
		catalog: current.catalog,
	}
	reader, err := current.OpenWithArchive(t.Context(), index.RecordingID, start, time.Time{}, archive)
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	if reader.Info().RecordingID != index.RecordingID {
		t.Fatal("unexpected recording identity")
	}
}

// TestArchiveKeepsIndexAfterDirectoryReopen 验证重新打开旧路径时仍用同一挂载索引，
// 声明新的挂载身份后则必须重新查验目录。
func TestArchiveKeepsIndexAfterDirectoryReopen(t *testing.T) {
	path, index, start := playbackFixture(t)
	location := "21:45825:/mnt/test-card/cubee/recordings"
	archive := &PlaybackSource{
		open: func() (directory, error) {
			return archiveDirectory{directory: newTestDirectory(t, path), location: location}, nil
		},
		catalog:     new(Catalog),
		archiveScan: make(chan struct{}, 1),
	}
	if err := archive.Warm(t.Context()); err != nil {
		t.Fatal(err)
	}

	// 缓存命中时应照常打开并校验文件，但目录枚举在这个替身上会失败。
	archive.open = func() (directory, error) {
		dir := noPlaybackEnumeration{newTestDirectory(t, path)}
		return archiveDirectory{directory: dir, location: location}, nil
	}
	reader, err := archive.Open(t.Context(), index.RecordingID, start.Add(time.Second), time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	if err = reader.Close(); err != nil {
		t.Fatal(err)
	}
	location = "22:45825:/mnt/test-card/cubee/recordings"
	reader, err = archive.Open(t.Context(), index.RecordingID, start, time.Time{})
	if err == nil {
		reader.Close()
		t.Fatal("archive on remounted card was served from previous snapshot")
	}
}
