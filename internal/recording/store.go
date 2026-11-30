// Store 以单个工作者执行录像文件、索引提交和循环覆盖。
// 文件系统接口仅为主机故障回归提供替身，公开入口始终核对真实挂载。
// 正常提交顺序为：追加完整 moof/mdat、同步媒体、同步临时索引、原子替换索引。
// 目录同步成功后才推进 checkpoint 节拍，读取者始终只看到完整旧版或新版快照。
// 文件结束再提交 complete 快照，然后把 partial 改名为 mp4 并同步目录。
// 从第一步到最后一步可能任意中断，恢复只信任已经发布的正式索引。
// 未索引尾部即使形似完整分片也不纳入回看，避免使用无法证明持久的簇数据。
// 恢复会校验已提交初始化和所有分片摘要，再截尾到最后可靠 Bytes。
// 已提交数据损坏时停止录制并保留证据，不能通过删除损坏历史假装自愈。
// 循环清理顺序为：最旧 complete 索引改为墓碑、同步目录、删除媒体、删除墓碑。
// 墓碑先退出查询结果，后续崩溃恢复沿事务完成，不留下指向缺失媒体的条目。
// 当前 partial 不属于 history，无法回收足够空间时必须失败并等待下一次尝试。
// 应用配额、实际可用量和目录规模分别约束逻辑占用、文件系统空间及索引内存。
// FAT 簇开销未被逻辑字节精确计入，因此每次追加仍需要实际 Bavail 检查。
// 小配额将单文件上限缩到配额一半，确保存在能被淘汰的已完成文件。
// 没有足够空间时不转写 U 盘或 NAND，也不删除应用、日志或普通用户文件。
// 所有数据面调用属于唯一磁盘工作者，SDK 采集回调不得进入这里等待同步。
// 外层 Runner 在卡故障时撤销录像引用，观看者继续持有其独立采集引用。
// 文件 ID 由 UTC 微秒与随机代际组成，排他创建保护校时回退和重启碰撞。
// 循环淘汰依照索引实际开始时刻，FAT mtime 和文件遍历顺序不能改变优先级。
// 未来 event 文件共用同一目录和清理顺序，不能因历史模式不同无限保留。
// 读者获得的偏移有提交边界，远程读取授权及有期限的读保护不在此实现。
// 当前索引处理无 B 帧 H.264/H.265 及可选 AAC-LC；事件关联本期不实现。
// 用于主机回归的 directory 替身无法经产品配置启用，不构成静默硬件后端。
// 成功写入 API 表示接受了有界 GOP，只有同步发布的快照才是耐久查询事实。
// 文件系统缓存、卡控制器和掉电时序仍影响持久性，不能用节拍数字承诺最大丢失量。
// 持有 flock 的句柄由 Store 独占，单次失败重试前必须关闭并重建磁盘状态。
// 所有历史摘要只保留 ID、起点和大小，完整分片表按需读取后释放。
// 元数据和媒体均有固定字节上限，任何损坏长度都不能决定无限分配。
// 失败标志禁止后续 Finish 发布未索引尾部，Close 仍负责释放现有句柄。
// 启动清理只删除可证明没有媒体的初始化残片，未知载荷隔离并限制数量。
// 隔离超限会明确失败，不能以自动丢弃未知录像换取持续成功状态。
package recording

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"os"
	"sort"
	"strings"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/bluenviron/mediacommon/v2/pkg/formats/mp4/codecs"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// directory 的实现必须把所有相对文件名限制到一个已固定的目录。
// 生产实现检查挂载身份；主机替身只使用 testing 临时目录。
type directory interface {
	// Identity 绑定同一个挂载与目录，防止换卡沿用配额或寻址结果。
	Identity() string
	// VolumeID 是当前固定挂载的已验证 FAT 序列，未知时为空。
	VolumeID() string
	// Open 的创建模式必须排他且不跟随链接；返回句柄由调用者关闭。
	Open(string, bool) (*os.File, error)
	// Writable 仅为已验证 partial 的截尾恢复提供写句柄，不得自动创建。
	Writable(string) (*os.File, error)
	// Rename 的 replace 参数区分快照更新与禁止覆盖的媒体发布。
	Rename(string, string, bool) error
	// Remove 只能处理单个叶子目录项，禁止递归和路径逃逸。
	Remove(string) error
	// Names 必须分批遍历，回调错误立即上交，不得忽略预算耗尽。
	Names(func(string) error) error
	// Capacity 返回实际文件系统总量与可用量，不使用配置的卡标称容量。
	Capacity() (uint64, uint64, error)
	// Lock 返回覆盖整个写入寿命的内核排他锁，关闭文件自动释放。
	Lock() (*os.File, error)
	// Sync 提交目录项变更，与媒体文件的 Sync 是两个独立步骤。
	Sync() error
	// Close 只关闭目录自身；所有子文件须先由唯一所有者释放。
	Close() error
}

// closedClip 仅在内存保留清理所需的摘要，不保留全部分片表。
// 目录规模受 MaxSegments 限制，防止长期运行无界增长。
type closedClip struct {
	// event 是事件物理段的边界摘要，恢复与回放共用，避免常驻整卡 GOP 表。
	event *eventPart
	// logical 用于循环删除时撤销已登记的业务身份。
	logical string
	// id 是经过严格验证的受管文件标识，不是来自用户的自由路径。
	id string
	// start 来自索引 UTC；FAT 时间戳精度和本地时区不参与排序。
	start int64
	// bytes 计入媒体与索引逻辑字节，实际簇占用另由可用空间约束。
	bytes uint64
	// 快照只复用文件元数据吻合的已完成片段，也记录可靠上报是否已经冻结。
	indexStamp storage.FileStamp
	mediaStamp storage.FileStamp
	reports    bool
}

// Store 独占目录锁、当前文件和有界历史目录。
// 使用者必须串行调用写入与关闭，不得从实时采集回调调用。
type Store struct {
	// retired 保存当前逻辑事件中视频已淘汰的成员时间摘要；检测事实留在 TF。
	retired      []eventPart
	retiredBytes uint64
	// eventID 仅由持有目录写锁的写者读写。非空时轮转保持同一业务身份。
	eventID string
	// trigger 保存首个 IDR 之前的逻辑边界与已确认检测，仅由目录写者更新。
	trigger eventTrigger
	// eventEnd 是上个已关闭成员的 UTC 右边界，用来在新段落盘前识别回拨。
	eventEnd int64
	// catalog 的生命周期独立于录像任务，正常移交 Store 时沿用同一配额。
	catalog *Catalog
	// detector 由本代录像采集引用管理，恢复旧文件时保持 nil。
	detector *detectionTimeline
	// onCommit 只在工作者内通知已同步事实，回调不得执行 I/O。
	onCommit func()

	// failed 防止 I/O 失败后把未索引尾部发布为完整文件。
	failed bool
	// dir 固定本次真实挂载；卡移除后此对象不得转写同名 NAND 目录。
	dir directory
	// lock 的描述符覆盖整个工作者寿命，退出时关闭自动释放 flock。
	lock *os.File
	// options 是已校验的不可变预算，写入过程中不读取外部可变配置。
	options Options
	// quota 取应用上限和文件系统水位较小值，不把预留空间算成配额。
	quota uint64
	// history 只收录已发布文件；当前 partial 不能进入循环删除集合。
	history []closedClip
	// historyChanges 控制快照写入频率。变更先提交实际媒体和索引。
	historyChanges int
	// used 随已完成文件加入和删除推进，不重复计算当前写入前缀。
	used uint64
	// 当前媒体及索引只归写入工作者所有。
	// file 非空时由 Store 独占关闭；索引或同步失败后保留恢复证据。
	file *os.File
	// index 可含尚未 checkpoint 的内存进度，读取者只看磁盘原子快照。
	index Index
	// lastCheckpoint 用 Go 单调时钟控制同步节拍，不受 NTP 校时影响。
	lastCheckpoint time.Time
}

