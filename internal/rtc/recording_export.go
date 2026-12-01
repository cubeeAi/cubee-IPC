package rtc

import (
	"context"
	"errors"
	"io"
	"strconv"
	"sync"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/livekit/protocol/livekit"
	"github.com/livekit/protocol/logger"
	lksdk "github.com/livekit/server-sdk-go/v2"
)

// 控制正文由共享 IPC 信封定义，文件块预算另外约束。
// 额度、开流准备和会话握手各自限时，某阶段的进度不能延长另一阶段的等待。
// 退房等待只服务已经提交的终态和缓存回执，文件在进入等待前已归还。
const (
	exportControlTopic = "cubee.ipc.recording.export.v1" // 标准信封使用独立的导出主题。
	exportFileTopic    = "recording.export.file"         // 保持 LiveKit 标准 MP4 流主题。
	exportMaxWindow    = 128 * 1024                      // 浏览器可让设备保持的最大未回授字节。
	exportChunkSize    = 12 * 1024                       // 保留可靠包协议头空间。
	exportOpenTimeout  = 30 * time.Second                // 单段开流前的本地索引与文件核验预算。
	exportWriteTimeout = 18 * time.Second                // 发送时等待新增写入额度。
	// 最后一批写入和浏览器本地完成各可能占用一个 30 秒空闲窗口，保存请求另有 5 秒预算。
	// 从正常结束并归还文件后起算，仍受整个会话有效期约束。
	exportSaveTimeout  = 65 * time.Second
	exportDrainTimeout = 15 * time.Second // 最后一条事实或回执的有界交付时间。
	exportReadyTimeout = 60 * time.Second // 浏览器入房与清单确认的设备侧等待时间。
)

// RecordingExportSettings 只由可信建会命令提供。Receiver 是实际的 LiveKit 目标身份。
// Device、Storage 和 Volume 都来自可信 MQTT 命令及本机匹配结果。
// ManifestHash 承诺已经授权的完整清单，进入房间不代表可以绕过它直接请求文件。
// Credentials.SessionID 也用于文件流头，确保设备和浏览器使用相同的会话关联。
type RecordingExportSettings struct {
	Credentials                       cubee.SessionCredentials // 仅持有本次会话的设备入房凭据。
	Receiver, Device, Storage, Volume string                   // 浏览器身份、本机设备和具体授权卡卷。
	ItemCount                         int                      // 建会冻结的清单长度。
	ManifestHash                      string                   // Core 提交的完整授权范围摘要。
}

// RecordingExportItem 是已与 Core 授权摘要核对的单段业务范围。文件路径由本地索引查找。
// Start 和 End 是原始录像的业务时间，不参与 RTP 或传输计时。
// Revision 由录像索引校验。旧的 Core 列表无法保证这段录像仍能读取。
// 装载记录中的逻辑 ID 不是本地路径，RTC 不负责解释文件名。
type RecordingExportItem struct {
	ID       string    // 本地目录负责解析的逻辑录像身份。
	Start    time.Time // 已授权时间窗口的包含边界。
	End      time.Time // 已授权时间窗口的排除边界。
	Revision uint64    // 由录像目录确认仍适用的可用范围版本。
}

// RecordingExportSource 由单个文件工作者独占。Size 在开流前冻结，Check 复核结束时的卡卷与文件。
// 文件工作者先校验精确长度再向浏览器声明大小。后续块不得越界。
// 读到最后一块后仍可能出现覆盖或换卡，Check 成功才允许结束标记。
// 源文件关闭完成之后，控制工作者才可结算本段保存并启动下一段。
type RecordingExportSource interface {
	io.ReadCloser
	Size() uint64
	Check() error
}

// exportOpen 按本地挂载和剩余预算打开一段，失败只返回对端可识别的结果码。
// 回调不得接受任意目标路径。错误字符串只使用合同内枚举，可安全传给对端。
// 成功返回的 ReadCloser 由调用者关闭，失败由提供者释放尚未交接的资源。
type exportOpen func(context.Context, RecordingExportItem, uint64) (RecordingExportSource, string)

