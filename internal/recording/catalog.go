// 目录状态只保存从持久文件推导的有界元数据。进程退出后由下一位写者重新建立。
package recording

import (
	"context"
	"errors"
	"os"
	"strings"
	"sync"
)

// Catalog 由一台设备的协调器持有。上报计数和回放查找分别同步，不让读帧等待写卡。
type Catalog struct {
	reports reportQuota // 报告确认可与录像并发，因此发送者使用同一个配额对象。
	// covers 只保存待检查的文件名，完整索引和图片不跨轮持有。
	covers coverQueue
	// mu 只保护字符串寻址表，不跨目录枚举、解析或读帧持锁。
	mu         sync.Mutex
	generation string        // 来自固定目录的挂载、设备号和 inode 组合。
	paths      playbackPaths // 仅含逻辑 ID 和物理 ID，不持有打开的媒体。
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
		if !ok || !recordID.MatchString(id) {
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

// playbackPaths 只记两种身份。空值标出重号，查找时不能依目录顺序任选一个。
type playbackPaths map[string]string

// add 忽略没有业务身份的旧索引，并保留不同文件共用同一业务身份的冲突。
func (paths playbackPaths) add(logical, physical string) {
	if logical == "" { // schema 1 没有远程业务身份，仍计入磁盘历史。
		return
	}
	if old, ok := paths[logical]; ok && old != physical {
		paths[logical] = "" // 再次登记同一物理索引是幂等的，两个物理文件则拒绝寻址。
	} else {
		paths[logical] = physical
	}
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
		c.paths.add(logical, physical)
	}
	c.revision++ // 即便还没有目录表，也要让在途建表者识别这次新增。
}

// forgetPath 在循环删除后失效该身份；重号的剩余映射由下一次读取重新确认。
func (c *Catalog) forgetPath(generation, logical string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.generation == generation {
		if existing, ok := c.paths[logical]; ok && existing == "" {
			// 旧冲突删除一方后，必须重新扫描以识别剩余的业务身份。
			c.writer = ""
		}
		delete(c.paths, logical) // 若该 ID 曾冲突，下一次查询可重新确认剩余文件。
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