// OpenStore 核对预算和真实存储后获取排他录像锁。
// 存储失败返回明确错误，不创建根分区中的替代目录。
func OpenStore(options Options) (*Store, error) {
	// 公开构造先做纯参数检查，非法模式和预算不能触碰介质或硬件。
	// 生产实现始终打开真实块设备目录，不暴露可切换到测试替身的选项。
	// 传感器由外层 Runner 在成功恢复此对象之后再取得。
	if err := options.Validate(); err != nil {
		return nil, err
	}
	dir, err := storage.OpenDirectory(options.Storage)
	if err != nil {
		return nil, err
	}
	// openStore 成功后接管目录寿命；失败时仅外层关闭目录。
	// 内部负责释放可能已取得的锁及媒体句柄，避免双重所有权。
	store, err := openStore(dir, options)
	if err != nil {
		dir.Close()
	}
	return store, err
}

// openStore 在取得锁后恢复已提交边界和未结束删除事务。
// 锁覆盖 Store 整个寿命，不允许两个进程同时循环覆盖相同目录。
func openStore(dir directory, options Options) (*Store, error) {
	// 锁先于目录恢复取得，否则两个进程可能同时截尾或清理同一历史。
	// 当前工作者一旦获得锁就持续持有，所有历史内存都是该寿命内的快照。
	// 查询读者不持此锁，依赖原子索引发布避免读取半条 JSON。
	lock, err := dir.Lock()
	if err != nil {
		return nil, fmt.Errorf("lock recording directory: %w", err)
	}
	if options.Catalog == nil {
		options.Catalog = &Catalog{}
	}
	store := &Store{dir: dir, lock: lock, options: options, catalog: options.Catalog}
	total, _, err := dir.Capacity()
	if err == nil {
		// 百分比先除后乘以避免大容量乘法溢出，舍入结果偏保守。
		// 显式小配额只会收紧限制，不能越过实际文件系统容量水位。
		// 实际可用空间与预留量在每次追加前另行检查，配额不能代替它。
		store.quota = total / 100 * uint64(options.UsagePercent)
		if options.MaxBytes != 0 && options.MaxBytes < store.quota {
			store.quota = options.MaxBytes
		}
		if store.quota < 4*1024*1024 {
			err = errors.New("recording quota is below 4 MiB")
		}
	}
	// 启动扫描只建立历史摘要和恢复未完成事务，不缓存完整卡上媒体。
	// 恢复遇到损坏证据立即报错，不能为了继续录制自动清空整张卡。
	if err == nil {
		// 只有重启或故障恢复进入目录扫描。
		// 正常策略切换转交实际 Store，既不释放 flock 也不伪造恢复证明。
		// 最终 mp4 检查已提交边界，partial 另外核对摘要再截尾。
		// 新写者重新取得目录锁，外部离线清理或上一进程的未完成事务均以磁盘为准。
		err = store.catalog.reports.restore(options.recoveryContext, dir)
		if err == nil {
			err = store.recover()
		}
		if err == nil {
			store.checkpointHistory(options.recoveryContext)
			// 历史索引已在恢复中逐份核过，直接发布轻量映射，不再第二次打开整卡。
			paths := make(playbackPaths, len(store.history))
			for _, clip := range store.history {
				paths.add(clip.logical, clip.id, clip.event) // 恢复使用与实时轮转一致的事件成员摘要。
			}
			store.catalog.replacePlayback(dir.Identity(), paths)
		}
	}
	// 恢复可能已经打开一个待截尾文件，失败也必须关闭它以释放句柄。
	// 保留磁盘证据供下次恢复或人工修复；关闭句柄不代表事务成功。
	// 目录关闭仍归调用者，锁关闭仅释放这次失败的所有权。
	if err != nil {
		if store.file != nil {
			store.file.Close()
		}
		lock.Close()
		return nil, err
	}
	return store, nil
}

// checkpoint 先持久同步媒体，再原子替换有界索引快照。
// 读取者只能看到完整旧索引或完整新索引，不会读取半条 JSON。
func (s *Store) checkpoint() error {
	return s.timedCheckpoint(time.Time{})
}

// timedCheckpoint 接收当前 GOP 写入的起点，以整次提交是否超时决定是否保留子阶段耗时。
// 单独的初始化或结束提交传零值，只有其本身较慢时才记录。
func (s *Store) timedCheckpoint(writeStarted time.Time) error {
	if s.file == nil {
		return nil
	}
	// 提交顺序是媒体字节、临时索引、索引替换、目录项同步。
	// 任何一步失败都停止写入尝试，不能把尚未持久的偏移告诉查询者。
	// 卡控制器真实断电行为仍须实测，此处仅遵守文件系统同步接口。
	started := time.Now()
	if err := s.file.Sync(); err != nil {
		return fmt.Errorf("sync recording media: %w", err)
	}
	mediaSynced := time.Now()
	// 快照包含截至当前内存索引的完整状态；读取者看到旧版或新版之一。
	// 序列化结果另设字节预算，即使分片数合法也不能生成无界 JSON。
	data, err := json.Marshal(s.index)
	if err != nil || len(data) > MaxIndexBytes {
		return errors.New("recording index serialization exceeds budget")
	}
	temporary := s.index.ID + ".idx.tmp"
	// 上次崩溃留下的快照不作为媒体证据；仅删除自己的临时项。
	// 缺少上次临时索引属于幂等清理，包装后的 ENOENT 也应接受。
	// 其他 I/O 错误继续失败，不能留下旧临时文件后假装发布成功。
	if err = s.dir.Remove(temporary); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	// 临时项排他创建，索引发布者在锁内独占此名称空间。
	// 临时文件内容先同步再关闭，失败时保留旧正式索引作为唯一提交证据。
	file, err := s.dir.Open(temporary, true)
	if err != nil {
		return err
	}
	// os.File.Write 对短写返回错误，只有整份 JSON 写完才允许同步和发布。
	// 关闭错误同样影响提交结果，即使先前 fsync 成功也不能忽略。
	indexOpened := time.Now()
	_, writeErr := file.Write(data)
	indexWritten := time.Now()
	if writeErr == nil {
		writeErr = file.Sync()
	}
	// 必须同时处理写入、同步与关闭三个结果，不能仅依据 rename 判断成功。
	// 旧快照在新快照完整发布前仍是唯一查询边界。
	indexSynced := time.Now()
	closeErr := file.Close()
	if writeErr != nil {
		return fmt.Errorf("write recording index snapshot: %w", writeErr)
	}
	if closeErr != nil {
		return closeErr
	}
	// 替换仅允许作用于本文件 ID 的索引，媒体本身从不覆盖历史目标。
	// 目录同步确保名称发布进入文件系统提交路径，再推进同步节拍。
	// 节拍使用 time.Time 的单调分量，NTP 校时不会造成无限延后。
	if err = s.dir.Rename(temporary, s.index.ID+".idx", true); err != nil {
		return err
	}
	renamed := time.Now()
	if err = s.dir.Sync(); err != nil {
		return err
	}
	s.lastCheckpoint = time.Now()
	// 单调耗时区分媒体、索引文件和目录同步。墙钟边界只用来关联生产者记录的满队列时刻。
	// 只记录较慢的提交，不在逐帧分发中执行任何日志或磁盘操作。
	if s.lastCheckpoint.Sub(started) >= 200*time.Millisecond || (!writeStarted.IsZero() && s.lastCheckpoint.Sub(writeStarted) >= 200*time.Millisecond) {
		slog.Warn("recording checkpoint slow", "start_us", started.UnixMicro(), "end_us", s.lastCheckpoint.UnixMicro(),
			"media_sync_us", mediaSynced.Sub(started).Microseconds(), "index_prepare_us", indexOpened.Sub(mediaSynced).Microseconds(),
			"index_write_us", indexWritten.Sub(indexOpened).Microseconds(), "index_sync_us", indexSynced.Sub(indexWritten).Microseconds(),
			"close_rename_us", renamed.Sub(indexSynced).Microseconds(), "dir_sync_us", s.lastCheckpoint.Sub(renamed).Microseconds())
	}
	if s.onCommit != nil {
		s.onCommit()
	}
	return nil
}

