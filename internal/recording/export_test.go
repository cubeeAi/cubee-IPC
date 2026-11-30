package recording

import (
	"bytes"
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
)

// openExportFixture 为同一真实目录打开独立的读取句柄。
// 只有卷号来自主机测试替身，完整索引、MP4 字节和删除事务使用真实临时文件。
func openExportFixture(t *testing.T, s *Store, path string, scope ExportScope) (*ExportReader, error) {
	t.Helper()
	dir := &snapshotTestDirectory{testDirectory: newTestDirectory(t, path)}
	dir.volumeID = "01AB32CD"
	r, err := s.catalog.openExport(t.Context(), dir, scope)
	if err != nil {
		_ = dir.Close()
	}
	return r, err
}

// TestExportCompletedFileVerifiesVolumeAndSize 验证可用范围内完整 MP4 原样发送，
// 未完成、换卷、超量和已经删除的来源不会作为同一文件继续读取。
func TestExportCompletedFileVerifiesVolumeAndSize(t *testing.T) {
	path := t.TempDir()
	s := openTestStore(t, path, testOptions())
	defer s.Close()
	s.dir.(*testDirectory).volumeID = "01AB32CD"
	writeEventGOP(t, s, MinUTCUS, 0)
	index := s.index
	scope := ExportScope{ID: index.RecordingID, Volume: "01AB32CD",
		Start: time.UnixMicro(MinUTCUS), End: time.UnixMicro(MinUTCUS + 1000000), MaxBytes: MaxExportBytes}
	if r, err := openExportFixture(t, s, path, scope); r != nil || !errors.Is(err, ErrExportSource) {
		t.Fatal("open recording was exported", err)
	}
	requireEventOK(t, s.Finish("stop"))
	r, err := openExportFixture(t, s, path, scope)
	requireEventOK(t, err)
	data, err := io.ReadAll(r)
	requireEventOK(t, err)
	expected, err := os.ReadFile(filepath.Join(path, index.ID+".mp4"))
	requireEventOK(t, err)
	if uint64(len(data)) != r.Size() || !bytes.Equal(expected, data) {
		t.Fatalf("wrong file size or bytes: got %d, declared %d", len(data), r.Size())
	}
	requireEventOK(t, r.Close())
	small := scope
	small.MaxBytes = uint64(len(data) - 1)
	if _, err := openExportFixture(t, s, path, small); !errors.Is(err, ErrExportTooLarge) {
		t.Fatal("byte limit ignored", err)
	}
	wrong := scope
	wrong.Volume = "12345678"
	if _, err := openExportFixture(t, s, path, wrong); !errors.Is(err, ErrExportSource) {
		t.Fatal("wrong mounted volume accepted", err)
	}
	r, err = openExportFixture(t, s, path, scope)
	requireEventOK(t, err)
	defer r.Close()
	if code := s.deleteRecording(t.Context(), scope.Volume, scope.ID); code != "" {
		t.Fatal(code)
	}
	if err := r.Check(); !errors.Is(err, ErrExportSource) {
		t.Fatal("still accepted deleted source", err)
	}
}

// TestExportSpansPhysicalEventFiles 验证同一事件的物理轮转生成单一标准时间轴。
// 比较实际封装后的 moof 序号、视频时基及精确字节数。
func TestExportSpansPhysicalEventFiles(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	defer s.Close()
	s.dir.(*testDirectory).volumeID = "01AB32CD"
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	writeEventGOP(t, s, MinUTCUS, 0)
	initSize := int(s.index.InitBytes)
	writeEventGOP(t, s, MinUTCUS, 1000000)
	requireEventOK(t, s.EndEvent("stop"))
	if len(s.history) != 2 {
		t.Fatal("fixture did not rotate")
	}
	scope := ExportScope{ID: id, Volume: "01AB32CD", Start: time.UnixMicro(MinUTCUS),
		End: time.UnixMicro(MinUTCUS + 2000000), MaxBytes: MaxExportBytes}
	r, err := openExportFixture(t, s, path, scope)
	requireEventOK(t, err)
	defer r.Close()
	data, err := io.ReadAll(r)
	requireEventOK(t, err)
	var parts fmp4.Parts
	requireEventOK(t, parts.Unmarshal(data[initSize:]))
	if uint64(len(data)) != r.Size() || len(parts) != 2 || parts[0].SequenceNumber != 1 || parts[1].SequenceNumber != 2 ||
		parts[0].Tracks[0].BaseTime != 0 || parts[1].Tracks[0].BaseTime != 1000000 {
		t.Fatal("event export has incorrect length or rebased timeline")
	}
}
