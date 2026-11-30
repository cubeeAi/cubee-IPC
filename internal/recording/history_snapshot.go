package recording

import (
	"bufio"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"hash"
	"io"
	"log/slog"
	"os"
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

const (
	historySnapshotName = ".cubee-history-v1"
	// 快照按物理段流式处理。达到一定变更量才在长时间录制中重新落盘。
	historyCheckpointChanges = 128
	historySnapshotMaxLine   = 1024
)

// historyStampSource 只在已检查的固定目录上读取元数据。当目录后端不支持时沿用常规恢复。
type historyStampSource interface {
	FileStamp(string) (storage.FileStamp, error)
}

// historySnapshotHeader 绑定实际 FAT 卷并限定本次读取的记录数。
type historySnapshotHeader struct {
	Version int    `json:"version"`
	Volume  string `json:"volume"`
	Count   int    `json:"count"`
}

// historySnapshotEvent 保存事件回放跨物理分片时需要的连续区间边界。
type historySnapshotEvent struct {
	Volume    string           `json:"volume,omitempty"`
	Codec     media.VideoCodec `json:"codec,omitempty"`
	End       int64            `json:"end"`
	HeadEnd   int64            `json:"headEnd"`
	TailStart int64            `json:"tailStart"`
}

// historySnapshotEntry 对应单个已完成且已验证的最终文件和索引。
type historySnapshotEntry struct {
	ID     string                `json:"id"`
	Key    string                `json:"key,omitempty"`
	Start  int64                 `json:"start"`
	Bytes  uint64                `json:"bytes"`
	Report bool                  `json:"report,omitempty"`
	Index  storage.FileStamp     `json:"index"`
	Media  storage.FileStamp     `json:"media"`
	Event  *historySnapshotEvent `json:"event,omitempty"`
}

// clip 先检查索引身份、范围和配额，再构造历史摘要。任何异常只使快照失效。
func (e historySnapshotEntry) clip() (closedClip, bool) {
	if !recordID.MatchString(e.ID) || (e.Key != "" && !businessID.MatchString(e.Key)) ||
		e.Start < MinUTCUS || e.Start >= MaxUTCUS ||
		e.Index.Size <= 0 || e.Index.Size > MaxIndexBytes || e.Media.Size <= 0 || e.Media.Size > MaxFileBytes ||
		e.Bytes < uint64(e.Media.Size) || e.Bytes-uint64(e.Media.Size) > MaxIndexBytes {
		return closedClip{}, false
	}
	clip := closedClip{id: e.ID, logical: e.Key, start: e.Start, bytes: e.Bytes, reports: e.Report,
		indexStamp: e.Index, mediaStamp: e.Media}
	if b := e.Event; b != nil {
		if e.Key == "" || b.End <= e.Start || b.End > MaxUTCUS ||
			b.HeadEnd <= e.Start || b.HeadEnd > b.End || b.TailStart < e.Start || b.TailStart >= b.End ||
			(b.Volume != "" && !storage.ValidVolumeID(b.Volume)) {
			return closedClip{}, false
		}
		clip.event = &eventPart{id: e.ID, volumeID: b.Volume, codec: b.Codec, start: e.Start,
			end: b.End, headEnd: b.HeadEnd, tailStart: b.TailStart}
	}
	return clip, true
}

// snapshotEntry 从已确认的摘要生成一条记录。只为新增成员读取一次元数据。
func (c *closedClip) snapshotEntry(dir historyStampSource) (historySnapshotEntry, error) {
	if c.indexStamp.Size == 0 {
		index, err := dir.FileStamp(c.id + ".idx")
		if err != nil {
			return historySnapshotEntry{}, err
		}
		mediaFile, err := dir.FileStamp(c.id + ".mp4")
		if err != nil {
			return historySnapshotEntry{}, err
		}
		c.indexStamp, c.mediaStamp = index, mediaFile
	}
	entry := historySnapshotEntry{ID: c.id, Key: c.logical, Start: c.start,
		Bytes: c.bytes, Report: c.reports, Index: c.indexStamp, Media: c.mediaStamp}
	if b := c.event; b != nil {
		entry.Event = &historySnapshotEvent{Volume: b.volumeID, Codec: b.codec, End: b.end,
			HeadEnd: b.headEnd, TailStart: b.tailStart}
	}
	return entry, nil
}

// stillPublished 核对两个最终文件的大小和修改时间。未完成事务、文件替换或缺项走原有磁盘恢复。
func (c closedClip) stillPublished(dir historyStampSource) bool {
	index, err := dir.FileStamp(c.id + ".idx")
	if err != nil || c.indexStamp != index {
		return false
	}
	mediaFile, err := dir.FileStamp(c.id + ".mp4")
	return err == nil && c.mediaStamp == mediaFile
}

// readHistoryLine 把本行数据纳入快照校验。Scanner 对单条记录保留固定内存上限。
func readHistoryLine(scan *bufio.Scanner, digest hash.Hash, dst any) bool {
	if !scan.Scan() || json.Unmarshal(scan.Bytes(), dst) != nil {
		return false
	}
	_, _ = digest.Write(scan.Bytes())
	_, _ = digest.Write([]byte{10})
	return true
}

// loadHistorySnapshot 只发布完整快照。文件缺失、卷不符、数据损坏和不支持的版本均可回退。
func loadHistorySnapshot(ctx context.Context, dir directory, maxEntries int) map[string]closedClip {
	if !storage.ValidVolumeID(dir.VolumeID()) {
		return nil
	}
	file, err := dir.Open(historySnapshotName, false)
	if err != nil {
		return nil
	}
	defer file.Close()
	scan := bufio.NewScanner(file)
	scan.Buffer(make([]byte, historySnapshotMaxLine), historySnapshotMaxLine)
	digest := sha256.New()
	var header historySnapshotHeader
	if !readHistoryLine(scan, digest, &header) || header.Version != 1 ||
		!strings.EqualFold(header.Volume, dir.VolumeID()) || header.Count < 0 || header.Count > maxEntries {
		return nil
	}
	clips := make(map[string]closedClip, header.Count)
	for range header.Count {
		var entry historySnapshotEntry
		if (ctx != nil && ctx.Err() != nil) || !readHistoryLine(scan, digest, &entry) {
			return nil
		}
		clip, ok := entry.clip()
		if _, repeated := clips[clip.id]; !ok || repeated {
			return nil
		}
		clips[clip.id] = clip
	}
	if !scan.Scan() || scan.Text() != hex.EncodeToString(digest.Sum(nil)) || scan.Scan() || scan.Err() != nil {
		return nil
	}
	return clips
}

// saveHistorySnapshot 写入有界临时文件并同步，然后原子替换已经完成的目录快照。
// 快照只派生自现有提交事实。保存失败时原录像、索引和恢复凭据仍有效。
func (s *Store) saveHistorySnapshot(ctx context.Context) error {
	dir, ok := s.dir.(historyStampSource)
	if !ok || !storage.ValidVolumeID(s.dir.VolumeID()) || len(s.history) > s.options.MaxSegments+16 {
		return nil
	}
	tmp := historySnapshotName + ".tmp"
	if err := s.dir.Remove(tmp); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	file, err := s.dir.Open(tmp, true)
	if err != nil {
		return err
	}
	writeErr := s.writeHistorySnapshot(ctx, dir, file)
	if writeErr == nil {
		writeErr = file.Sync()
	}
	if err = errors.Join(writeErr, file.Close()); err != nil {
		return err
	}
	if err = s.dir.Rename(tmp, historySnapshotName, true); err != nil {
		return err
	}
	return s.dir.Sync()
}

// writeHistorySnapshot 逐条写入并校验内容，避免积攒整张卡的 JSON 字节。
func (s *Store) writeHistorySnapshot(ctx context.Context, dir historyStampSource, file *os.File) error {
	out := bufio.NewWriter(file)
	digest := sha256.New()
	enc := json.NewEncoder(io.MultiWriter(out, digest))
	header := historySnapshotHeader{Version: 1, Volume: s.dir.VolumeID(), Count: len(s.history)}
	if err := enc.Encode(header); err != nil {
		return err
	}
	for i := range s.history {
		if ctx != nil && ctx.Err() != nil {
			return ctx.Err()
		}
		entry, err := s.history[i].snapshotEntry(dir)
		if err != nil {
			return err
		}
		if err = enc.Encode(entry); err != nil {
			return err
		}
	}
	if _, err := fmt.Fprintln(out, hex.EncodeToString(digest.Sum(nil))); err != nil {
		return err
	}
	return out.Flush()
}

// checkpointHistory 在稳定边界保存变更，失败时保留上一版并按实际文件重新核对。
func (s *Store) checkpointHistory(ctx context.Context) {
	if s.failed || s.historyChanges == 0 {
		return
	}
	if err := s.saveHistorySnapshot(ctx); err != nil {
		if ctx == nil || ctx.Err() == nil {
			slog.Warn("recording history snapshot unavailable", "error", err)
		}
		return
	}
	s.historyChanges = 0
}

// logHistoryRecovery 记录实际复用了多少物理段，便于从板卡日志验证重启性能。
func logHistoryRecovery(start time.Time, reused, total int) {
	slog.Info("recording history restored", "reused", reused, "total", total, "elapsed_ms", time.Since(start).Milliseconds())
}