// begin 从已编码的初始化块建立唯一新文件，不覆盖历史。
// 空索引也先提交，启动恢复因此可以识别已开始但没有完整分片的文件。
func (s *Store) begin(init []byte, utc int64, capture uint64) error {
	if utc < MinUTCUS || utc > MaxUTCUS || len(init) == 0 || len(init) > 65536 {
		return errors.New("recording initialization or wall clock invalid")
	}
	// 新索引以将要提交的容器初始化为准。每个物理文件创建时只解析一次。
	var decoded fmp4.Init
	if err := decoded.Unmarshal(bytes.NewReader(init)); err != nil || len(decoded.Tracks) == 0 {
		return errors.New("invalid recording video initialization")
	}
	codec := media.VideoCodecForKind(storedVideo(decoded.Tracks[0].Codec).kind)
	if codec == "" {
		return errors.New("unsupported recording video initialization codec")
	}
	// 文件时间来自真实映射，不能在未校时状态写入 1970 年的伪历史。
	// 随机代际与排他创建共同避免时间回拨、同微秒开始或重启碰撞。
	// 碰撞时直接失败重试，不覆盖先前文件。
	var random [8]byte
	if _, err := rand.Read(random[:]); err != nil {
		return err
	}
	id := fmt.Sprintf("rec-%020d-%s", utc, hex.EncodeToString(random[:]))
	logical, mode := s.eventID, s.options.Mode
	if mode == "events" && s.eventEnd-utc >= 1000 { // 先拒绝回拨，避免永久写入无法按 UTC 连播的重叠段。
		return errors.New("event recording clock moved backwards")
	}
	if logical == "" {
		var err error
		logical, err = newRecordingID() // 全时段每文件分配一次业务身份。
		if err != nil {
			return err
		}
	}
	file, err := s.dir.Open(id+".partial", true)
	if err != nil {
		return err
	}
	// 新媒体句柄立即登记到 Store，后面任一步失败都由 Close 统一释放。
	// 初始化摘要属于这个文件，后续恢复不能用其他文件的 moov 填补。
	// 初始快照没有样本，因此查询尚无可播放覆盖。
	s.file = file
	sum := sha256.Sum256(init)
	schema := 2
	if mode == "events" || s.detector != nil && s.detector.enabled.Load() { // 事件即使没有命中标记也采用支持检测的索引版本。
		schema = 3
	}
	s.index = Index{RecordingID: logical, VolumeID: s.dir.VolumeID(), Audio: s.options.Audio, VideoCodec: codec, SchemaVersion: schema, ID: id, Mode: mode, StartUTCUS: utc, EndUTCUS: utc, CaptureStartUS: capture, ClockMapping: "producer_pts_to_receive_utc", TimeScale: 1000000, InitBytes: uint32(len(init)), InitSHA256: hex.EncodeToString(sum[:]), Bytes: uint64(len(init))}
	// 初始化先写后同步，空快照只能引用实际已经提交的初始化字节。
	// 初次快照前失败的文件在重启时由孤立初始化判定处理。
	// 初始化追加和首次空快照也可能失败，错误后保留 partial 由恢复识别。
	// 如果尚无正式索引，恢复只会清理可证明仅含 ftyp/moov 的数据。
	// 不能因为第一次提交失败就删除可能已经含有媒体的未知文件。
	if _, err = file.Write(init); err != nil {
		return err
	}
	if err := s.checkpoint(); err != nil {
		return err // 不能发布没有完成索引提交的身份。
	}
	// 目录同步结束后，后续 GOP 复用这条路径。
	// 活动索引同样占据业务身份，重复身份不能因尚未切段而漏判。
	if s.index.Mode != "events" { // 事件成员待逻辑收口后一次发布。
		s.catalog.recordPath(s.dir.Identity(), s.index.RecordingID, s.index.ID)
	}
	return nil
}

// WriteGOP 将完整、可独立恢复的 GOP 写成一个 fMP4 分片。
// 轮转条件包括时间、文件字节和索引条数，每次都在 IDR 边界完成。
// 输入载荷只借用到函数返回，持久化成功后才推进索引边界。
func (s *Store) WriteGOP(init []byte, start uint64, utc int64, samples []*fmp4.Sample) error {
	return s.writeAV(init, start, utc, samples, nil, 0)
}

// writeAV 在同一个持久事务中提交视频 GOP 及其 AAC 样本。
// 两轨时间基分开换算，共同使用真实采集时间，不能使用 RTP 时钟。
func (s *Store) writeAV(init []byte, start uint64, utc int64, samples []*fmp4.Sample, audio []*fmp4.Sample, firstAudio uint64) (result error) {
	// 测量整次追加工作，涵盖空间检查、封装与媒体/索引同步，不猜测单一系统调用耗时。
	// 只有超过 200ms 才输出元数据，帮助解释固定输入队列的溢出；不记录码流。
	// 此阈值是诊断提示，不改变丢帧、同步或存储配额策略。
	// 诊断使用 Go 单调时钟，NTP 改时不会被误记为磁盘操作变慢。
	// 阈值只说明一次调用耗时，不将它冒充 TF 某个系统调用的测量结果。
	writeStarted := time.Now()
	var mediaWrite, spaceTime, muxTime, validateTime, checkpointTime time.Duration
	defer func() {
		if elapsed := time.Since(writeStarted); elapsed > 200*time.Millisecond {
			slog.Warn("recording storage operation slow", "elapsed_ms", elapsed.Milliseconds(), "start_us", writeStarted.UnixMicro(), "end_us", writeStarted.Add(elapsed).UnixMicro(), "space_us", spaceTime.Microseconds(), "mux_us", muxTime.Microseconds(), "media_write_us", mediaWrite.Microseconds(), "hash_validate_us", validateTime.Microseconds(), "checkpoint_us", checkpointTime.Microseconds(), "recording_id", s.index.ID)
		}
	}()
	// 命名返回值让所有失败路径统一进入禁止再发布状态。
	// 写入可能已经改变磁盘尾部，所以错误后不能仅重试当前 GOP。
	// 外层必须关闭对象并重新按最后持久索引恢复。
	defer func() {
		if result != nil {
			s.failed = true
		}
	}()
	if s.failed {
		return errors.New("recording writer already failed; recovery required")
	}
	if s.options.Mode == "events" && s.eventID == "" { // 防止未触发的 GOP 在配额检查时提前回收历史。
		return errors.New("recording event has not started")
	}
	if len(samples) == 0 || len(samples) > MaxGOPFrames || samples[0] == nil || samples[0].IsNonSyncSample {
		return errors.New("recording GOP must start with IDR")
	}
	if len(init) == 0 || len(init) > 65536 {
		return errors.New("invalid recording initialization size")
	}
	// 输入只借用到本次返回，容器编码不会保留来自 SDK 的缓冲区。
	// 逐样本核对非空和时长；总载荷和总时间在封装前限制。
	// 样本数量上限使求和在固定整数范围内完成。
	var payload uint64
	var duration uint64
	for _, sample := range samples {
		if sample == nil || sample.Duration == 0 {
			return errors.New("invalid recording sample duration")
		}
		payload += uint64(len(sample.Payload))
		duration += uint64(sample.Duration)
	}
	if payload > MaxGOPBytes || duration > 2000000 {
		return errors.New("recording GOP exceeds byte or time budget")
	}
	// 小配额也必须能轮转，不能让当前文件占满后又无法清理自己。
	fileLimit := uint64(MaxFileBytes)
	if s.quota/2 < fileLimit {
		fileLimit = s.quota / 2
	}
	// 轮转始终发生在完整 GOP 前，旧文件结束后新文件从本组 IDR 开始。
	// 回退时间不能无符号下溢，先比较再做相对时间减法。
	// 文件字节、目标时长和分片数量限制任何一项达到都立即轮转。
	if s.rotationDue(start) || (s.file != nil && s.index.Bytes+payload+65536 > fileLimit) {
		if err := s.Finish("split"); err != nil {
			return err
		}
	}
	// 预留不止媒体载荷，还包括最坏索引快照及容器头部。
	// 先回收可删除历史再创建新文件，避免创建后无法同步空索引。
	// 当前 partial 在另一条预算中计入，绝不纳入历史删除候选。
	spaceAt := time.Now()
	if err := s.ensureSpace(payload + MaxIndexBytes + 65536); err != nil {
		return err
	}
	spaceTime = time.Since(spaceAt)
	if s.file == nil {
		if err := s.begin(init, utc, start); err != nil {
			return err
		}
	}
	// 文件内 tfdt 使用首个 IDR 的 PTS 为零点，不使用写盘时间。
	// 每组数据生成一个 moof/mdat，序号从一递增且不跨文件复用状态。
	// 有界 WriteSeeker 限制第三方封装器的回写范围和总内存。
	relative := start - s.index.CaptureStartUS
	part := fmp4.Part{SequenceNumber: uint32(len(s.index.Fragments) + 1), Tracks: []*fmp4.PartTrack{{ID: 1, BaseTime: relative, Samples: samples}}}
	// 音轨只在本文件已经声明 Audio 的情况下追加，不能运行中改变 moov。
	// 麦克风总许可改变必须先结束文件，再以新初始化建下一段。
	// 视频轨时基一百万，音频轨时基一万六；两者都从实际采集 PTS 求相对值。
	// 各轨 tfdt 不是 GOP 序号，不能把视频微秒直接写到音频 tick。
	var audioBytes uint64
	if len(audio) > 0 {
		if !s.index.Audio || len(audio) > 40 || firstAudio < s.index.CaptureStartUS {
			return errors.New("invalid recording AAC track boundary")
		}
		for _, sample := range audio {
			if sample == nil || sample.Duration != 1024 || len(sample.Payload) == 0 {
				return errors.New("invalid recording AAC sample")
			}
			audioBytes += uint64(len(sample.Payload))
		}
		// 每组覆盖限制到一包的边界余量，允许整包跨越视频切点。
		// 没有完整音频时由索引标明本分片只包含视频，仍保留文件原有音轨布局。
		// 载荷总量独立限额，再与有界视频容器一起计入实际追加字节。
		audioEnd := firstAudio + uint64(len(audio))*64000
		if firstAudio < start || firstAudio > start+64000 || audioEnd < start+duration || audioEnd > start+duration+64000 {
			return errors.New("recording AAC does not cover video GOP")
		}
		if audioBytes > 32768 {
			return errors.New("recording AAC fragment exceeds budget")
		}
		part.Tracks = append(part.Tracks, &fmp4.PartTrack{ID: 2, BaseTime: (firstAudio - s.index.CaptureStartUS) * 16000 / 1000000, Samples: audio})
	}
	// 样本大小已验证。按实际载荷和 box 头预留容量，避免预录回填时反复扩容和复制。
	buffer := &boundedBuffer{data: make([]byte, 0, int(payload+audioBytes)+4096), limit: MaxGOPBytes + 65536}
	muxAt := time.Now()
	if err := part.Marshal(buffer); err != nil {
		return fmt.Errorf("mux recording fragment: %w", err)
	}
	muxTime = time.Since(muxAt)
	data := buffer.data
	// 媒体追加失败不改变索引；下次恢复会丢弃未提交尾部。
	writeAt := time.Now()
	if _, err := s.file.Write(data); err != nil {
		return fmt.Errorf("append recording fragment: %w", err)
	}
	mediaWrite = time.Since(writeAt)
	// 只有整块成功追加才推进内存索引；半写不产生新的可见范围。
	// 摘要覆盖实际 moof/mdat 字节，恢复可以发现陈旧簇、截断或错误尾部。
	// 内存进度还需下一次 checkpoint，尚不等于查询可见事实。
	validateAt := time.Now()
	sum := sha256.Sum256(data)
	s.index.Fragments = append(s.index.Fragments, Fragment{Offset: s.index.Bytes, Length: uint32(len(data)), StartUS: relative, EndUS: relative + duration, SHA256: hex.EncodeToString(sum[:]), Samples: uint32(len(samples)), VideoOnly: s.index.Audio && len(audio) == 0})
	s.index.Bytes += uint64(len(data))
	s.index.EndUTCUS = s.index.StartUTCUS + int64(relative+duration)
	s.detector.collect(&s.index, false)
	if err := s.index.Validate(s.index.ID); err != nil {
		return err
	}
	// 同步节拍与 GOP 边界独立，不要求每个片段都立即刷新卡缓存。
	// Finish 会无条件提交最后进度，正常退出不等待下一次节拍。
	// 同步失败进入统一失败状态，后续 Close 只释放句柄。
	validateTime = time.Since(validateAt)
	if time.Since(s.lastCheckpoint) >= s.options.SyncInterval {
		checkpointAt := time.Now()
		err := s.timedCheckpoint(writeStarted)
		checkpointTime = time.Since(checkpointAt)
		return err
	}
	return nil
}

