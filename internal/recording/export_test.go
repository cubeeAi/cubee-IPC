package recording

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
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
		Start: time.UnixMicro(MinUTCUS), End: time.UnixMicro(MinUTCUS + 1000000), MaxBytes: cubee.RecordingExportMaxBytes}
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
		End: time.UnixMicro(MinUTCUS + 2000000), MaxBytes: cubee.RecordingExportMaxBytes}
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

// TestExportPlansLargePhysicalFile 核对接近物理上限且包含末尾 GOP 余量时的准确输出长度。
// 夹具用稀疏文件测试索引与开流前预算，只读取真实初始化块，不生成数百 MiB 媒体。
func TestExportPlansLargePhysicalFile(t *testing.T) {
	path := t.TempDir()
	s := openTestStore(t, path, testOptions())
	defer s.Close()
	s.dir.(*testDirectory).volumeID = "01AB32CD"
	writeEventGOP(t, s, MinUTCUS, 0)
	id := s.index.ID
	requireEventOK(t, s.Finish("stop"))
	index, err := readIndex(s.dir, id)
	requireEventOK(t, err)

	// 正常的 512 个 GOP 加初始化块已超过标称 512 MiB，仍在物理索引允许的余量内。
	part := index.Fragments[0]
	index.Fragments = make([]Fragment, MaxParts)
	index.Reports, index.ReportedAt = nil, 0
	index.Bytes = uint64(index.InitBytes)
	for i := range index.Fragments {
		part.StartUS, part.EndUS = uint64(i)*1000000, uint64(i+1)*1000000
		part.Offset, part.Length = index.Bytes, MaxGOPBytes
		index.Fragments[i] = part
		index.Bytes += uint64(part.Length)
	}
	index.EndUTCUS = index.StartUTCUS + MaxParts*1000000
	requireEventOK(t, os.Truncate(filepath.Join(path, id+".mp4"), int64(index.Bytes)))
	body, err := json.Marshal(index)
	requireEventOK(t, err)
	requireEventOK(t, os.WriteFile(filepath.Join(path, id+".idx"), body, 0600))

	scope := ExportScope{ID: index.RecordingID, Volume: "01AB32CD",
		Start: time.UnixMicro(index.StartUTCUS), End: time.UnixMicro(index.EndUTCUS), MaxBytes: cubee.RecordingExportMaxBytes}
	reader, err := openExportFixture(t, s, path, scope)
	requireEventOK(t, err)
	if reader.Size() != index.Bytes || reader.Size() <= MaxFileBytes {
		t.Fatalf("wrong declared length for large physical file: got %d, want %d", reader.Size(), index.Bytes)
	}
	requireEventOK(t, reader.Close())

	// 清单已用的字节可以缩小此段额度。实际输出多一字节应在开流前明确拒绝。
	scope.MaxBytes = index.Bytes - 1
	if r, err := openExportFixture(t, s, path, scope); !errors.Is(err, ErrExportTooLarge) {
		if r != nil {
			_ = r.Close()
		}
		t.Fatal("file larger than the remaining budget was accepted", err)
	}
}