// SendRecordingExport 管理一个专用数据房间。入房回调只确认接收器就绪。
// SDK 回调仅校验实际身份并复制有界控制包，发送顺序和资源收口由会话工作者负责。
func SendRecordingExport(ctx context.Context, settings RecordingExportSettings, joined func(context.Context), open exportOpen) error {
	if err := ValidateCredentials(settings.Credentials); err != nil {
		return err
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	// 共用现有 SDK 的信令配置和日志策略，入房地址仍由已校验的命令限定。
	// 房间取消关闭两个工作者关联的上下文，避免剩余窗口继续发送旧会话数据。
	quietSDK.Do(func() { lksdk.SetLogger(logger.GetDiscardLogger()); configureSignalDialer() })
	// 整个房间共享一个可取消的父状态，单文件工作只拥有从它派生的上下文。
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	// 队列按控制报文大小预先限制，最多持有 32 份 SDK 载荷副本。
	// 收件速率超过处理能力时，由工作者上报 BUSY 后收口，SDK 回调不会等待磁盘。
	// 额度控制限制文件发送，独立控制队列不受文件内容大小影响。
	input := make(chan []byte, 32)
	overflow := make(chan struct{}, 1)
	// 接收器在 Join 前注册，浏览器先入房也不会丢掉首个合法准备请求。
	cb := lksdk.NewRoomCallback()
	// SDK 可能把控制包交付给房间的多个数据回调。这里只处理期望类型和实际主题。
	// 在复制报文之前先匹配授权接收者，避免无关参与者消耗工作队列。
	cb.OnDataPacket = func(data lksdk.DataPacket, params lksdk.DataReceiveParams) {
		// 标准文件包和其它协议包不进入导出请求队列。
		packet, ok := data.(*lksdk.UserDataPacket)
		if !ok || ctx.Err() != nil || packet.Topic != exportControlTopic ||
			len(packet.Payload) == 0 || len(packet.Payload) > audio.MaxPacket {
			return
		}
		// 只使用 SDK 的身份。若 SDK 同时交付参与者对象和身份，二者须一致。
		sender := params.SenderIdentity
		if params.Sender != nil {
			actual := params.Sender.Identity()
			if sender != "" && sender != actual {
				return
			}
			sender = actual
		}
		if sender != settings.Receiver {
			return
		}
		// SDK 的缓冲区只在回调期间有效，入队数据必须归工作者所有。
		// 溢出合并为一个信号，防止事件堆积并保证回调可立即返回。
		select {
		case input <- append([]byte(nil), packet.Payload...):
		default:
			select {
			case overflow <- struct{}{}:
			default:
			}
		}
	}
	// 只有被授权的查看者离开才使文件保存确认不再可得。
	// 连接恢复必须新建会话，暂时重连也不继续依赖旧窗口和控制序号。
	cb.OnParticipantDisconnected = func(participant *lksdk.RemoteParticipant) {
		if participant.Identity() == settings.Receiver {
			cancel()
		}
	}
	// 任何重新协商的数据通道都不继承原授权会话的确认缓存。
	cb.OnDisconnected, cb.OnReconnecting = cancel, cancel
	// 专房不注册音视频轨道，导出与观看、对讲的资源管理独立。
	room := lksdk.NewRoom(cb)
	// 正常结束和取消竞争时只调用一次 SDK 退房，避免重入连接清理。
	// 连接前采用 SDK 的独立连接预算。会话已结束仍须归还刚成功建立的房间。
	var closeOnce sync.Once
	disconnect := func() { closeOnce.Do(room.Disconnect) }
	defer disconnect()
	credentials := settings.Credentials
	if err := room.JoinWithToken(credentials.LiveKitURL, credentials.Token, lksdk.WithAutoSubscribe(false),
		lksdk.WithConnectTimeout(10*time.Second), lksdk.WithRetransmitBufferSize(128)); err != nil {
		// 避免 SDK 返回的鉴权文本含有完整连接请求。
		return errors.New("recording export authenticated join failed")
	}
	// 安装断线清理后再报告就绪，确保运行期发布无法拖住房间退出。
	stop := context.AfterFunc(ctx, disconnect)
	defer stop()
	if err := ctx.Err(); err != nil {
		return err
	}
	// SDK 返回身份作为房间事实，再和可信命令比对。
	if room.Name() != credentials.Room || room.LocalParticipant.Identity() != credentials.Identity {
		return errors.New("recording export room identity mismatch")
	}
	// 再次核对 SDK 的真实房间及本地身份后，主循环才可结算 MQTT 启动。
	// 端侧控制的 ACK、进度与文件不经 MQTT 或 Core 转发。
	sender := exportSender{participant: room.LocalParticipant, destination: []string{settings.Receiver}}
	// 主控收到此事件才对 MQTT 回 DONE；文件结果留在工作者里。
	joined(ctx)
	session := exportSession{settings: settings, open: open, send: sender.control, publish: sender.publish,
		replies: make(map[string]exportReply)}
	return session.run(ctx, input, overflow)
}

// exportSender 提供真实 SDK 发布入口。可靠包的序列由 SDK 分配，所有发送只定向给同一浏览器。
// destination 固定为一个精确身份，每个包复用相同目标。
// 两个工作者可分别发送文件和控制，底层可靠包序号由 SDK 串行分配。
type exportSender struct {
	participant *lksdk.LocalParticipant // 只在房间已经验证身份后使用。
	destination []string                // 所有控制及文件包唯一允许的远端身份。
}

// control 承载标准 ACK 和设备事实，与文件块使用同一可靠通道。
// 业务结果只有交付给对端解析才生效，SDK 发布成功只表示交给数据通道。
// 控制线程使用同一 API 发送清单 ACK 和保存 ACK，再启动后续文件工作者。
func (s exportSender) control(ctx context.Context, body []byte) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	// 内层 topic 也写入 SDK 发布参数，浏览器必须同时校验这两个值。
	return s.participant.PublishDataPacket(lksdk.UserData(body), lksdk.WithDataPublishReliable(true),
		lksdk.WithDataPublishTopic(exportControlTopic), lksdk.WithDataPublishDestination(s.destination))
}