// Finish 提交完整索引并发布媒体文件，空片段只清理本次新建项。
// 任何失败保留可恢复文件，不把未成功提交描述成已完成。
func (s *Store) Finish(reason string) (result error) {
	defer func() {
		if result != nil {
			s.failed = true
		}
	}()
	// 曾发生失败的对象必须重开恢复，不可借 Finish 强行发布未索引尾部。
	// 没有活动文件则是幂等空操作，历史文件不因重复停止被再次登记。
	if s.failed {
		return errors.New("recording writer already failed; recovery required")
	}
	if s.file == nil {
		return nil
	}
	// 空文件只含初始化块，不应出现在日期覆盖和回看列表中。
	// 只清理本次创建的 partial 与索引，其他历史及用户文件不受影响。
	// 清理仍需目录同步，失败不能被当作正常完整文件。
	if len(s.index.Fragments) == 0 {
		file := s.file
		s.file = nil
		if err := file.Close(); err != nil {
			return err
		}
		// 这里仅处理尚无媒体样本的本代空对象，不扩展到已完成历史。
		// 个别叶子不存在可幂等继续，权限或挂载失败不能忽略。
		for _, suffix := range []string{".partial", ".idx"} {
			if err := s.dir.Remove(s.index.ID + suffix); err != nil && !errors.Is(err, os.ErrNotExist) {
				return err
			}
		}
		if s.index.Mode != "events" {
			s.catalog.forgetPath(s.dir.Identity(), s.index.RecordingID, s.index.ID)
		}
		return s.dir.Sync()
	}
	// 先发布 complete 快照，再将 partial 原子改名为 mp4。
	// 此窗口崩溃时恢复仍可从完整索引和 partial 确认提交边界。
	// 查询也兼容该短暂名称窗口，不必等文件最终轮转才能看已提交前缀。
	s.detector.seal(&s.index)
	s.index.Complete = true
	s.index.Reason = reason
	if s.index.Mode != "events" && s.index.RecordingID != "" && len(s.index.Reports) == 0 { // 恢复已冻结的全时段时不能重新生成原包时间。
		s.index.ReportedAt = time.Now().UnixMilli()
		s.index.Reports, result = buildReports(s.index, s.index.ReportedAt)
		if result != nil {
			return result
		}
	}
	if err := s.checkpoint(); err != nil {
		return err
	}
	// 发件箱在视频循环淘汰之后仍独立保留，缓存满时明确阻止新关键提交。
	if err := s.catalog.reports.save(s.dir, s.index); err != nil {
		return err
	}
	// 先完成文件 Sync，再关闭媒体句柄；Close 的成功不能代替 Sync。
	// 关闭失败也中止名称发布，不能把未确认完成的对象加入清理集合。
	// 成功关闭后清空句柄，后续错误由下次恢复解决，不重复写同一 inode。
	if err := s.file.Close(); err != nil {
		return err
	}
	s.file = nil
	// 最终名称采用 NOREPLACE，校时或随机碰撞也不能覆盖既有录像。
	// 发布及目录同步完成之后才把它加入可循环删除的历史集合。
	if err := s.dir.Rename(s.index.ID+".partial", s.index.ID+".mp4", false); err != nil {
		return err
	}
	if err := s.dir.Sync(); err != nil {
		return err
	}
	// 逻辑配额计入媒体和实际快照字节；FAT 簇与目录开销由真实可用量兜底。
	// 日志只含 ID、时间和字节，不记录编码媒体或任何平台鉴权材料。
	// 历史排序对全部模式统一，未来事件片也不默认永久锁定。
	data, _ := json.Marshal(s.index)
	size := s.index.Bytes + uint64(len(data))
	slog.Info("recording clip committed", "recording_id", s.index.ID, "start_utc_us", s.index.StartUTCUS, "end_utc_us", s.index.EndUTCUS, "bytes", s.index.Bytes, "reason", reason, "detections", len(s.index.Marks))
	s.history = append(s.history, closedClip{event: describeEventPart(s.index), logical: s.index.RecordingID,
		id: s.index.ID, start: s.index.StartUTCUS, bytes: size, reports: len(s.index.Reports) > 0})
	s.used += size
	s.historyChanges++
	s.sortHistory()
	if reason != "recovered" && s.historyChanges%historyCheckpointChanges == 0 {
		s.checkpointHistory(nil)
	}
	if s.index.Mode == "events" && s.index.RecordingID == s.eventID {
		s.eventEnd = s.index.EndUTCUS // 下一个物理文件要复核与前一文件的时间关系。
	}
	return nil
}

