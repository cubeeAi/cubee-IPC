// 长事件可以超过 TF 的视频配额。淘汰视频时暂留索引中的检测事实，
// 统一上报成功冻结后释放这部分元数据。待上报事实仍有独立的硬上限。
package recording

import (
	"errors"
	"os"
	"sort"
	"strings"
)

const eventFactsSuffix = ".event-facts"
const maxEventFactsBytes = 64 << 20
const maxEventFactsFiles = 16384

// archivedIndex 只能读取由正式 idx 原子改名而来的完整事件段索引。
// 校验物理名、模式和完成状态后，调用方才可使用其身份或回收关联媒体。
func archivedIndex(dir directory, id string) (Index, uint64, error) {
	f, err := dir.Open(id+eventFactsSuffix, false)
	if err != nil {
		return Index{}, 0, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return Index{}, 0, err
	}
	idx, err := decodeIndex(f, id)
	if err != nil {
		return Index{}, 0, err
	}
	if idx.Mode != "events" || !idx.Complete || len(idx.Fragments) == 0 {
		return Index{}, 0, errors.New("invalid retired event member")
	}
	return idx, uint64(info.Size()), nil
}

// noteRetired 只保留路径和时间摘要。索引内的分片表和检测列表随读取结束释放。
func (s *Store) noteRetired(part eventPart, size uint64) error {
	if len(s.retired) >= maxEventFactsFiles || s.retiredBytes+size > maxEventFactsBytes {
		return errors.New("event detection history exceeds metadata budget")
	}
	part.retired = true
	s.retired = append(s.retired, part)
	s.retiredBytes += size
	return nil
}

// retireEventPart 以原子改名同时撤销可播状态并保留检测事实。随后即使断电，
// 恢复流程也能从同一个文件继续删除视频，不能重新发布已淘汰的范围。
func (s *Store) retireEventPart(clip closedClip) (uint64, error) {
	f, err := s.dir.Open(clip.id+".idx", false)
	if err != nil {
		return 0, err
	}
	info, err := f.Stat()
	if err = errors.Join(err, f.Close()); err != nil {
		return 0, err
	}
	size := uint64(info.Size())
	if err = s.noteRetired(*clip.event, size); err != nil {
		return 0, err
	}
	if err = s.dir.Rename(clip.id+".idx", clip.id+eventFactsSuffix, false); err != nil {
		return 0, err
	}
	return size, nil
}

// recoverRetired 在恢复物理录像之前处理已开始的回收。只删除与活动身份或
// 上一次已冻结身份匹配的受管文件；未知身份会留下原始证据并报错。
func (s *Store) recoverRetired() error {
	var ids []string
	if err := s.dir.Names(func(name string) error {
		if err := s.recoveryCanceled(); err != nil {
			return err
		}
		id, ok := strings.CutSuffix(name, eventFactsSuffix)
		if ok && recordID.MatchString(id) {
			ids = append(ids, id)
			if len(ids) > maxEventFactsFiles {
				return errors.New("event detection history exceeds file budget")
			}
		}
		return nil
	}); err != nil || len(ids) == 0 {
		return err
	}
	last, err := readEventMarker(s.dir, lastEventFile)
	if err != nil {
		return err
	}
	sort.Strings(ids)
	for _, id := range ids {
		if err := s.recoveryCanceled(); err != nil {
			return err
		}
		idx, size, err := archivedIndex(s.dir, id)
		if err != nil {
			return err
		}
		switch idx.RecordingID {
		case s.eventID:
			if err = s.noteRetired(*describeEventPart(idx), size); err != nil {
				return err
			}
			s.used += size
			if err = s.removeRetiredMedia(id); err != nil {
				return err
			}
		case last:
			// 此前的目录同步已冻结报告。清理可重入，发送进度仍归发件箱所有。
			if err = s.forgetRetiredFile(id); err != nil {
				return err
			}
		default:
			return errors.New("unrecognized retired event identity")
		}
	}
	return s.dir.Sync()
}

// removeRetiredMedia 释放已退休段的媒体，保留发件箱与断电重放进度。
func (s *Store) removeRetiredMedia(id string) error {
	for _, suffix := range []string{".mp4", ".jpg"} {
		if err := s.dir.Remove(id + suffix); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	s.catalog.covers.touch(s.dir.Identity(), id)
	return s.dir.Sync()
}

// forgetRetiredFile 只有冻结事务完成后可调用。待发包若已全部确认，进度也可释放。
func (s *Store) forgetRetiredFile(id string) error {
	// 先处理进度再撤销事实文件名，保证断电后还能用同一名字继续清理。
	f, err := s.dir.Open(id+".event", false)
	if err == nil {
		err = f.Close()
	} else if errors.Is(err, os.ErrNotExist) {
		err = s.dir.Remove(id + ".sent")
		if errors.Is(err, os.ErrNotExist) {
			err = nil
		}
	}
	if err != nil {
		return err
	}
	return s.dir.Remove(id + eventFactsSuffix)
}

// forgetRetired 在最后一个事件标记已持久更新后才释放事实索引。
// 中断的清理将在下次开卡时按 last-event 继续；冻结的消息字节不再重建。
func (s *Store) forgetRetired() error {
	if len(s.retired) == 0 {
		return nil
	}
	for _, part := range s.retired {
		if err := s.forgetRetiredFile(part.id); err != nil {
			return err
		}
	}
	if err := s.dir.Sync(); err != nil {
		return err
	}
	s.used -= s.retiredBytes
	s.retired, s.retiredBytes = nil, 0
	return nil
}
