package recording

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"io"
	"strings"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// maxExportFragments 约束逻辑录像持有的索引摘要数量，板端仍逐 GOP 读取媒体。
// 跨物理文件的录像也使用这一限额，避免大文件字节预算被用来扩大元数据内存。
const maxExportFragments = 16384

var (
	// ErrExportSource 表示当前卷或目标提交事实已不符合冻结授权。
	ErrExportSource = errors.New("recording export source unavailable")
	// ErrExportTooLarge 表示准确文件长度超出本次字节预算。
	ErrExportTooLarge = errors.New("recording export exceeds byte limit")
	// ErrExportFormat 表示录像不能组成一个同轨道布局的合法 MP4。
	ErrExportFormat = errors.New("recording export format unsupported")
)

// ExportScope 来自当前可信 Core 命令。时间窗口按平台 UTC 毫秒精度选取完整 IDR 分片。
type ExportScope struct {
	ID, Volume string
	Start, End time.Time
	Revision   uint64
	MaxBytes   uint64
}

// exportMember 只冻结会在发送前再次验证的文件身份。同名替换不能继续使用旧索引。
type exportMember struct {
	id         string
	indexStamp storage.FileStamp
	mediaStamp storage.FileStamp
	delta      int64
}

// exportFragment 的字节范围和摘要直接取自正式索引，计划不会缓存完整媒体。
type exportFragment struct {
	member int
	part   Fragment
}

// ExportReader 以固定目录及单个 GOP 缓冲生成一份 fMP4 文件。
// 调用者串行读取并拥有 Close，收到取消后不再读下一个分片。
type ExportReader struct {
	ctx       context.Context
	dir       directory
	stamps    historyStampSource
	members   []exportMember
	fragments []exportFragment
	chunk     []byte
	next      int
	size      uint64
	rebase    bool
}

// OpenExport 在发送前核对挂载、逻辑身份和文件长度。真实媒体按块读取。
func (c *Catalog) OpenExport(ctx context.Context, options storage.Options, scope ExportScope) (*ExportReader, error) {
	if !businessID.MatchString(scope.ID) || !scope.End.After(scope.Start) ||
		scope.Start.UnixMicro() < MinUTCUS || scope.End.UnixMicro() >= MaxUTCUS ||
		scope.MaxBytes == 0 || scope.MaxBytes > cubee.RecordingExportMaxBytes ||
		(scope.Volume != "" && !storage.ValidVolumeID(scope.Volume)) {
		return nil, ErrExportSource
	}
	// 当前固件发布的 recordingIndexed 建立初始版本 0。没有已发布事实的版本不能用缓存代数替代。
	if scope.Revision != 0 {
		return nil, ErrExportSource
	}
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return nil, ErrExportSource
	}
	reader, err := c.openExport(ctx, dir, scope)
	if err != nil {
		_ = dir.Close()
	}
	return reader, err
}