// sortHistory 以实际录像起始时间排序，同一时间使用稳定标识。
// 文件 mtime、模式和告警重要性都不会改变用户要求的最早淘汰顺序。
func (s *Store) sortHistory() {
	// 时间戳相同使用稳定 ID 打破平局，重启后恢复能得到相同淘汰顺序。
	// 校时回退会真实产生重叠区间，不能改用 mtime 假装时间连续。
	sort.Slice(s.history, func(i, j int) bool {
		if s.history[i].start == s.history[j].start {
			return s.history[i].id < s.history[j].id
		}
		return s.history[i].start < s.history[j].start
	})
}

// ensureSpace 在追加分片前循环回收最早已完成片段。
// 当前写入文件不在 history 中，不会被删除以伪造足够空间。
func (s *Store) ensureSpace(additional uint64) error {
	// 每删一片都重新查询实际可用簇，不能仅凭逻辑大小假定空间已回收。
	// 配额、可用空间预留和片段数量是三个独立条件，全部满足才可追加。
	// 没有可删历史时停止录制并报错，不能删除正在写入的文件。
	for {
		_, available, err := s.dir.Capacity()
		if err != nil {
			return err
		}
		// 活动文件计入已追加媒体以及最坏索引大小，即使索引尚未发布也占预算。
		// 历史 used 不含当前文件，避免同一媒体在两个集合重复计费。
		current := uint64(0)
		if s.file != nil {
			current = s.index.Bytes + MaxIndexBytes
		}
		if s.used+current+additional <= s.quota && available >= s.options.ReserveBytes+additional && len(s.history) < s.options.MaxSegments {
			return nil
		}
		// 此错误可由低配额、其他文件占满或预留不足触发，不能无限等待。
		// 外层释放录像引用并退避，直播消费者不会在此磁盘循环中等待。
		if len(s.history) == 0 {
			return errors.New("recording space cannot be reclaimed within quota/reserve")
		}
		// 候选集合只由已验证索引建立，并已按 UTC 从早到晚排序。
		// 不扫描用户目录猜测可删文件，也不按扩展名批量删除全部 mp4。
		oldest := s.history[0]
		// 快照只是寻址线索。循环回收前用正式索引复核待删除的完整文件归属。
		if oldest.indexStamp.Size != 0 {
			index, e := readIndex(s.dir, oldest.id)
			if e != nil || !index.Complete || index.RecordingID != oldest.logical || index.StartUTCUS != oldest.start {
				return errors.New("oldest recording no longer matches its catalog entry")
			}
		}
		// 两种模式共用实际录像时间排序。活动事件内已完成的最旧文件也可释放视频，
		// 只暂存其已校验的索引，供整个窗口结束时上报完整检测和真实剩余覆盖。
		retiring := oldest.event != nil && oldest.logical == s.eventID
		var metadataBytes uint64
		if retiring {
			metadataBytes, err = s.retireEventPart(oldest)
		} else {
			err = s.dir.Rename(oldest.id+".idx", oldest.id+".deleting", false)
		}
		if err != nil {
			return fmt.Errorf("mark oldest recording for deletion: %w", err)
		}
		// 墓碑目录项先持久化再删媒体，查询者从此不再列出该片。
		// 中途断电后恢复沿同一事务继续，不把只删媒体未删索引留给回看。
		if err = s.dir.Sync(); err != nil {
			return err
		}
		if retiring {
			err = s.removeRetiredMedia(oldest.id)
		} else {
			err = s.removeTombstone(oldest.id)
		}
		if err != nil {
			return err
		}
		slog.Info("oldest recording recycled", "recording_id", oldest.id)
		// 实际删除事务完成才更新内存计费，失败时保留旧摘要并终止本次尝试。
		// 下次启动从磁盘事务重建历史，不能依赖故障前的内存继续运行。
		s.catalog.forgetPath(s.dir.Identity(), oldest.logical, oldest.id)
		s.history[0] = closedClip{} // 释放旧摘要引用，内存占用随可见历史缩减。
		s.history = s.history[1:]
		s.used -= oldest.bytes - metadataBytes
		s.historyChanges++
	}
}

