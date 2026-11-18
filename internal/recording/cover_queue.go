// 封面队列只保留受管名字；图片、完整媒体索引和可靠结果仍以卡上的文件为准。
package recording

import (
	"container/list"
	"context"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
	"os"
	"strings"
	"sync"
	"time"
)

// coverQueue 由同一设备各次 MQTT 连接共用，每张卡首次列名一次。
// 列表保存轮询顺序，映射用于去重以及区分回收与旧检查的并发通知。
type coverQueue struct {
	// pollMu 串行重连交接时的两次轮询。摄像头和录像通知只需短暂取得 mu。
	pollMu     sync.Mutex
	mu         sync.Mutex               // 只短暂保护链表和去重表，不持锁解码索引。
	generation string                   // 持久文件属于特定挂载和目录，卡替换后重建。
	ready      bool                     // 上轮枚举被取消或超过内存限额时需要重新发现。
	order      list.List                // 待确认结果和等待切段的任务共用公平轮询顺序。
	entries    map[string]*list.Element // 表项保存节点身份，避免旧的检查结果撤销新通知。
}

// touch 收到已持久化的新封面或录像删除通知，重新排到队尾。
// 替换节点使在途检查无法撤销一个更新的通知。换卡之前的通知不会污染新队列。
func (q *coverQueue) touch(generation, id string) {
	q.mu.Lock()
	defer q.mu.Unlock()
	if q.generation != generation { // 首次扫描之前的新增已持久化，届时会被枚举发现。
		return
	}
	if old := q.entries[id]; old != nil {
		q.order.Remove(old) // 同一文件的较新通知替换旧节点，而非累积多个任务。
	}
	if len(q.entries) >= 16384 && q.entries[id] == nil { // 只有新增身份计入固定上限，已有条目可重复唤醒。
		// 临时积压可能包含已经回收的文件名，下一轮由真实目录重建。
		q.ready = false
		return
	}
	q.entries[id] = q.order.PushBack(id) // 加入尾部让先前未处理的文件继续前进。
}

// PendingCovers 每次重新核对真实挂载。一次最多读八个候选，等待网络时不持队列锁。
func (c *Catalog) PendingCovers(ctx context.Context, options storage.Options) ([]Cover, error) {
	dir, err := storage.OpenDirectory(options) // 轮询本身不能挂载、格式化或创建录像目录。
	if err != nil {
		return nil, err
	}
	defer dir.Close() // 一次调用结束即释放目录，不阻止录像回收。
	return c.covers.poll(ctx, dir)
}