// openExport 先准备一份精确长度计划，再把目录归还给唯一读取者。
// 已完成的全时录像只有一个物理文件，逻辑事件可能包含多个同编码配置的文件。
func (c *Catalog) openExport(ctx context.Context, dir directory, scope ExportScope) (*ExportReader, error) {
	stamps, ok := dir.(historyStampSource)
	volume := dir.VolumeID()
	if !ok || !storage.ValidVolumeID(volume) || (scope.Volume != "" && !strings.EqualFold(volume, scope.Volume)) {
		return nil, ErrExportSource
	}
	active, err := readEventMarker(dir, activeEventFile)
	if err != nil || active == scope.ID {
		return nil, ErrExportSource
	}
	path, err := c.exportPath(ctx, dir, scope.ID)
	if err != nil {
		return nil, err
	}
	ids := []string{path.physical}
	if len(path.parts) != 0 {
		ids = make([]string, 0, len(path.parts))
		for _, part := range path.parts {
			ids = append(ids, part.id)
		}
	}
	r := &ExportReader{ctx: ctx, dir: dir, stamps: stamps}
	var origin int64
	firstStart, lastEnd, discarded := int64(0), int64(0), false
	for _, id := range ids {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		indexStamp, err := stamps.FileStamp(id + ".idx")
		if err != nil {
			return nil, ErrExportSource
		}
		idx, err := readIndex(dir, id)
		if err != nil || !idx.Complete || idx.RecordingID != scope.ID ||
			(idx.VolumeID != "" && !strings.EqualFold(idx.VolumeID, volume)) ||
			len(path.parts) != 0 && idx.Mode != "events" {
			return nil, ErrExportSource
		}
		mediaStamp, err := stamps.FileStamp(id + ".mp4")
		if err != nil || mediaStamp.Size != int64(idx.Bytes) {
			return nil, ErrExportSource
		}
		member := len(r.members)
		for _, fragment := range idx.Fragments {
			start, end := idx.StartUTCUS+int64(fragment.StartUS), idx.StartUTCUS+int64(fragment.EndUS)
			// 不发送越界的 GOP。选定的归档窗口取平台公开的毫秒边界，容忍同一毫秒内的取整。
			if start/1000 < scope.Start.UnixMilli() || end/1000 > scope.End.UnixMilli() {
				discarded = true
				continue
			}
			if len(r.fragments) == maxExportFragments || uint64(fragment.Length) > scope.MaxBytes-r.size {
				return nil, ErrExportTooLarge
			}
			if len(r.fragments) == 0 {
				origin, firstStart = start, start
			}
			if lastEnd-start >= 1000 {
				return nil, ErrExportFormat
			}
			lastEnd = max(lastEnd, end)
			r.fragments = append(r.fragments, exportFragment{member, fragment})
			r.size += uint64(fragment.Length)
		}
		if len(r.fragments) == 0 || r.fragments[len(r.fragments)-1].member != member {
			continue
		}
		if idx.Mode != "events" && (scope.Start.UnixMilli() < idx.StartUTCUS/1000 || scope.End.UnixMilli() > idx.EndUTCUS/1000) {
			return nil, ErrExportSource
		}
		init, err := exportInitialization(dir, idx)
		if err != nil {
			return nil, err
		}
		if member == 0 {
			if uint64(len(init)) > scope.MaxBytes-r.size {
				return nil, ErrExportTooLarge
			}
			r.chunk, r.size = init, r.size+uint64(len(init))
		} else if !bytes.Equal(r.chunk, init) {
			return nil, ErrExportFormat
		}
		r.members = append(r.members, exportMember{id, indexStamp, mediaStamp, idx.StartUTCUS - origin})
	}
	if len(r.fragments) == 0 || firstStart >= lastEnd || r.Check() != nil {
		return nil, ErrExportSource
	}
	r.rebase = len(r.members) != 1 || discarded || r.members[0].delta != 0
	return r, nil
}

// exportPath 先借用有界的录像目录。冷挂载从正式索引查找完整逻辑成员。
func (c *Catalog) exportPath(ctx context.Context, dir directory, id string) (playbackPath, error) {
	gen := dir.Identity()
	c.mu.Lock()
	path, found := c.paths.lookup(id)
	current := c.generation == gen
	complete := current && c.writer == gen
	c.mu.Unlock()
	if !current || !found && !complete {
		paths, err := scanPlaybackPaths(ctx, dir)
		if err != nil {
			return playbackPath{}, ErrExportSource
		}
		path, found = paths.lookup(id)
	}
	if !found || path.conflict || path.physical == "" && len(path.parts) == 0 {
		return playbackPath{}, ErrExportSource
	}
	return path, nil
}