// exportPacket 通过 SDK 发布标准 Header、Chunk 与 Trailer。
// 固定 SDK 的高层 StreamBytes 可能在断线时等待缓冲，此处逐块检查发送结果，由应用窗口界定待发量。
type exportPacket livekit.DataPacket

// ToProto 让 SDK 负责可靠序列、序列化和定向路由。
func (p *exportPacket) ToProto() *livekit.DataPacket { return (*livekit.DataPacket)(p) }

// publish 是文件工作者的有界单块入口。会话取消后不提交新块。
func (s exportSender) publish(ctx context.Context, packet *livekit.DataPacket) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	// 文件头、块和 Trailer 都使用同一个可靠发送序列。
	return s.participant.PublishDataPacket((*exportPacket)(packet), lksdk.WithDataPublishReliable(true),
		lksdk.WithDataPublishDestination(s.destination))
}

// exportTransfer 关联一个流与当前清单序号。文件工作者维护已发字节，控制工作者应用累计写入确认。
// item 和 id 创建后保持不变，用于拒绝前一段的迟到回授或保存请求。
// done 由该文件工作者写一次，控制工作者据此区分取消后仍需等待或已释放。
// changed 仅用于唤醒额度等待，允许合并多条 credit，真实数值在锁内读取。
// sent 表示已经交给 SDK 的字节和正在提交的一个块，written 来自实际浏览器回授。
// trailer 表示已开始发送结束标记，不能代替文件工作者退出结果。
type exportTransfer struct {
	item    int                // 清单中从 1 开始的当前序号。
	id      string             // 独立文件流身份，随会话变化。
	cancel  context.CancelFunc // 取消当前打开、读取和流控等待。
	done    chan string        // 文件归还完成的一次性结果通知。
	changed chan struct{}      // 有新增额度时合并唤醒文件工作者。
	mu      sync.Mutex         // 保护跨工作者的字节计数和尾部提交。
	size    uint64             // 流头声明的精确大小，开流后不变。
	sent    uint64             // 包括当前正在提交给 SDK 的单个块。
	written uint64             // 浏览器真实回授的累计成功写入量。
	trailer bool               // 正常结束标记已开始交付 SDK。
}

// credit 应用真实已发范围内的新累计值，返回是否有增量及是否越过发送边界。
func (f *exportTransfer) credit(written uint64) (bool, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	// 预留范围只包含当前正在提交的块。更大的值会造成窗口放大，应终止会话。
	// 旧包或重复确认保持现状，不唤醒等待，也不刷新阶段超时。
	if written > f.sent {
		return false, false
	}
	if written <= f.written {
		return false, true
	}
	f.written = written
	select {
	case f.changed <- struct{}{}:
	default:
	}
	return true, true
}

// snapshot 让会话读取精确大小、实际写入量和是否已开始提交正常流结束标记。
func (f *exportTransfer) snapshot() (uint64, uint64, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.size, f.written, f.trailer
}

// available 在窗口耗尽时等待真正新增的写入量。重复回授不会推迟同一次等待的截止时间。
func (f *exportTransfer) available(ctx context.Context, window, remaining uint64) (int, error) {
	// 只在确实没有可用字节时创建计时器，正常读块不会增加计时器开销。
	// 多次唤醒可能来自被合并的额度，等待仍使用同一个绝对截止时间。
	var timeout <-chan time.Time
	for {
		if err := ctx.Err(); err != nil {
			return 0, err
		}
		f.mu.Lock()
		limit, sent := f.written+window, f.sent
		f.mu.Unlock()
		if limit > sent {
			return int(min(limit-sent, remaining, exportChunkSize)), nil
		}
		if timeout == nil {
			timer := time.NewTimer(exportWriteTimeout)
			defer timer.Stop()
			timeout = timer.C
		}
		select {
		case <-ctx.Done():
			return 0, ctx.Err()
		case <-timeout:
			return 0, context.DeadlineExceeded
		case <-f.changed:
		}
	}
}

