// 目录状态只保存从持久文件推导的有界元数据。进程退出后由下一位写者重新建立。
package recording

import (
	"context"
	"errors"
	"os"
	"slices"
	"sort"
	"strings"
	"sync"
)

// Catalog 由一台设备的协调器持有。上报计数和回放查找分别同步，不让读帧等待写卡。
type Catalog struct {
	reports reportQuota // 报告确认可与录像并发，因此发送者使用同一个配额对象。
	// covers 只保存待检查的文件名，完整索引和图片不跨轮持有。
	covers coverQueue
	// mu 只保护身份和成员边界表，不跨目录枚举、解析或读帧持锁。
	mu         sync.Mutex
	generation string        // 来自固定目录的挂载、设备号和 inode 组合。
	paths      playbackPaths // 仅含身份与事件段边界，不持有打开的媒体。
	// revision 用于丢弃与轮转或换卡竞争的读取快照。
	revision uint64
	// writer 是完整恢复且持有唯一写锁的目录代际。只有写者持锁时，缺项才可直接判为不存在。
	writer string
}

// reportQuota 以挂载代际区分卡；持锁执行初始统计和可见目录项变更。
type reportQuota struct {
	mu         sync.Mutex // 锁的范围包含正式事件发布或删除的可见性变化。
	generation string     // 空值表示计数失效，下一次写入必须从卡重建。
	count      int        // 条数独立于字节，上千个小报告也会消耗目录项。
	bytes      int64      // 按实际文件长度计，不受 JSON 重序列化差异影响。
}

const (
	// maxReportCount 是独立上报文件的条数上限，循环删除媒体不会降低它。
	maxReportCount = 16384
	// maxReportBytes 只计已发布 .event 的逻辑字节，不把临时文件当成已接单事实。
	maxReportBytes = 64 << 20
)

// restore 在取得唯一写者锁后统计真实目录。取消或文件错误不发布半份账目。
func (q *reportQuota) restore(ctx context.Context, dir directory) error {
	q.mu.Lock() // 恢复期间的 ACK 清理与整次盘点互斥。
	defer q.mu.Unlock()
	return q.measure(ctx, dir)
}

// measure 根据实际文件大小重建账目。调用者持锁，避免与本进程的消息确认交错。
func (q *reportQuota) measure(ctx context.Context, dir directory) error {
	q.generation = ""           // 上次成功的快照不能在本次恢复失败后继续使用。
	count, total := 0, int64(0) // 两个局部累加器只在枚举完整成功后才对外可见。
	err := dir.Names(func(name string) error {
		if ctx != nil && ctx.Err() != nil { // 启动恢复可以被停录取消，写入时的限额复核由同步调用者收口。
			return ctx.Err()
		}
		id, ok := strings.CutSuffix(name, ".event") // 只承认已发布的正式事件，排除临时项和发送进度。
		if !ok || !reportKey(id) {
			return nil
		}
		file, err := dir.Open(name, false)  // 目录接口复核挂载和普通文件类型。
		if errors.Is(err, os.ErrNotExist) { // 其他进程可能在枚举和打开之间完成清理。
			return nil
		}
		if err != nil {
			return err // 权限和介质错误没有授权跳过容量核算。
		}
		stat, e := file.Stat()                              // 检查持有的 FD，避免重新按名字打开另一份文件。
		if err = errors.Join(e, file.Close()); err != nil { // 错误返回也要释放句柄；大量积压只需常数个打开文件。
			return err
		}
		if stat.Size() < 0 || stat.Size() > maxOutboxEntryBytes { // 异常大文件保留给恢复诊断，不能按正常事件入账。
			return errors.New("invalid outbox entry size")
		}
		count++
		total += stat.Size()
		if count > maxReportCount || total > maxReportBytes { // 盘点时满额是合法状态，超过硬上限才判失效。
			return errors.New("recording reliable outbox exceeds capacity")
		}
		return nil
	})
	if err != nil {
		return err
	}
	q.generation, q.count, q.bytes = dir.Identity(), count, total // 代际、条数和字节作为同一份快照发布。
	return nil
}

// reserve 在持锁状态下检查新条目。接近上限时复核，可识别独立发送进程归还的容量。
// 成功不预扣空间，计数推进点是正式 .event 的原子发布。
func (q *reportQuota) reserve(dir directory, size int64) error {
	if q.generation != dir.Identity() || q.count >= maxReportCount || q.bytes+size > maxReportBytes {
		if err := q.measure(nil, dir); err != nil { // 常规切段命中内存计数，不执行这次目录遍历。
			return err
		}
	}
	if q.count >= maxReportCount || q.bytes+size > maxReportBytes { // 一个新文件还需一个目录名；字节恰好用完允许提交。
		return errors.New("recording reliable outbox full; new critical recording commit deferred")
	}
	return nil
}