// exportInitialization 仅使用完整归档的正式媒体，保留原编码和音轨配置。
func exportInitialization(dir directory, index Index) ([]byte, error) {
	file, err := dir.Open(index.ID+".mp4", false)
	if err != nil {
		return nil, ErrExportSource
	}
	defer file.Close()
	data := make([]byte, int(index.InitBytes))
	if _, err = io.ReadFull(file, data); err != nil || !exportDigest(data, index.InitSHA256) {
		return nil, ErrExportSource
	}
	return data, nil
}

// exportDigest 核对与原提交索引冻结的同一份持久字节。
func exportDigest(data []byte, expected string) bool {
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:]) == expected
}

// Size 给出可在开始发送前声明的精确文件字节数。
func (r *ExportReader) Size() uint64 { return r.size }

// Close 归还固定目录，格式化或退出可随后安全收口。
func (r *ExportReader) Close() error { return r.dir.Close() }

// Check 确认全部计划成员仍在原挂载上，完成文件流前还会复核一次。
func (r *ExportReader) Check() error {
	if err := r.ctx.Err(); err != nil {
		return err
	}
	if _, _, err := r.dir.Capacity(); err != nil {
		return ErrExportSource
	}
	for _, m := range r.members {
		if !r.memberPublished(m) {
			return ErrExportSource
		}
	}
	return nil
}

// memberPublished 将已冻结的目录项与当前正式索引及最终文件匹配。
func (r *ExportReader) memberPublished(m exportMember) bool {
	idx, err := r.stamps.FileStamp(m.id + ".idx")
	if err != nil || idx != m.indexStamp {
		return false
	}
	file, err := r.stamps.FileStamp(m.id + ".mp4")
	return err == nil && file == m.mediaStamp
}

// Read 返回初始化或单个已复核 GOP 的一部分，消费完才惰性打开下一段。
func (r *ExportReader) Read(p []byte) (int, error) {
	if err := r.ctx.Err(); err != nil {
		return 0, err
	}
	if len(p) == 0 {
		return 0, nil
	}
	if len(r.chunk) == 0 {
		if r.next == len(r.fragments) {
			return 0, io.EOF
		}
		data, err := r.loadFragment(r.fragments[r.next])
		if err != nil {
			return 0, err
		}
		r.next++
		r.chunk = data
	}
	n := copy(p, r.chunk)
	r.chunk = r.chunk[n:]
	return n, nil
}

// loadFragment 读取一个已校验分片；跨文件时重封装时间和序号，容器长度须等于发送计划。
func (r *ExportReader) loadFragment(f exportFragment) ([]byte, error) {
	m := r.members[f.member]
	if !r.memberPublished(m) {
		return nil, ErrExportSource
	}
	file, err := r.dir.Open(m.id+".mp4", false)
	if err != nil {
		return nil, ErrExportSource
	}
	data := make([]byte, int(f.part.Length))
	_, err = file.ReadAt(data, int64(f.part.Offset))
	closeErr := file.Close()
	if err != nil || closeErr != nil || !exportDigest(data, f.part.SHA256) || !r.memberPublished(m) {
		return nil, ErrExportSource
	}
	if !r.rebase {
		return data, nil
	}
	var parts fmp4.Parts
	if err = parts.Unmarshal(data); err != nil || len(parts) != 1 || len(parts[0].Tracks) == 0 {
		return nil, ErrExportFormat
	}
	part := parts[0]
	part.SequenceNumber = uint32(r.next + 1)
	for _, track := range part.Tracks {
		delta := m.delta // 录像视频固定微秒时基，AAC 为 16 kHz。
		switch track.ID {
		case 1:
		case 2:
			delta = delta * 16000 / 1000000
		default:
			return nil, ErrExportFormat
		}
		adjusted := int64(track.BaseTime) + delta
		if adjusted < 0 {
			return nil, ErrExportFormat
		}
		track.BaseTime = uint64(adjusted)
	}
	w := &boundedBuffer{data: make([]byte, 0, len(data)), limit: len(data)}
	if err = part.Marshal(w); err != nil || len(w.data) != len(data) {
		return nil, ErrExportFormat
	}
	return w.data, nil
}