// poll 第一次或换卡后发现历史状态；后续由 SaveCover 和墓碑显式通知新增及回收。
// 枚举只有一次，按目录批次响应取消；失败时不把部分状态标为就绪。
func (q *coverQueue) poll(ctx context.Context, dir directory) ([]Cover, error) {
	q.pollMu.Lock() // 两次网络会话交接时，至多一个轮询者做磁盘检查。
	defer q.pollMu.Unlock()
	generation := dir.Identity()
	q.mu.Lock()
	if !q.ready || generation != q.generation { // 正常空闲轮询直接使用已发现的候选集合。
		q.order.Init()
		q.entries = make(map[string]*list.Element)
		q.generation = generation // 先建立空集合，枚举过程中到达的通知可直接合并。
		// 建表期间允许增量通知插入；目录遍历只在每次登记名称时短暂持锁。
		q.ready = true
		q.mu.Unlock()
		err := dir.Names(func(name string) error { // 按目录批次读取名字；这里不加载任何 JPEG 或 GOP。
			if err := ctx.Err(); err != nil { // 卡目录大时，退出会话无需等所有名称遍历完成。
				return err
			}
			id, ok := strings.CutSuffix(name, ".cover") // 临时状态和无关文件不能触发读取或删除工作。
			if !ok || !recordID.MatchString(id) {
				return nil
			}
			q.mu.Lock()
			defer q.mu.Unlock()
			if q.entries[id] != nil { // 写入通知可能比枚举更早登记同一文件。
				return nil
			}
			if len(q.entries) >= 16384 { // 内存上限与受管封面数量上限一致。
				return errors.New("cover scan capacity exceeded")
			}
			q.entries[id] = q.order.PushBack(id)
			return nil
		})
		q.mu.Lock()
		if err != nil {
			q.ready = false // 错误前建立的一部分队列不能作为完整卡清单。
			q.mu.Unlock()
			return nil, err
		}
	}
	// 先轮转再做 I/O。一个坏文件或尚在退避的上传不会挡住后面的候选。
	var candidates [8]*list.Element // 预算计算的是检查数，八个已完成项也会用完本轮预算。
	for i := 0; i < min(len(candidates), q.order.Len()); i++ {
		node := q.order.Front()
		candidates[i] = node     // 在锁内保存节点指针，锁外只借用其不可变文件名。
		q.order.MoveToBack(node) // 先轮转，单项读取失败不会让同一文件长久占据队首。
	}
	q.mu.Unlock()
	var batch []Cover // 只向网络工作者返回本轮确实可执行的候选。
	var failures error
	for _, node := range candidates {
		if node == nil { // 目录少于八项时跳过数组未填充的位置。
			break
		}
		if err := ctx.Err(); err != nil { // 每次磁盘读取前再次响应取消。
			return nil, err
		}
		id := node.Value.(string)
		item, retire, err := inspectCover(dir, id)
		if err != nil {
			// 保留失败节点供下轮重试，同时交付同批其他已经验证的状态。
			failures = errors.Join(failures, err)
			continue
		}
		if item != nil {
			batch = append(batch, *item) // 结构体不包含打开的媒体 FD。
		}
		if retire {
			q.mu.Lock()
			if q.entries[id] == node { // 如果已被循环回收唤醒，新节点应留给下一轮复核。
				delete(q.entries, id)
				q.order.Remove(node)
			}
			q.mu.Unlock()
		}
	}
	return batch, failures // 调用方仍可发送成功项，并独立记录失败阶段。
}

// inspectCover 返回可发送工作以及是否可以退出轮询。未确认事件独立于视频保留期。
// 完成或退避状态只检查索引存在性，不解码无用的分片、检测标记和冻结上报。
func inspectCover(dir directory, id string) (*Cover, bool, error) {
	state, err := readCover(dir, id)
	if errors.Is(err, os.ErrNotExist) { // 墓碑通知可以早于轮询，封面本身已消失时直接退出。
		return nil, true, nil
	}
	if err != nil {
		return nil, false, err // 读不出状态时不能把它视为完成，否则会丢失可靠结果。
	}
	if len(state.Result) > 0 && !state.ResultSent { // 确认回执只需要冻结的上报字节，即使录像已删除也可补发。
		return &Cover{FileID: id, State: state}, false, nil
	}
	if !state.Done && state.NextAt <= time.Now().Unix() { // 真正要上传图片时，才需要索引中的时间覆盖。
		index, err := readIndex(dir, id)
		if err == nil {
			if index.RecordingID != state.RecordingID { // 同名文件并不证明它与抓图时属于同一条业务录像。
				return nil, false, errors.New("cover recording generation changed")
			}
			if !index.Complete { // 活动段待录像工作者完成提交后再上传。
				return nil, false, nil
			}
			return &Cover{id, state, &index}, false, nil
		}
		if !errors.Is(err, os.ErrNotExist) { // 只有确定缺少正式索引才能进入孤儿清理。
			return nil, false, err
		}
	} else {
		file, err := dir.Open(id+".idx", false) // 已完成或暂未到期的项只复核存在性，不解析分片列表。
		if err == nil {
			return nil, state.Done, file.Close() // 终态退出队列，退避中的项留到以后，不提早申请新上传。
		}
		if !errors.Is(err, os.ErrNotExist) {
			return nil, false, err
		}
	}
	// 正式索引已经移除且没有待发结果。逐项删除可重试，保留此前的孤儿清理语义。
	for _, ext := range []string{".jpg", ".cover"} { // 先删除图片，再移除作为恢复入口的封面状态。
		if err := dir.Remove(id + ext); err != nil && !errors.Is(err, os.ErrNotExist) {
			return nil, false, err
		}
	}
	return nil, true, nil
}