// sendExportFile 读取并发送单个文件，返回可上报的失败码。退出前必须归还本地读取者。
// 打开阶段单独限时，打开成功后读取者继续使用同一个可取消上下文。
func sendExportFile(ctx context.Context, f *exportTransfer, settings RecordingExportSettings, item RecordingExportItem,
	limit, window uint64, open exportOpen, publish func(context.Context, *livekit.DataPacket) error) (code string) {
	// 源读取器在整个生命周期引用同一个上下文，不能在打开成功时直接取消。
	// 开流准备计时仅跨越 open 调用。后续卡卷复核、等待额度和读块由文件上下文负责。
	timer := time.AfterFunc(exportOpenTimeout, f.cancel)
	// open 可以读取索引，但这里只在已通过整份 manifest 验证后调用。
	source, reason := open(ctx, item, limit)
	prepared := timer.Stop()
	// 只要已经取得所有权，即使准备时限刚到也必须归还源。
	// 关闭失败不能结算为成功，即使正常 Trailer 已准备发送。
	if source != nil {
		defer func() {
			if err := source.Close(); code == "" && err != nil {
				code = "MEDIA_ERROR"
			}
		}()
	}
	// Stop 返回 false 意味着准备预算已经耗尽，不使用竞争返回的文件。
	// 若取消由会话发起，控制工作者会先等待归还句柄，然后按取消语义结算。
	if !prepared {
		return "TIMEOUT"
	}
	if reason != "" {
		return reason
	}
	if source == nil {
		return "INTERNAL_ERROR"
	}
	size := source.Size()
	// 设备以源文件实际大小确认预算，Web C 给出的窗口不是授权字节预算。
	if size == 0 || size > limit {
		return "TOO_LARGE"
	}
	// 先发布精确长度到共享状态，浏览器收到流头后很快就可能开始回授。
	// 持锁期间只修改计数，SDK 发布和磁盘读取必须在锁外。
	f.mu.Lock()
	f.size = size
	f.mu.Unlock()
	header := &livekit.DataStream_Header{StreamId: f.id, Topic: exportFileTopic, MimeType: "video/mp4",
		Timestamp: time.Now().UnixMilli(), TotalLength: &size,
		Attributes: map[string]string{"sessionId": settings.Credentials.SessionID, "deviceId": settings.Device,
			"item": strconv.Itoa(f.item), "recordingId": item.ID},
		ContentHeader: &livekit.DataStream_Header_ByteHeader{ByteHeader: &livekit.DataStream_ByteHeader{Name: item.ID + ".mp4"}}}
	if err := publish(ctx, &livekit.DataPacket{Value: &livekit.DataPacket_StreamHeader{StreamHeader: header}}); err != nil {
		return "MEDIA_ERROR"
	}
	// 单次最多读取一个分块，等到窗口允许才填充，文件不会整体进入内存。
	// 每份流从块序号 0 开始，与同会话其它文件的序号相互独立。
	data := make([]byte, exportChunkSize)
	for remaining, sequence := size, uint64(0); remaining > 0; sequence++ {
		n, err := f.available(ctx, window, remaining)
		if errors.Is(err, context.DeadlineExceeded) {
			return "TIMEOUT"
		}
		if err != nil {
			return "MEDIA_ERROR"
		}
		// 精确长度是开流前的事实，读取不足或超限都不能按正常 EOF 结算。
		// 仅在读取错误时再次复核源身份，用来源不可用区分当前卷或文件的变化。
		if _, err := io.ReadFull(source, data[:n]); err != nil {
			if source.Check() != nil {
				return "SOURCE_UNAVAILABLE"
			}
			return "MEDIA_ERROR"
		}
		// 先登记在途块，SDK 返回前到达的累计回授也能通过比较。
		// 更新计数不持有 SDK 锁，取消可以在两个工作者间独立传播。
		f.mu.Lock()
		f.sent += uint64(n)
		f.mu.Unlock()
		chunk := &livekit.DataStream_Chunk{StreamId: f.id, ChunkIndex: sequence, Content: data[:n]}
		if err := publish(ctx, &livekit.DataPacket{Value: &livekit.DataPacket_StreamChunk{StreamChunk: chunk}}); err != nil {
			return "MEDIA_ERROR"
		}
		remaining -= uint64(n)
	}
	// 全部媒体已提交也可能被循环覆盖。结束流之前对冻结的源做最后复核。
	// 如果复核失败，控制通道报告实际错误，浏览器不会收到正常的 Trailer。
	if source.Check() != nil {
		return "SOURCE_UNAVAILABLE"
	}
	// 回执可以与 Trailer 的 SDK 调用同时到达。会话仍须等此函数成功退出才结算保存。
	f.mu.Lock()
	f.trailer = true
	f.mu.Unlock()
	trailer := &livekit.DataStream_Trailer{StreamId: f.id}
	if err := publish(ctx, &livekit.DataPacket{Value: &livekit.DataPacket_StreamTrailer{StreamTrailer: trailer}}); err != nil {
		return "MEDIA_ERROR"
	}
	return ""
}