// remove 只在实际删除后归还对应文件的字节数，重复清理和换卡都不会多扣。
// 未初始化时下一次 reserve 直接读取删除后的目录。
func (q *reportQuota) remove(dir directory, id string) error {
	q.mu.Lock()
	defer q.mu.Unlock()
	name := id + ".event" // 调用者已校验该文件的业务报告及完整发送进度。
	if q.generation != dir.Identity() {
		return dir.Remove(name) // 尚未建账的卡只做原有的幂等文件清理。
	}
	file, err := dir.Open(name, false)
	if err != nil {
		return err
	}
	stat, e := file.Stat() // 事件不可变，删除前的 FD 大小就是应归还的额度。
	if err = errors.Join(e, file.Close()); err != nil {
		return err
	}
	if err = dir.Remove(name); err != nil { // unlink 失败的文件仍占配额。
		return err
	}
	q.bytes -= stat.Size()
	q.count--
	if q.count < 0 || q.bytes < 0 { // 检测到外部修改造成的不一致时，下次提交强制盘点。
		q.generation = ""
	}
	return nil
}

// playbackPath 只常驻定位摘要。全时录像必须唯一；事件只接受同一业务 ID 的事件段。
type playbackPath struct {
	physical string      // 全时段的单一受管文件名。
	parts    []eventPart // 同一事件的可见成员，只保存寻址所需边界。
	conflict bool        // 类型混用或全时业务 ID 重号时禁止打开。
}

// playbackPaths 属于同一挂载代际，由 Catalog.mu 或构造快照的单写者持有。
type playbackPaths map[string]playbackPath

// add 登记经过校验的索引。不同类型冲突时不允许按目录顺序任选一个。
func (paths playbackPaths) add(logical, physical string, part *eventPart) {
	if logical == "" { // schema 1 的历史没有远程播放身份。
		return
	}
	entry := paths[logical]
	if part != nil && entry.physical == "" {
		entry.parts = append(entry.parts, *part) // 按值持有摘要；写者可释放读索引缓冲。
	} else if part == nil && len(entry.parts) == 0 && (entry.physical == "" || entry.physical == physical) { // 重复登记同一个全时物理段是幂等操作。
		entry.physical = physical
	} else {
		entry.conflict = true
	}
	paths[logical] = entry
}

// orderEvents 冷扫描没有顺序保证，写者恢复后的历史已经按相同的时间与 ID 排序。
func (paths playbackPaths) orderEvents() {
	for _, entry := range paths {
		sort.Slice(entry.parts, func(i, j int) bool { return entry.parts[i].id < entry.parts[j].id }) // 受管名称中定宽 UTC 前缀已与索引起点核对。
	}
}

// lookup 在目录锁内复制事件成员，后续回收不会修改读者持有的序列。
func (paths playbackPaths) lookup(id string) (playbackPath, bool) {
	entry, ok := paths[id]
	entry.parts = slices.Clone(entry.parts) // 读者跨文件时不再借用写者的切片底层数组。
	return entry, ok
}

// needsPlaybackScan 判断是否缺少可直接寻址的当前目录结果。只有完整恢复的写者可确认缺项。
func (c *Catalog) needsPlaybackScan(generation, id string) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	if generation != c.generation {
		return true
	}
	_, known := c.paths[id]
	return !known && c.writer != generation
}

// replacePlayback 用完整的新快照替换前一挂载代际；恢复失败的半份历史永不发布。
func (c *Catalog) replacePlayback(generation string, paths playbackPaths) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.writer = generation                     // 此时磁盘历史已恢复完毕，写者随后逐次登记或回收。
	c.generation, c.paths = generation, paths // 一次替换所有身份，避免恢复中途向读者暴露不完整表。
	c.revision++
}

// recordPath 在首份索引持久化后登记，读取方使用提示时仍需核对磁盘身份和完整性。
func (c *Catalog) recordPath(generation, logical, physical string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.generation == generation && c.paths != nil { // 旧卡写者的迟到通知不能给新卡添加同名索引。
		c.paths.add(logical, physical, nil)
	}
	c.revision++ // 即便还没有目录表，也要让在途建表者识别这次新增。
}

// publishEvent 将整个已收口窗口一次交给读者，物理轮转不会发布半个目录。
func (c *Catalog) publishEvent(generation, logical string, parts []eventPart) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.generation == generation && c.paths != nil { // 新卡的表不能被此前挂载的写者更新。
		entry := c.paths[logical]
		// 恢复时可能已有只读预热的同一事件；以持写锁者刚复核的序列为准。
		entry.conflict = entry.conflict || entry.physical != ""
		entry.parts = parts // 发布后切片所有权转给目录，调用方不再写它。
		c.paths[logical] = entry
	}
	c.revision++
}

// forgetPath 回收一个物理段，只剩余仍在卡上的事件成员可用于后续定位。
func (c *Catalog) forgetPath(generation, logical, physical string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.generation == generation {
		entry := c.paths[logical]
		if entry.conflict {
			c.writer = "" // 下次扫描重新判定原冲突的幸存者。
		} else if len(entry.parts) > 1 {
			entry.parts = slices.DeleteFunc(entry.parts, func(p eventPart) bool { return p.id == physical }) // 可定位的幸存段沿用原业务身份。
			c.paths[logical] = entry
			c.revision++
			return
		}
		delete(c.paths, logical) // 最后一个成员被淘汰后，整个逻辑 ID 退出热表。
	}
	c.revision++
}

// releaseWriter 在交回目录写锁前撤销对缺项的保证。独立写者随后可能在该卡生成录像。
// 已知条目的文件名仍可作为提示，下一次成功打开还需读正式索引。
func (c *Catalog) releaseWriter(generation string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.writer == generation {
		c.writer = ""
	}
	c.revision++
}