// removeTombstone 仅完成已验证标识的删除事务，容忍崩溃前已删去其中一项。
// 索引与媒体一并退出，后续回看不会保留悬空文件条目。
func (s *Store) removeTombstone(id string) error {
	if !recordID.MatchString(id) {
		return errors.New("invalid recording deletion identity")
	}
	// 墓碑只授权删除最终媒体及自身，活动 partial 永不在此操作集合。
	// ENOENT 可表示崩溃前已完成该步；其他错误必须中断继续录制。
	// 名称验证在任何删除前进行，调用者无法传入路径组件。
	// 墓碑删除属于已确认的旧片回收；缺失对象不必再次制造失败。
	// 每项仍只调用 Remove 单个受管叶子，错误链不改变删除范围。
	for _, suffix := range []string{".mp4", ".jpg", ".sent.tmp"} {
		if err := s.dir.Remove(id + suffix); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	// 已完成封面平时不参与轮询；离开保留集合时重新检查孤儿状态。
	s.catalog.covers.touch(s.dir.Identity(), id)
	pending, e := s.dir.Open(id+".event", false)
	if e == nil {
		_ = pending.Close()
	} else if errors.Is(e, os.ErrNotExist) {
		if e = s.dir.Remove(id + ".sent"); e != nil && !errors.Is(e, os.ErrNotExist) {
			return e
		}
	} else {
		return e
	}
	// 所有实际对象清理后才撤销墓碑。崩溃时恢复仍能识别未完成事务。
	if err := s.dir.Sync(); err != nil {
		return err
	}
	if err := s.dir.Remove(id + ".deleting"); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return s.dir.Sync()
}

// Close 按顺序完成当前文件、释放排他锁及固定目录。
// 即使提交失败也关闭句柄，保留磁盘上的恢复证据。
func (s *Store) Close() error {
	// 正常收口会发布当前文件；失败对象必须跳过 Finish 以保护提交边界。
	// 无论文件提交是否成功，都按媒体、锁、目录的顺序释放本对象资源。
	// 关闭失败保留首个错误，不能用后续成功掩盖先前的 I/O 问题。
	var err error
	if !s.failed {
		if s.eventID != "" {
			err = s.EndEvent("stop")
		} else {
			err = s.Finish("stop")
		}
	}
	if err == nil && !s.failed {
		s.checkpointHistory(nil)
	}
	if s.file != nil {
		if e := s.file.Close(); err == nil {
			err = e
		}
		s.file = nil
	}
	// 先关闭当前媒体，避免释放 flock 后另一进程接管时旧句柄仍可能追加。
	// 目录最后关闭，所有前面的清理操作都继续使用同一固定挂载。
	// 锁在媒体句柄之后释放，使另一个进程不能在前一个仍修改文件时恢复。
	// 最后关闭根描述符，保持所有已借出的子对象先归还的顺序。
	s.catalog.releaseWriter(s.dir.Identity())
	if e := s.lock.Close(); err == nil {
		err = e
	}
	if e := s.dir.Close(); err == nil {
		err = e
	}
	return err
}

// readIndex 从固定根目录读取一个已发布快照，不跟随外部路径。
func readIndex(dir directory, id string) (Index, error) {
	// 文件标识由上层验证，底层仍只接受安全叶子名称且不跟随链接。
	// decodeIndex 对字节、版本、偏移和时间范围同时校验，不信任 JSON 外形。
	// 返回值是独立的内存快照，不借用文件映射或仍打开的句柄。
	file, err := dir.Open(id+".idx", false)
	if err != nil {
		return Index{}, err
	}
	defer file.Close()
	return decodeIndex(file, id)
}

// recover 核对全部本应用索引，恢复最后已提交分片并完成删除事务。
// 扫描及目录规模都有上限，损坏或未知文件保留并明确报错。
func (s *Store) recover() error {
	// 恢复在排他锁内执行，其他录像写入器不能同时移动这些名称。
	// 先收集有界索引名称，避免修改目录流时漏掉已经提交的文件。
	// 读取完整分片表后仅保留清理摘要，启动内存不随媒体总大小增长。
	// 恢复先完成受管物理文件的截尾与改名，随后才汇总中断的逻辑事件。
	active, trigger, err := readActiveTrigger(s.dir)
	if err != nil {
		return err
	}
	s.eventID, s.trigger = active, trigger
	started := time.Now()
	stamps, canReuse := s.dir.(historyStampSource)
	var cached map[string]closedClip
	if canReuse {
		cached = loadHistorySnapshot(s.options.recoveryContext, s.dir, s.options.MaxSegments+16)
	}
	reused := 0
	reported := make(map[string]bool)
	if err = s.recoverRetired(); err != nil {
		return err
	}
	names := make([]string, 0)
	if err := s.dir.Names(func(name string) error {
		if err := s.recoveryCanceled(); err != nil {
			return err
		}
		if len(cached) > 0 {
			id := strings.TrimSuffix(strings.TrimSuffix(name, ".sent"), ".event")
			if id != name && cached[id].reports {
				reported[id] = true
			}
		}
		if strings.HasSuffix(name, ".idx") || strings.HasSuffix(name, ".deleting") {
			// 名称集合只是当前受管目录的一次有界快照，不是可删除文件的授权。
			// 正式索引内容稍后还要经过 ID、版本、范围和摘要验证。
			names = append(names, name)
			if len(names) > s.options.MaxSegments+16 {
				return errors.New("recording catalog exceeds configured bound")
			}
		}
		return nil
	}); err != nil {
		return err
	}
	// 先建立索引身份集合，未索引 partial 的处理不能误伤已有持久快照。
	// 墓碑也占有原 ID，防止未完成删除事务被当成全新空文件处理。
	// 集合同时涵盖正常索引和删除墓碑，避免把事务中对象当成孤立新片。
	// 所有权仍是这个 Store 的目录锁，没有跨服务共享可变恢复状态。
	indexed := make(map[string]bool, len(names))
	// 正式索引和墓碑分别处理，普通无关扩展名不参与恢复或循环覆盖。
	// 每个对象都需要严格身份验证；未知名称不产生可删除的授权。
	for _, name := range names {
		if err := s.recoveryCanceled(); err != nil {
			return err
		}
		id := strings.TrimSuffix(strings.TrimSuffix(name, ".idx"), ".deleting")
		indexed[id] = true
	}
	// 恢复扫描期间没有新外部输入参与文件名拼接，仍只处理严格受管 ID。
	// 固定目录描述符约束真实挂载，卡消失不会自动改写同名 NAND 路径。
	// 无法证明内容为空的孤立文件最多保留十六代，超限明确要求修复。
	// 用集合计数以适应遍历中 rename 后同一个文件被再次看到的情况。
	// 预算限制隔离区增长，不用自动删除未知媒体换取继续运行。
	// 孤立对象按身份而非目录遍历次数计数，避免 rename 后重复计入。
	// 到达保留预算时失败保留证据，不通过删除媒体维持表面健康。
	orphanIDs := make(map[string]bool)
	markOrphan := func(id string) error {
		orphanIDs[id] = true
		if len(orphanIDs) > 16 {
			return errors.New("recording orphan retention exceeds bound")
		}
		return nil
	}
	// 临时索引不构成提交证据；清理只接受严格受管 ID 的 idx.tmp。
	// partial 无正式索引时仅有初始化数据可确认安全删除。
	// 包含媒体的未知数据必须保留，不能把“临时”后缀当成丢弃授权。
	if err := s.dir.Names(func(name string) error {
		if err := s.recoveryCanceled(); err != nil {
			return err
		}
		id := strings.TrimSuffix(name, ".orphan")
		if strings.HasSuffix(name, ".orphan") && recordID.MatchString(id) {
			if err := markOrphan(id); err != nil {
				return err
			}
		}
		if strings.HasSuffix(name, ".idx.tmp") && recordID.MatchString(strings.TrimSuffix(name, ".idx.tmp")) {
			return s.dir.Remove(name)
		}
		if !strings.HasSuffix(name, ".partial") {
			return nil
		}
		id = strings.TrimSuffix(name, ".partial")
		if !recordID.MatchString(id) || indexed[id] {
			return nil
		}
		// 未索引对象先只读检查，不因为文件后缀为 partial 就立即截断。
		// 打开失败的原始错误身份保留，由调用者决定故障而不是猜测数据为空。
		file, err := s.dir.Open(name, false)
		if err != nil {
			return err
		}
		// 索引 Bytes 是已承诺前缀，媒体更短说明持久内容不一致。
		// 遇到这种情况保留证据并停止，不通过降低索引长度来掩盖损坏。
		// 以打开后的文件属性核对长度，不能只信任此前的目录项或索引数字。
		// 已提交范围比媒体长时立即保留原件报错，不缩减承诺边界。
		stat, err := file.Stat()
		if err != nil {
			file.Close()
			return err
		}
		if stat.Size() == 0 {
			file.Close()
			return s.dir.Remove(name)
		}
		// 未索引文件大于初始化预算可能含真实录像，直接停止并保留。
		// 小文件读入也有独立上限，不能因为 stat 返回小值就无限读取。
		if stat.Size() > 65536 {
			file.Close()
			return errors.New("unindexed recording may contain footage; retained for repair")
		}
		data, err := io.ReadAll(io.LimitReader(file, 65537))
		file.Close()
		if err != nil {
			return err
		}
		// 只有结构能证明未包含媒体样本时才清理，单看文件较小不足以判断。
		// 文件已经关闭，因此清理不会留下持有旧簇的本进程句柄。
		if initializationOnly(data) {
			return s.dir.Remove(name)
		}
		// 无法证明只有初始化数据时隔离保留，绝不按“临时文件”误删录像。
		if err := markOrphan(id); err != nil {
			return err
		}
		return s.dir.Rename(name, id+".orphan", false)
	}); err != nil {
		return err
	}
	for _, name := range names {
		if err := s.recoveryCanceled(); err != nil {
			return err
		}
		id := strings.TrimSuffix(strings.TrimSuffix(name, ".idx"), ".deleting")
		if !recordID.MatchString(id) {
			continue
		}
		// 墓碑内容必须是合法 complete 索引才可继续删除最终媒体。
		// 伪造空文件或损坏 JSON 不能凭后缀触发删除。
		// 恢复删除后不把该片加入历史，查询范围也不会再包含它。
		// 先处理上次已持久进入删除事务的对象，再登记普通历史。
		// 读取墓碑失败不能退回对同名媒体做任意删除。
		if strings.HasSuffix(name, ".deleting") {
			file, err := s.dir.Open(name, false)
			if err != nil {
				return err
			}
			index, err := decodeIndex(file, id)
			file.Close()
			if err != nil || !index.Complete {
				return errors.New("invalid recording deletion tombstone")
			}
			if err = s.removeTombstone(id); err != nil {
				return err
			}
			continue
		}
		// 已完成且文件元数据吻合的摘要可以复用。丢失了发件箱证据时仍从正式索引恢复。
		if clip, ok := cached[id]; ok && (!clip.reports || reported[id]) && clip.stillPublished(stamps) {
			s.history = append(s.history, clip)
			s.used += clip.bytes
			reused++
			continue
		}
		// 当前 .idx 是唯一可见提交事实，临时索引与媒体未提交尾部不参与恢复范围。
		// readIndex 包含边界和版本检查，不使用文件 mtime 推断完整性。
		index, err := readIndex(s.dir, id)
		if err != nil {
			return err
		}
		// 先找最终名称，再兼容已提交而尚未改名的 partial。
		// 两者都不存在时索引已无媒体，移除悬空目录条目而不伪造覆盖。
		// 权限、挂载或其他错误不能被当成文件已删除。
		// Directory.Open 会包装系统错误，必须沿错误链识别 ENOENT。
		// os.IsNotExist 不展开任意 fmt 包装，会让正常 partial 恢复被误判为硬故障。
		file, err := s.dir.Open(id+".mp4", false)
		// 最终名与 partial 各只尝试一次，不扫描其他文件冒充同一业务身份。
		// 仅 ENOENT 触发备用名；访问被拒或介质错误仍须保留并失败。
		partial := false
		if errors.Is(err, os.ErrNotExist) {
			file, err = s.dir.Open(id+".partial", false)
			partial = true
		}
		// 媒体缺失只允许移除该 ID 的悬空索引，不产生新的录像或时间范围。
		// 下一次查询应看见覆盖缺口，而不是仍返回无法打开的文件。
		// 走到这里表示两种媒体名都确实不存在，不能用这个分支跳过损坏校验。
		// 只移除悬空索引，平台查询会呈现真实缺口，不新建空录像。
		if errors.Is(err, os.ErrNotExist) {
			if err = s.dir.Remove(id + ".idx"); err != nil {
				return err
			}
			continue
		}
		if err != nil {
			return fmt.Errorf("open indexed recording during recovery: %w", err)
		}
		stat, err := file.Stat()
		if err != nil {
			file.Close()
			return err
		}
		if uint64(stat.Size()) < index.Bytes {
			file.Close()
			return errors.New("recording shorter than committed index")
		}
		// 截尾前先验证初始化摘要和每个已索引分片的结构与摘要。
		// 未提交尾部不参与验证，恢复目标就是最后一次可证明的持久提交。
		// 已提交范围损坏则保留原文件并失败，不能为继续录制静默丢弃历史。
		// partial 可能有已同步但尚未索引的尾部，恢复只承认正式快照的前缀。
		// 无论索引 complete 标志如何，备用名成功都先校验原数据再发布最终名。
		if partial {
			// 恢复必须验证每个已索引分片的摘要，不能将 FAT 陈旧簇当作录像。
			// 校验读取受根恢复上下文约束，取消不扩大已声明的片段范围。
			// 摘要或容器不一致仍是硬故障，错误分类修复不能绕过内容验证。
			if err = verifyCommittedContext(s.options.recoveryContext, file, index); err != nil {
				file.Close()
				return err
			}
			file.Close()
			// 空索引没有任何可播放样本，初始化校验通过才允许清理这个文件对。
			// 文件名合法并不意味着内容为空，判断依据是已验证快照与媒体初始化。
			if len(index.Fragments) == 0 {
				// 已验证但没有任何片段的初始化文件对不属于可播放历史。
				// 清理的缺项按错误链识别；其他错误不转成成功或创建替代文件。
				for _, suffix := range []string{".partial", ".idx"} {
					if err = s.dir.Remove(id + suffix); err != nil && !errors.Is(err, os.ErrNotExist) {
						return err
					}
				}
				continue
			}
			// 校验使用只读句柄，确认后再以受限 Writable 取得截尾权限。
			// 只允许缩到已验证 Bytes，不扫描尾部猜测“看起来完整”的额外片段。
			// 恢复文件经正常 Finish 提交和改名，后续循环清理顺序保持一致。
			// 只读验证完成后重新取得已存在 partial 的可写句柄，不使用创建或清空选项。
			// Store 持锁保证同一目录内没有另一个写入器在两次打开间改变文件。
			writable, err := s.dir.Writable(id + ".partial")
			if err != nil {
				return err
			}
			// Bytes 已由索引校验限在单文件预算内，转 int64 不会发生上溢。
			// 只裁去未提交尾部；已提交字节和原 UTC 时间都必须保持。
			if err = writable.Truncate(int64(index.Bytes)); err != nil {
				writable.Close()
				return err
			}
			// 写句柄交给当前 Store 后沿正常 Finish 路径提交 complete 并改名。
			// 沿用原 recordingId，不把一次异常恢复上报成全新的录像身份。
			s.file = writable
			s.index = index
			if err = s.Finish("recovered"); err != nil {
				return err
			}
			continue
		}
		file.Close()
		// 最终 mp4 必须与 complete 快照精确一致，额外尾部同样表示不一致。
		// 已发布文件无需在每次启动解码整段视频；实际回放应按分片核对摘要。
		// 此阶段只登记有界摘要，绝不把所有文件内容加载到内存。
		if !index.Complete || uint64(stat.Size()) != index.Bytes {
			return errors.New("published recording/index boundary mismatch")
		}
		// 已发布历史通过目录登记后不修改内容，丢弃当前只读句柄即可。
		// 后续回放按片段再次验证，恢复登记成功不代替完整解码验收。
		// 最终文件已精确符合快照范围，重算逻辑占用只用于配额而非媒体校验。
		// 恢复顺序不一定按时间排列，全部登记后统一 sortHistory。
		// 完整历史以索引记录的起点与实际文件大小计费，恢复后重建相同顺序。
		// 不使用当前墙上时间更新旧文件，校时不会把历史变成新录像。
		if err := s.catalog.reports.save(s.dir, index); err != nil {
			return err
		}
		// 历史占用只保留有界摘要，后续查询和回放仍需重新读取正式索引。
		// 恢复不常驻保存整卡 GOP，媒体总量不会直接决定 Go 堆大小。
		data, _ := json.Marshal(index)
		size := uint64(stat.Size()) + uint64(len(data))
		s.history = append(s.history, closedClip{event: describeEventPart(index), logical: index.RecordingID,
			id: id, start: index.StartUTCUS, bytes: size, reports: len(index.Reports) > 0})
		s.used += size
	}
	s.sortHistory()
	if err = s.endEvent(s.options.recoveryContext, "recovered"); err != nil {
		return err
	}
	if cached == nil || reused != len(s.history) || reused != len(cached) {
		s.historyChanges++
	}
	logHistoryRecovery(started, reused, len(s.history))
	return nil
}

// verifyCommitted 只读取已声明且有界的初始化与分片范围。
// 摘要和容器校验通过才允许截尾恢复或向回看返回媒体。
func verifyCommitted(file *os.File, index Index) error {
	return verifyCommittedContext(nil, file, index)
}

// recoveryCanceled 使长目录恢复服从当前录像代际的退出请求。
// 完成文件仍按原有边界检查，取消只提前失败，不把未校验对象视作通过。
func (s *Store) recoveryCanceled() error {
	if s.options.recoveryContext != nil {
		return s.options.recoveryContext.Err()
	}
	return nil
}

// verifyCommittedContext 在每个有界读取前检查取消，不中断单次内核调用。
// nil 上下文用于主机同步校验；错误路径保留原始媒体和索引证据。
// 退出不能通过跳过剩余片段后返回成功来加快恢复。
func verifyCommittedContext(ctx context.Context, file *os.File, index Index) error {
	if ctx != nil && ctx.Err() != nil {
		return ctx.Err()
	}
	// 调用者已运行 Index.Validate，所有分配长度和 ReadAt 偏移都有上限。
	// 校验摘要先于第三方容器解析，避免把 FAT 陈旧簇内容当成合法录像。
	// 恢复只处理应用自己的视频及可选 AAC 轨道，不尝试修补其他格式。
	init := make([]byte, index.InitBytes)
	if _, err := file.ReadAt(init, 0); err != nil {
		return err
	}
	sum := sha256.Sum256(init)
	if hex.EncodeToString(sum[:]) != index.InitSHA256 {
		return errors.New("recording initialization checksum mismatch")
	}
	// 摘要相符仍需核对单路视频轨道和时基，防止损坏索引错误描述文件格式。
	// 轨道验证成功后才按分片表逐一读取容器，不进行整文件一次性分配。
	var decoded fmp4.Init
	if err := decoded.Unmarshal(bytes.NewReader(init)); err != nil {
		return err
	}
	expectedTracks := 1
	if index.Audio {
		expectedTracks = 2
	}
	if len(decoded.Tracks) != expectedTracks || decoded.Tracks[0].ID != 1 || decoded.Tracks[0].TimeScale != 1000000 || media.VideoCodecForKind(storedVideo(decoded.Tracks[0].Codec).kind) != effectiveVideoCodec(index.VideoCodec) {
		return errors.New("recording initialization track mismatch")
	}
	if index.Audio {
		track := decoded.Tracks[1]
		codec, ok := track.Codec.(*codecs.MPEG4Audio)
		if track.ID != 2 || track.TimeScale != 16000 || !ok || codec.Config.SampleRate != 16000 || codec.Config.Type != 2 || codec.Config.ChannelConfig != 1 {
			return errors.New("recording AAC initialization mismatch")
		}
	}
	// 每次仅分配一个受限 GOP 的容器字节，循环结束后可被回收。
	// 检查序号、轨道和 tfdt，防止合法摘要来自错误的文件顺序。
	// 容器有效不等于实际图像可解码，真实媒体仍需独立解码验收。
	for number, fragment := range index.Fragments {
		if ctx != nil && ctx.Err() != nil {
			return ctx.Err()
		}
		data := make([]byte, fragment.Length)
		if _, err := file.ReadAt(data, int64(fragment.Offset)); err != nil {
			return err
		}
		sum := sha256.Sum256(data)
		if hex.EncodeToString(sum[:]) != fragment.SHA256 {
			return errors.New("recording fragment checksum mismatch")
		}
		var parts fmp4.Parts
		tracks := expectedTracks
		if fragment.VideoOnly {
			tracks = 1 // 索引明确声明该分片只有视频，初始化仍须核对 AAC 轨。
		}
		if err := parts.Unmarshal(data); err != nil || len(parts) != 1 || parts[0].SequenceNumber != uint32(number+1) || len(parts[0].Tracks) != tracks || parts[0].Tracks[0].ID != 1 || parts[0].Tracks[0].BaseTime != fragment.StartUS {
			return errors.New("recording fragment container mismatch")
		}
		if tracks == 2 {
			track := parts[0].Tracks[1]
			lower := fragment.StartUS * 16000 / 1000000
			upper := fragment.EndUS * 16000 / 1000000
			if track.ID != 2 || len(track.Samples) == 0 || len(track.Samples) > 40 || track.BaseTime < lower || track.BaseTime > lower+1024 {
				return errors.New("recording AAC fragment timing mismatch")
			}
			end := track.BaseTime
			for _, sample := range track.Samples {
				if sample.Duration != 1024 || sample.PTSOffset != 0 || len(sample.Payload) == 0 {
					return errors.New("invalid stored AAC sample")
				}
				end += uint64(sample.Duration)
			}
			if end < upper || end > upper+1024 {
				return errors.New("recording AAC coverage mismatch")
			}
		}
		// 分片首样本必须是同步帧，才可从索引恢复点独立开始解码。
		// 样本数量必须匹配快照，防止部分容器被错误当作完整 GOP。
		samples := parts[0].Tracks[0].Samples
		if len(samples) != int(fragment.Samples) || len(samples) == 0 || samples[0].IsNonSyncSample {
			return errors.New("recording fragment sample boundary mismatch")
		}
		// 当前 Baseline 没有重排序，PTSOffset 必须为零，且每样本时长非零。
		// 总时长要与索引范围完全一致，不能把目标片长当作真实覆盖。
		var duration uint64
		for _, sample := range samples {
			if sample.PTSOffset != 0 || sample.Duration == 0 {
				return errors.New("unsupported recording sample timing")
			}
			duration += uint64(sample.Duration)
		}
		if duration != fragment.EndUS-fragment.StartUS {
			return errors.New("recording fragment duration mismatch")
		}
	}
	return nil
}

// boundedBuffer 为第三方封装器提供有限的 WriteSeeker。
// 所有 Seek/Write 均先检查上限，不能由容器长度触发任意分配。
type boundedBuffer struct {
	// data 是封装器可回写的本地内存，完成后由当前 GOP 独占。
	data []byte
	// position 采用有符号 seek 语义，写入前必须先验证为合法范围。
	position int64
	// limit 由可信固定预算设置，不接受媒体内声明的任意大数。
	limit int
}

// Write 允许封装器回填 box 大小，但任何写入都不得越过固定预算。
// 返回前复制调用者字节，第三方后续修改输入不能改变已缓存结果。
func (b *boundedBuffer) Write(data []byte) (int, error) {
	if b.position < 0 || b.position > int64(b.limit) || len(data) > b.limit-int(b.position) {
		return 0, errors.New("MP4 buffer budget exhausted")
	}
	// position 已在上面限制为可转 int 的范围，先检查再加法以免溢出。
	// 向前 seek 形成的空洞只在预算内补零，不按外部长度无限扩容。
	end := int(b.position) + len(data)
	if end > len(b.data) {
		// 缓冲只增长，从未写入的已分配空间本身为零，不需要临时零切片。
		if end <= cap(b.data) {
			b.data = b.data[:end]
		} else {
			b.data = append(b.data, make([]byte, end-len(b.data))...)
		}
	}
	copy(b.data[int(b.position):end], data)
	b.position = int64(end)
	return len(data), nil
}

// Seek 仅接受标准三个起点，负偏移也必须落在零到预算之间。
// 当前位置允许超过已写末尾以支持正常 box 回填，但不允许超出容量限制。
func (b *boundedBuffer) Seek(offset int64, whence int) (int64, error) {
	var base int64
	switch whence {
	case io.SeekStart:
	case io.SeekCurrent:
		base = b.position
	case io.SeekEnd:
		base = int64(len(b.data))
	default:
		return 0, errors.New("invalid MP4 seek")
	}
	// 先限制 offset 相对当前基点的合法范围，再做加法，防止有符号溢出。
	// 失败不改变 position，封装器不能在错误后得到越界游标。
	if offset < -base || offset > int64(b.limit)-base {
		return 0, errors.New("MP4 seek outside buffer")
	}
	b.position = base + offset
	return b.position, nil
}

// initializationOnly 只认可完整的 ftyp+moov，任何媒体 box 都不属于空启动文件。
// 无索引尾部超过初始化预算或含有分片时必须保留，不能自动删除。
func initializationOnly(data []byte) bool {
	// 此判定比“长度很小”更严格：顶层恰好 ftyp 后接 moov 且无其他字节。
	// 拒绝扩展长度或零长度 box，应用自己的初始化封装不会生成这些形式。
	// 通过顶层检查后仍需标准解析器确认初始化结构，不凭四字节类型猜测。
	count := 0
	for position := 0; position < len(data); {
		if len(data)-position < 8 {
			return false
		}
		size := int(binary.BigEndian.Uint32(data[position : position+4]))
		if size < 8 || size > len(data)-position {
			return false
		}
		kind := string(data[position+4 : position+8])
		if count == 0 && kind != "ftyp" || count == 1 && kind != "moov" || count > 1 {
			return false
		}
		position += size
		count++
	}
	// 顶层恰好两个 box 是必要条件，附带 padding 或未知数据也不自动丢弃。
	// 保守拒绝可能保留少量孤立文件，但避免误删任何无法确认的媒体。
	if count != 2 {
		return false
	}
	var init fmp4.Init
	return init.Unmarshal(bytes.NewReader(data)) == nil
}

// rotationDue 只查询当前单写者持有的状态，所有调用者使用相同的轮转条件。
// 字节配额依赖实际 GOP 大小，在 writeAV 封装前另行核对。
func (s *Store) rotationDue(pts uint64) bool {
	return s.file != nil && (pts < s.index.CaptureStartUS || pts-s.index.CaptureStartUS >= uint64(s.options.SegmentSeconds)*1000000 ||
		len(s.index.Fragments) >= MaxParts || len(s.index.Marks) >= 96)
}

// BeginGOP 在首个真实 IDR 已解析后创建初始化快照，并按时间轮转旧段。
// 提前生成身份使抓图发生在录像段内部，不能结束后拿下一段画面冒充。
func (s *Store) BeginGOP(init []byte, start uint64, utc int64) (result error) {
	defer func() {
		if result != nil {
			s.failed = true
		}
	}()
	if s.failed {
		return errors.New("recording writer requires recovery")
	}
	if s.options.Mode == "events" && s.eventID == "" {
		return errors.New("recording event has not started")
	}
	if s.rotationDue(start) {
		if err := s.Finish("split"); err != nil {
			return err
		}
	}
	if s.file != nil {
		return nil
	}
	if err := s.ensureSpace(MaxGOPBytes + MaxIndexBytes + 65536); err != nil {
		return err
	}
	return s.begin(init, utc, start)
}
