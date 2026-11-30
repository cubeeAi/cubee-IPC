// 直播协调器把 MQTT 命令转换成按次观看和摄像头许可操作。
// 命令日志、watch 和 enabled 由主控制循环串行访问。
// 录像回放借用唯一观看容量，仍使用独立文件读取器和控制房间。
// 本层不把 MQTT 建会成功解释为回放视频已经开始发送。
// 耗时任务完成后只提交非秘密事件，最终业务确认仍在控制循环生成。
// 耗时采集与入房任务在后台运行，只通过有界事件返回状态。
package device

import (
	"bytes"
	"context"
	"crypto/x509"
	"encoding/json"
	"errors"
	"iter"
	"log/slog"
	"os"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// liveEvent 是后台工作向控制循环提交的状态通知。
// session 用于过滤旧观看的迟到事件，request 关联属性操作。
// 事件中不传递平台 Token 或原始媒体。
type liveEvent struct {
	// 事件只存非秘密关联信息。
	kind, session, request, code string
	// enabled 表示经过真实启动检查的当前采集许可状态。
	// 仅成功事件才能推进实际许可。
	enabled bool
	// properties 是后台完成后的独立值，只由主循环接纳。
	properties *propertyState
	// storage 是异步核对的完整存储快照。
	storage []storageProperty
	// 后台错误不包含原始授权响应。
	err error
}

// liveWatch 表示容量为一的观看及其清理信号。
// starts 和 stops 汇总同一观看的多个业务请求，各最多八项。
// done 在本观看的传输、订阅和采集引用均完成清理后关闭。
// 录像持有独立引用时，完成观看不要求整个媒体进程退出。
// playback 在接纳时固定，存在即表示不能调用现场直播执行器。
// 两类观看共用容量，不能通过不同服务名同时占用第二路观看。
// prepared 对直播表示媒体就绪，对回放仅表示控制房间已经就绪。
// 回放首帧由 data 控制器针对某次 open 单独确认。
// cancel 表示停止意图，只有 done 能证明该观看后台已经退出。
type liveWatch struct {
	// playback 非空时本槽属于独立回放，不取得现场采集引用。
	playback *playbackAdmission
	// 会话和流类型创建后供后台只读。
	session string
	// codec 在首次接单时确定，同会话其它 reqId 不会重配编码。
	codec media.VideoCodec
	// 请求列表只由控制循环增删。
	starts, stops []string
	// 观看上下文贯穿准备与运行。
	ctx context.Context
	// 停止与故障共用取消入口。
	cancel context.CancelFunc
	// 关闭表示本观看清理完成。
	done chan struct{}
	// started 记录后台已启动，prepared 的就绪含义取决于观看用途。
	started, prepared bool
}

// liveRequest 保存一个等待中的封面上传授权请求。
// response 为单槽通道，重复响应不会阻塞 MQTT 处理循环。
type liveRequest struct {
	// 等待记录预期响应类型。
	kind string
	// 单槽响应，重复投递不阻塞。
	response chan cubee.Envelope
}

// liveCoordinator 统一拥有媒体进程、观看和持久业务确认。
// 除 requests 外的可变状态由控制循环拥有。
// requests 同时被封面工作者与响应分派访问，须由 requestMu 保护。
type liveCoordinator struct {
	// playbackMedia 是可信配置中的媒体程序，仅用于回放软件编解码。
	playbackMedia string
	// 目的域名由设备所有者显式授权，平台响应不能修改。
	allowedUploadHosts []string

	// 封面通知最多八项，满时记录跳过情况，不阻塞录像。
	thumbnailJobs  chan recording.Index
	thumbnailDrops atomic.Uint32 // 回调只累加，抓图工作者异步记录拥塞。

	// display 是供 OSD 工作者只读的不可变配置快照。
	display atomic.Pointer[propertyState]
	// displayMu 串行化秒级绘制、启动恢复及显示配置持久事务。
	// 不持有媒体帧锁，也不在 MQTT 或 RTC 回调里执行硬件操作。
	displayMu sync.Mutex
	// zoneCache 由 displayMu 保护。只持有当前时区，属性回滚按恢复的名称重新匹配。
	zoneCache displayZone
	// catalog 在录像写者、上报任务和所有回放会话间共享同一张卡的有界元数据。
	catalog recording.Catalog
	// standbyStore 让停录和连续删除共用同一挂载下已恢复的目录。
	standbyStore recording.StandbyStore
	// exportAvailable 由本机存储配置决定。export 只由控制循环交接。
	exportAvailable bool
	export          *recordingExportJob

	// 普通属性共用同一个按顶层字段比较的发送基线，只由控制循环修改。
	ordinaryTelemetry

	// sharedAudio 与设备同寿命，观看退出不切断录像采音。
	sharedAudio *media.SharedAudio

	// properties 与存储快照只由控制循环读写，后台通过事件传递副本。
	properties propertyState
	// propertiesPath 与控制日志分开发布，失败仍统一收口控制状态。
	propertiesPath string
	// timezonePath 由本地设备选择，平台只能提供 IANA 名称。
	timezonePath string
	// recordingConfig 保留本地配额和介质授权，不接受平台任意扩展。
	recordingConfig config.RecordingConfig
	// recordingRoot 始终指向显式 TF 根，不按上传响应改写。
	recordingRoot string
	// propertyChanging 在主循环串行化硬件属性，避免摄像头和音轨交叉切换。
	propertyChanging bool
	// propertyCancel 取消执行意图，done 才能证明后台已完成回收。
	propertyCancel context.CancelFunc
	// propertyDone 结束后才处理迟到结果和允许下一次属性事务。
	propertyDone chan struct{}
	// storageSnapshot 由采样工作者复制到事件，主循环发布真实容量事实。
	storageSnapshot []storageProperty
	// storageStartup 让开机观察者和录像工作者共享同一个挂载与修复事务。
	storageStartup *storage.StartupCheck

	// 音频引用与全局许可会被观看后台读取，使用明确的原子和操作锁。
	audio      atomic.Pointer[audio.Controller]
	microphone atomic.Bool
	audioMu    sync.Mutex
	// microphoneChanging 只由主控制循环修改。
	// 观看后台通过原子引用读取当前控制器。
	// audioMu 串行化挂接和全局许可执行。
	// 许可关闭先阻止新采集，再等待旧方向停止。
	// 临时听音和对讲状态不进入 journal。
	// 属性后台只投递结果，不直接写持久日志。
	microphoneChanging bool
	microphoneWork     context.CancelFunc
	microphoneDone     chan struct{}

	// root 控制整个协调器生命周期，不以某次 MQTT 连接替代。
	root context.Context
	// 设备身份参与房间命名。
	id string
	// 仅使用本设备合同 Topic。
	topics cubee.Topics
	// 所有业务阶段使用同一持久日志。
	journal *liveJournal
	// deletions 有独立卡外日志，已启动的删除不随 MQTT 重连中止。
	deletions      *deletionService
	deletionCancel context.CancelFunc
	// 摄像头只由这一管理器接管。
	// recording 独立于某次观看和 MQTT 连接，仅由全局许可与根上下文收口。
	recording atomic.Pointer[recording.Runner]
	camera    *media.Process
	enabled   bool
	// changing 阻止属性变更和新观看并发争用采集资源。
	changing bool
	// cameraWork 取消正在进行的属性操作。
	cameraWork context.CancelFunc
	// cameraDone 确认该属性工作已经离开后台。
	cameraDone chan struct{}
	// watch 为当前唯一观看，清理完成前继续占用容量。
	watch *liveWatch
	// events 容量固定，生产者同时监听退出，避免关机时无限等待。
	events chan liveEvent
	// requestMu 仅保护授权请求表，不包围网络或硬件调用。
	requestMu sync.Mutex
	// 封面授权等待表有界，访问须持 requestMu。
	requests map[string]*liveRequest
}

// newLiveCoordinator 恢复日志并准备唯一的真实媒体管理器。
// 可选 CA 经解析后设置为本进程媒体 SDK 的证书入口。
// 许可开启时执行一次真实启动与停止，确认媒体资源可用。
// 探测失败保持控制可用，但当前摄像头状态报告为关闭。
func newLiveCoordinator(ctx context.Context, cfg config.Config) (*liveCoordinator, error) {
	// 日志必须先恢复，才能确认可接纳的命令和许可。
	// 坏状态文件不能当作首次运行绕过。
	journal, err := loadLiveJournal(cfg.ControlStateFile)
	if err != nil {
		return nil, err
	}
	// 只在显式配置时设置媒体 CA。
	// 不添加公共信令或未知信任根。
	if cfg.LiveKit.CACertFile != "" {
		data, err := os.ReadFile(cfg.LiveKit.CACertFile)
		if err != nil || len(data) == 0 || len(data) > 1024*1024 {
			return nil, errors.New("invalid process-scoped media CA file")
		}
		// 解析证书用于发现空文件或错误格式。
		// 不关闭 SDK 的证书验证。
		roots := x509.NewCertPool()
		if !roots.AppendCertsFromPEM(data) {
			return nil, errors.New("media CA file has no certificates")
		}

		if err := os.Setenv("SSL_CERT_FILE", cfg.LiveKit.CACertFile); err != nil {
			return nil, errors.New("cannot configure process-scoped media CA file")
		}
	}
	// 此处仅创建管理器，真实设备操作由 Start 负责。
	// 媒体路径错误在联网前暴露。
	live := &liveCoordinator{playbackMedia: cfg.Media.Executable, root: ctx, id: cfg.DeviceID, topics: cubee.DeviceTopics(cfg.DeviceID), journal: journal, events: make(chan liveEvent, 8), requests: make(map[string]*liveRequest)}
	camera, err := media.NewProcess(ctx, media.ProcessOptions{Prepare: live.prepareDisplay, Executable: cfg.Media.Executable, BoardConfig: cfg.Media.BoardConfig, SocketPath: cfg.Media.SocketPath, Diagnostics: os.Stderr})
	if err != nil {
		return nil, err
	}
	live.camera = camera
	live.thumbnailJobs = make(chan recording.Index, 8)
	if cfg.ThumbnailUpload != nil {
		live.allowedUploadHosts = append([]string(nil), cfg.ThumbnailUpload.AllowedHosts...)
	}

	live.sharedAudio = media.NewSharedAudio(ctx, camera.OpenAudio)
	live.propertiesPath = cfg.ControlStateFile + ".properties"
	live.timezonePath = "/etc/localtime"
	live.recordingRoot = cfg.Storage.RecordingRoot
	if cfg.Recording != nil {
		live.recordingConfig = *cfg.Recording
	}
	live.properties, err = loadProperties(live.propertiesPath, cfg)
	if err != nil {
		return nil, err
	}
	// 已提交的时区在进程重启后重新核对实际文件，不能仅上报旧意图。
	if live.properties.TimeZone != "" {
		data, e := zoneData(live.properties.TimeZone)
		if e != nil {
			return nil, e
		}
		actual, e := os.ReadFile(live.timezonePath)
		if e != nil || !bytes.Equal(data, actual) {
			if e = atomicPropertyFile(live.timezonePath, data, 0644); e != nil {
				return nil, e
			}
		}
	}
	// 默认上海与用户已选地区都先完成系统文件应用，再保存完整属性。
	// 此阶段尚未启动 MQTT，失败时不会上报只有字符串而未生效的时区。
	// 保存缺省选择后，重启不会因系统初始 UTC 再把它识别为空或改回 UTC。
	if err = saveProperties(live.propertiesPath, live.properties); err != nil {
		return nil, err
	}
	// 先加载卡外存储任务和格式化后卷号，再启动依赖它们的工作者。
	live.deletions, err = loadDeletionService(cfg.ControlStateFile + ".deletions")
	if err != nil {
		return nil, err
	}
	live.storageStartup = storage.NewStartupCheck(cfg.ControlStateFile + ".fat-repair")
	// 存储检查独立于 MQTT 和视频回调，摄像头关闭时同样可准备登记介质。
	go live.captureCovers(ctx)
	go live.observeStorage(ctx)
	initialDisplay := live.properties
	live.display.Store(&initialDisplay)
	go live.observeDisplay(ctx)
	// 旧日志没有全局麦克风字段时允许新听音请求，但绝不自动开始采集。
	allowed := true
	if journal.MicrophoneAllowed != nil {
		allowed = *journal.MicrophoneAllowed
	}
	live.microphone.Store(allowed)
	if err = live.sharedAudio.SetMicrophoneAllowed(ctx, allowed); err != nil {
		return nil, err
	}
	// 持久许可只表示用户意愿，必须用真实硬件检查确认当前可用。
	// 检查完成立即停止采集，不为等待观看长期占用 MMZ。
	if journal.CameraAllowed {
		// 真实启动检查有十五秒预算。
		// 许可存在也不意味着本轮硬件一定可用。
		start, cancel := context.WithTimeout(ctx, 15*time.Second)
		err = camera.Start(start)
		cancel()
		stop, cancelStop := context.WithTimeout(context.Background(), 5*time.Second)
		// 检查完成后必须回收采集。
		// 启动和停止都成功才报告 enabled。
		stopped := camera.Stop(stop)
		cancelStop()
		live.enabled = err == nil && stopped == nil
		// 检查失败只保留控制能力。
		// 不伪造摄像头开启状态。
		if !live.enabled {
			slog.Warn("camera startup verification failed; controls remain available")
		}
	}
	if live.properties.Recording.Enabled {
		options, err := live.recordingOptions(live.properties.Recording)
		if err != nil {
			return nil, err
		}
		runner, makeErr := recording.NewRunner(ctx, camera, options)
		err = makeErr
		live.recording.Store(runner)
		if err != nil {
			return nil, err
		}
		if err = runner.SetDetection(ctx, live.properties.Detection); err != nil {
			return nil, err
		}
		if err = live.recording.Load().SetAllowed(ctx, live.enabled); err != nil {
			return nil, err
		}
	}
	// 录像许可关闭时仍允许用户管理已有录像。卡探测由后台执行。
	deleteOptions, deleteErr := live.recordingConfig.Options(live.recordingRoot)
	live.exportAvailable = deleteErr == nil
	deleteOptions.Catalog = &live.catalog
	deleteOptions.Standby = &live.standbyStore
	live.deletions.preflight = func(volume string) string {
		if deleteErr != nil {
			return "STORAGE_UNAVAILABLE"
		}
		return recording.CheckDeletionVolume(deleteOptions.Storage, volume)
	}
	live.deletions.execute = func(ctx context.Context, volume string, ids []string) iter.Seq[string] {
		return recording.DeleteRecordings(ctx, deleteOptions, live.recording.Load(), volume, ids)
	}
	live.deletions.executeFormat = func(ctx context.Context, progress func(string, storage.MountIdentity) error) error {
		if deleteErr != nil {
			return deleteErr
		}
		return live.withFormatStorage(ctx, func(ctx context.Context) (storage.Report, error) {
			var configured *storage.MountIdentity
			if deleteOptions.AutoMount != nil {
				identity := live.deletions.currentMount(*deleteOptions.AutoMount)
				configured = &identity
			}
			return storage.Format(ctx, deleteOptions.Storage, configured, progress)
		})
	}
	live.deletions.verifyFormat = func(ctx context.Context, identity storage.MountIdentity) error {
		if deleteErr != nil {
			return deleteErr
		}
		return live.withFormatStorage(ctx, func(ctx context.Context) (storage.Report, error) {
			return storage.VerifyFormatted(ctx, deleteOptions.Storage, identity)
		})
	}
	deleteCtx, cancelDelete := context.WithCancel(ctx)
	live.deletionCancel = cancelDelete
	go live.deletions.run(deleteCtx)
	return live, nil
}

// status 上报经过验证的 cameraEnabled 当前值。
// 这是可丢弃的 QoS 0 状态快照，不能替代命令的最终确认。
// 回放的 generation、游标和轨道 SID 不进入普通属性遥测。
// 客户端从已授权的独立控制房间取得这些播放状态。
// status 仅发送发生变化的顶层属性，不改变普通全量计时器。
// lastOrdinary 只在控制循环中访问，失败的 QoS 0 不排队重放。
func (l *liveCoordinator) status(ctx context.Context, client mqtt.Client) error {
	return l.publishOrdinary(ctx, client, false)
}

// withStatus 兼容已有调用者，把当前真实普通快照合入版本包。
// 新调度把版本与普通遥测分别发送，本函数保留供旧测试及迁移使用。
func (l *liveCoordinator) withStatus(data []byte) ([]byte, error) {
	var fields map[string]json.RawMessage
	if err := json.Unmarshal(data, &fields); err != nil {
		return nil, err
	}
	for name, value := range l.ordinaryFields() {
		encoded, err := json.Marshal(value)
		if err != nil {
			return nil, err
		}
		fields[name] = encoded
	}
	return json.Marshal(fields)
}

// flush 按顺序补发持久业务 ACK，并逐项提交出队结果。
// 整体发送预算为五秒，超龄结果会使控制停止。
// 只有 MQTT Publish 成功后才删除；删除状态保存失败也必须上报。
// startPlayback 的 ACCEPTED 和 DONE 沿用同一持久发件箱顺序。
// 它们确认建会业务阶段，不代替 data channel 上的选片完成 ACK。
// 清理停止请求的最终结果也必须经过本入口，不能由后台直接发布。
func (l *liveCoordinator) flush(ctx context.Context, client mqtt.Client) error {
	// 单次冲刷共享五秒预算。
	// 每条消息不能另获五秒延长总等待。
	budget, cancel := context.WithTimeout(ctx, 5*time.Second)
	defer cancel()
	for len(l.journal.Outbox) > 0 {
		// 按最旧确认的原始时间计算保留期限。
		// 补发不会刷新其寿命。
		var oldest cubee.CommandAck
		if err := json.Unmarshal(l.journal.Outbox[0], &oldest); err != nil || oldest.Timestamp <= 0 || time.Since(time.Unix(oldest.Timestamp, 0)) > maxReportAge {
			return errReportExpired
		}

		// 网络确认成功才允许出队。
		// 失败时仍保留原编码字节。
		if err := client.Publish(budget, mqtt.Message{Topic: l.topics.CommandAck, Payload: l.journal.Outbox[0], QoS: 1}); err != nil {
			return err
		}
		// 崩溃发生在发布成功与出队提交之间时，下一次可能重复发布。
		// reqId 和业务幂等合同负责识别这种可接受的重放。
		l.journal.Outbox = l.journal.Outbox[1:]
		// 确认出队也必须持久提交。
		if err := l.journal.save(); err != nil {
			return err
		}
	}
	return nil
}

// connected 在控制连接恢复后收口上次未完成动作。
// 先补发旧阶段，再记录恢复结果，再补发最终阶段。
// 最后发送当前摄像头状态，避免把旧的接单当成新观看授权。
// 断线之前的直播和回放都失去本次授权，不在 MQTT 恢复后自动续接。
// recoverPending 负责持久关闭旧身份，新观看须由平台重新发起建会。
func (l *liveCoordinator) connected(ctx context.Context, client mqtt.Client) error {
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	// 进程重启遗留动作必须先得到结束结果。
	// MQTT 重新连通不提供新的媒体授权。
	if err := l.journal.recoverPending(); err != nil {
		return err
	}
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	// 恢复完成再发布当前状态。
	return l.status(ctx, client)
}

// final 将同步业务结果写入日志后立即尝试发送。
// 持久化先于网络发布，断网时结果仍可重放。
func (l *liveCoordinator) final(ctx context.Context, client mqtt.Client, e cubee.Envelope, session string, ok bool, code string) error {
	if err := l.journal.record(e, session, ok, code); err != nil {
		return err
	}
	return l.flush(ctx, client)
}

// validLiveSession 检查观看标识的长度与控制字符。
// 空标识和纯空白无效；合法标识仍须与当前观看匹配。
func validLiveSession(id string) bool {
	// 会话身份受字节预算与非空约束。
	// 不能用空白标识占据唯一观看容量。
	if len(id) == 0 || len(id) > 128 || strings.TrimSpace(id) == "" {
		return false
	}
	for _, c := range id {
		if c < 32 || c == 127 {
			return false
		}
	}
	return true
}

// command 处理直播、回放观看及设备属性命令。
// 先做消息方向与幂等检查，再校验载荷、许可和唯一观看容量。
// 返回 handled 区分本模块已识别的命令与其他类型。
// 只有接单记录已落盘并成功发送 ACCEPTED 后，才启动观看后台。
// 公共方向和幂等检查先于用途分派，启动重投只重放已有执行结果。
// playbackCommand 继续核验存储作用域，不允许借直播参数绕过检查。
// stopLive 与 stopPlayback 各自核对用途，不能结束另一类观看。
// 拒绝新操作不会取消当前观看，也不覆盖仍受保护的旧业务结果。
func (l *liveCoordinator) command(ctx context.Context, client mqtt.Client, e cubee.Envelope) (handled bool, err error) {
	// 容量拒绝只表示新动作未被接纳。
	// 保护中的旧记录不可为了拒绝消息而淘汰。
	defer func() {
		if errors.Is(err, errControlCapacity) {
			// No action was admitted or performed; do not disconnect healthy MQTT
			// or replace protected records to make room for a rejection.
			ack, _ := l.journal.ackBytes(e.RequestID, false, "BUSY")
			err = client.Publish(ctx, mqtt.Message{Topic: l.topics.CommandAck, Payload: ack, QoS: 1})
		}
	}()
	// 介质维护命令及其阶段使用独立的卡外持久日志。
	if (e.Type == "deleteRecording" || e.Type == "formatStorage") && l.deletions != nil {
		if e.OK != nil || e.Code != "" || e.Message != "" {
			return true, nil
		}
		busy := l.changing || l.propertyChanging || l.microphoneChanging || l.exportBusy() || (l.watch != nil && l.watch.playback != nil)
		code, err := l.deletions.registerStorage(e, busy)
		if err != nil || code == "" {
			return true, err
		}
		ack, err := l.journal.ackBytes(e.RequestID, false, code)
		if err != nil {
			return true, err
		}
		return true, client.Publish(ctx, mqtt.Message{Topic: l.topics.CommandAck, Payload: ack, QoS: 1})
	}
	// 只处理已实现的直播、回放和属性操作。
	// 其他命令交回公共拒绝路径。
	if e.Type != "startLive" && e.Type != "stopLive" && e.Type != "startPlayback" && e.Type != "stopPlayback" &&
		e.Type != "startRecordingExport" && e.Type != "writeProperty" {
		return false, nil
	}
	// 响应字段出现时不把消息当成操作。
	// 避免反向响应误触发硬件。
	if e.OK != nil || e.Code != "" || e.Message != "" {
		return true, nil
	}
	// 同一 reqId 只能代表同一类型与载荷。
	// 内容冲突只回 BAD_PAYLOAD，不覆盖已有动作或其持久结果。
	if saved := l.journal.find(e.RequestID); saved != nil {
		// 旧身份对应不同载荷时立即拒绝。
		// 不重放旧成功，也不执行新内容。
		if saved.Fingerprint != liveFingerprint(e) {
			ack, _ := l.journal.ackBytes(e.RequestID, false, "BAD_PAYLOAD")
			return true, client.Publish(ctx, mqtt.Message{Topic: l.topics.CommandAck, Payload: ack, QoS: 1})
		}
		// Drain older phases before replaying the durable latest result. This
		// also avoids consuming capacity reserved for in-flight final ACKs.
		if err := l.flush(ctx, client); err != nil {
			return true, err
		}
		// 重复请求只重排队已保存的最新阶段。
		// 不会重复启动观看或属性工作。
		if err := l.journal.enqueue(saved.Ack); err != nil {
			return true, err
		}
		if err := l.journal.save(); err != nil {
			return true, err
		}
		return true, l.flush(ctx, client)
	}
	if e.Type == "startRecordingExport" {
		return true, l.exportCommand(ctx, client, e)
	}
	// 格式化期间允许直播和停止观看，阻止新的回放及会改变录像工作者的配置。
	if (e.Type == "startPlayback" || e.Type == "writeProperty") && l.deletions.formatting() {
		return true, l.final(ctx, client, e, "", false, "BUSY")
	}
	// 只有启动命令允许附带发布凭据。
	if len(e.MediaConnection) != 0 && e.Type != "startLive" && e.Type != "startPlayback" {
		return true, l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	// 回放共享持久幂等入口，分派后独立解析作用域。
	if e.Type == "startPlayback" || e.Type == "stopPlayback" {
		return true, l.playbackCommand(ctx, client, e)
	}
	if e.Type == "writeProperty" {
		return true, l.property(ctx, client, e)
	}
	// 只读取此命令约定的字段。
	// 未知字段由严格解码器拒绝。
	var params struct {
		SessionID            string          `json:"sessionId"`
		SupportedVideoCodecs json.RawMessage `json:"supportedVideoCodecs"`
	}
	// 外层合法并不代表业务载荷可用。
	// 必须先校验 sessionId 才能访问观看状态。
	if err := cubee.DecodeJSON(e.Payload, &params); err != nil || !validLiveSession(params.SessionID) {
		return true, l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	// 停止命令只能影响相同 session 的当前观看。
	// 不存在或不匹配的观看直接完成，避免停止后来开启的另一次观看。
	if e.Type == "stopLive" {
		// stopLive 只接受会话标识。
		// 用专用结构再解码落实方向约束。
		var stop struct {
			SessionID string `json:"sessionId"`
		}
		if err := cubee.DecodeJSON(e.Payload, &stop); err != nil {
			return true, l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
		// 迟到事件不能影响另一 session。
		// 已清理观看的重复通知直接忽略。
		if l.watch == nil || l.watch.session != params.SessionID {
			return true, l.final(ctx, client, e, params.SessionID, true, "DONE")
		}
		// 同一观看的停止等待者也受限。
		// 不能让重复操作身份无限堆积。
		// 直播停止包不能终止相同 ID 的独立回放。
		if l.watch.playback != nil {
			return true, l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
		}
		if len(l.watch.stops) >= 8 {
			return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
			return true, err
		}
		// 先保留等待最终结果的请求身份。
		// 此时取消只请求停止，不代表资源已释放。
		l.watch.stops = append(l.watch.stops, e.RequestID)
		// 取消只请求收尾，不提前释放容量。
		l.watch.cancel()
		return true, l.flush(ctx, client)
	}
	codec, valid := preferredVideoCodec(params.SupportedVideoCodecs)
	if !valid {
		return true, l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
	}
	// 已结束 session 不可凭旧命令再次开启。
	// 重新观看需要平台新的会话身份。
	if l.journal.isClosed(params.SessionID) {
		return true, l.final(ctx, client, e, params.SessionID, false, "SESSION_ENDED")
	}
	// 关闭许可时拒绝启动。
	// 不先取 Token 再发现本地采集被禁止。
	if !l.enabled {
		return true, l.final(ctx, client, e, params.SessionID, false, "CAMERA_DISABLED")
	}
	// 属性工作尚未收口时不争用媒体资源。
	// 此时容量仍归现有操作拥有。
	if l.changing || l.propertyChanging || l.microphoneChanging {
		return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
	}
	credentials, code := l.commandMediaConnection(e, params.SessionID)
	if code != "" {
		return true, l.final(ctx, client, e, params.SessionID, false, code)
	}
	// 容量已被观看占用时，仅允许同一直播会话合并等待。
	// 准备完成后可直接确认；准备中则加入有界的启动请求列表。
	if l.watch != nil {
		if l.watch.session != params.SessionID {
			return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		// 此命令只合并到直播观看，播放器有独立的会话类型。
		if l.watch.playback != nil {
			return true, l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
		}
		// 已经达到首帧发布条件时可确认新等待者。
		// 不再启动第二条观看后台。
		if l.watch.ctx.Err() != nil {
			return true, l.final(ctx, client, e, params.SessionID, false, "SESSION_ENDED")
		}
		if l.watch.prepared {
			return true, l.final(ctx, client, e, params.SessionID, true, "DONE")
		}
		// 准备中的启动等待者最多八条。
		// 每条仍拥有独立最终业务确认。
		if len(l.watch.starts) >= 8 {
			return true, l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
			return true, err
		}
		// 同一观看合并请求，保留各自 reqId。
		// 准备完成时统一更新这些业务记录。
		l.watch.starts = append(l.watch.starts, e.RequestID)
		return true, l.flush(ctx, client)
	}
	// 观看拥有独立于临时请求超时的生命周期上下文。
	// 日志提交或 ACCEPTED 发送失败时，不启动采集与入房后台。
	var watchCtx context.Context
	var cancel context.CancelFunc
	if credentials.ActiveUntil == "" {
		watchCtx, cancel = context.WithCancel(l.root)
	} else {
		// 短期 Token 限制入房，独立截止时间约束已经建立的媒体连接。
		until, _ := time.Parse(time.RFC3339, credentials.ActiveUntil)
		watchCtx, cancel = context.WithDeadline(l.root, until)
	}
	watch := &liveWatch{session: params.SessionID, codec: codec, starts: []string{e.RequestID}, ctx: watchCtx, cancel: cancel, done: make(chan struct{})}
	if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
		cancel()
		return true, err
	}
	// 接单已落盘后才占用运行中的观看引用。
	// 后台尚未启动时发送失败可由恢复逻辑收口。
	l.watch = watch
	if err := l.flush(ctx, client); err != nil {
		return true, err
	}
	// started 标志在启动 goroutine 前设置。
	// 清理据此决定是否等待 done。
	watch.started = true
	go l.runWatch(watch, credentials)
	return true, nil
}

// preferredVideoCodec 校验客户端的能力数组。缺省和空数组选择 H.264。
// H.265 优先级与数组顺序无关，非法元素不参与会话接单。
func preferredVideoCodec(raw json.RawMessage) (media.VideoCodec, bool) {
	if len(raw) == 0 {
		return media.CodecH264, true
	}
	var codecs []media.VideoCodec
	if json.Unmarshal(raw, &codecs) != nil || codecs == nil || len(codecs) > 2 {
		return "", false
	}
	selected := media.CodecH264
	for _, codec := range codecs {
		switch codec {
		case media.CodecH264:
		case media.CodecH265:
			selected = media.CodecH265
		default:
			return "", false
		}
	}
	return selected, true
}

// property 只接通布尔型 cameraEnabled 属性。
// 先持久接单，再把可能耗时的启动检查或停止放到后台。
// 关闭许可时先取消观看并等待清理，避免争用同一 MPP 通道。
// 后台通过事件提交结果，不直接修改控制器和日志。
// property 保留 cameraEnabled 原执行边界。
// microphoneEnabled 交给独立全局许可工作者。
// 两个属性不通过实时 data topic 修改。
// 布尔 null 不能被当成关闭。
// 未实现属性仍明确返回 UNSUPPORTED。
func (l *liveCoordinator) property(ctx context.Context, client mqtt.Client, e cubee.Envelope) error {
	var p struct {
		Identifier string          `json:"identifier"`
		Value      json.RawMessage `json:"value"`
	}
	if err := cubee.DecodeJSON(e.Payload, &p); err != nil || p.Identifier == "" || len(p.Value) == 0 {
		return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	if p.Identifier != "cameraEnabled" && p.Identifier != "microphoneEnabled" {
		return l.extendedProperty(ctx, client, e, p.Identifier, p.Value)
	}
	// 只支持实际接通的 cameraEnabled。
	// 其他属性不能按成功写入假状态。
	if p.Identifier != "cameraEnabled" && p.Identifier != "microphoneEnabled" {
		return l.final(ctx, client, e, "", false, "UNSUPPORTED")
	}
	// 属性必须是明确布尔值。
	// JSON null 不等于关闭许可。
	var enabled bool
	if err := json.Unmarshal(p.Value, &enabled); err != nil || string(p.Value) == "null" {
		return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	if p.Identifier == "microphoneEnabled" {
		return l.microphoneProperty(ctx, client, e, enabled)
	}
	if l.changing || l.propertyChanging || l.microphoneChanging {
		return l.final(ctx, client, e, "", false, "BUSY")
	}
	if err := l.journal.record(e, "", true, "ACCEPTED"); err != nil {
		return err
	}
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	// 重复设置当前状态是幂等操作，直接完成且不重新启动硬件。
	if enabled == l.enabled && enabled == l.journal.CameraAllowed {
		if err := l.journal.finish(e.RequestID, true, "DONE"); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	// 关闭许可先持久撤销意图，后续清理失败或掉电也不能恢复录像采集。
	// 实际 enabled 仍只在硬件完成后更新，失败不伪造关闭成功。
	if !enabled {
		l.journal.CameraAllowed = false
		if err := l.journal.save(); err != nil {
			return err
		}
	}
	// 操作状态在后台启动前置位。
	// 后续命令可立即看到资源正在变更。
	l.changing = true
	opCtx, cancelOperation := context.WithCancel(l.root)
	opDone := make(chan struct{})
	// 保存取消与完成入口供连接丢失时收口。
	// 没有完成信号就不能安全启动下一轮。
	l.cameraWork = cancelOperation
	l.cameraDone = opDone
	// 关闭摄像头只收回现场直播。历史回放从 TF 读数据，继续持有原会话。
	// 后台只等待这里捕获的直播，不读取控制循环可替换的观看槽。
	var watch *liveWatch
	if !enabled && l.watch != nil && l.watch.playback == nil {
		watch = l.watch
		watch.cancel()
	}
	// 耗时工作只使用提前捕获的观看和操作上下文。
	// 结果必须回到控制循环后才能更新 enabled 或写入最终确认。
	go func() {
		defer close(opDone)
		defer cancelOperation()
		var result error
		if !enabled && l.recording.Load() != nil {
			stop, cancel := context.WithTimeout(opCtx, 5*time.Second)
			result = l.recording.Load().SetAllowed(stop, false)
			cancel()
		}
		if watch != nil && watch.started {
			// 关闭许可先等观看自行回收传输与采集。
			// 十秒后仍未完成则报告媒体错误。
			timer := time.NewTimer(10 * time.Second)
			select {
			case <-watch.done:
				timer.Stop()
			case <-timer.C:
				result = errors.New("watch cleanup timed out")
			case <-opCtx.Done():
				timer.Stop()
				result = opCtx.Err()
			}
		}
		// 开启执行真实启动检查。
		// 检查后仍停止采集，等待正式观看再占用。
		if result == nil && enabled {
			probe, cancel := context.WithTimeout(opCtx, 15*time.Second)
			result = l.camera.Start(probe)
			cancel()
			stop, cancelStop := context.WithTimeout(context.Background(), 5*time.Second)
			err := l.camera.Stop(stop)
			cancelStop()
			if result == nil {
				result = err
			}
		} else if !enabled {
			// 即使文件收口超时，也继续强制停止实际采集。
			stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			stopped := l.camera.Stop(stop)
			cancel()
			if result == nil {
				result = stopped
			}
		}
		select {
		// 事件包含结果和目标值，不直接落盘。
		// 主循环应用事件后再生成 DONE 或失败。
		case l.events <- liveEvent{kind: "camera", request: e.RequestID, enabled: enabled, err: result}:
		case <-l.root.Done():
		}
	}()
	return nil
}

// handle 在控制循环中应用后台事件并生成业务结果。
// 摄像头操作成功才更新实际许可和持久目标值。
// 观看事件必须匹配当前 session，旧后台的迟到通知被忽略。
// handle 只在唯一控制循环提交日志。
// 麦克风最终结果与摄像头事件分别处理。
// 旧观看的异步事件仍需匹配当前 session。
// 真正执行失败不写成成功属性值。
// 观看类事件先精确匹配 session，旧后台不能推进后来会话的状态。
// 属性和存储事件有自己的分支，不借观看 session 推断其归属。
// 取消后迟到的回放 prepared 不能把已停止会话重新确认成就绪。
// ended 由后台完成资源清理后提交，只有此时才能释放观看容量。
func (l *liveCoordinator) handle(ctx context.Context, client mqtt.Client, event liveEvent) error {
	// 导出启动只在工作者确认实际入房后结算，后续导出结果留在 RTC 房间。
	if event.kind == "export-start" {
		// 断线收口可先于后台事件，已经完成或淘汰的命令不再写回。
		if saved := l.journal.find(event.request); saved == nil || !saved.Pending || saved.Kind != "startRecordingExport" {
			return nil
		}
		if err := l.journal.finish(event.request, event.code == "DONE", event.code); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	if event.kind == "storage" {
		l.storageSnapshot = event.storage
		return l.status(ctx, client)
	}
	if event.kind == "property" {
		if errors.Is(event.err, errControlState) {
			return event.err
		}
		l.propertyChanging = false
		l.propertyCancel = nil
		l.propertyDone = nil
		code := "DONE"
		if event.err != nil {
			code = "MEDIA_ERROR"
			var executor *media.AudioError
			if errors.As(event.err, &executor) && (executor.Code == -38 || executor.Code == -95) {
				code = "UNSUPPORTED"
			}
		}
		if event.err == nil && event.properties != nil {
			l.properties = *event.properties
			l.display.Store(event.properties)
		}
		if err := l.journal.finish(event.request, event.err == nil, code); err != nil {
			return err
		}
		// 最终业务阶段先发送，随后补报真实发生变化的完整顶层属性。
		if err := l.flush(ctx, client); err != nil {
			return err
		}
		return l.status(ctx, client)
	}

	if event.kind == "microphone" {
		if err := l.finishMicrophone(event); err != nil {
			return err
		}
		if err := l.status(ctx, client); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	if event.kind == "camera" {
		// 收到工作完成事件才释放变更状态。
		// 后续请求不会与仍在运行的操作交叉。
		l.changing = false
		l.cameraWork = nil
		l.cameraDone = nil
		// 仅成功结果能推进 enabled 和持久许可。
		// 失败保持原来的已确认状态。
		if event.err == nil {
			l.applyCameraPermission(event.enabled)
		}
		code := "DONE"
		if event.err != nil {
			code = "MEDIA_ERROR"
		}
		if err := l.journal.finish(event.request, event.err == nil, code); err != nil {
			return err
		}
		if err := l.status(ctx, client); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	if l.watch == nil || l.watch.session != event.session {
		return nil
	}
	// 直播 prepared 表示入房、发布和首帧写入通过。
	// 回放 prepared 表示设备已连到控制房间，选片或首帧结果由回放状态单独报告。
	// 两种情况分别满足各自启动命令的 DONE 条件，不表示观看已经结束。
	if event.kind == "prepared" {
		// 已取消的观看不能被迟到的准备事件再确认成可观看。
		// 保留启动的 Pending，由真实 ended 清理事件最终收口。
		if l.watch.ctx.Err() != nil {
			return nil
		}
		// 主循环按观看用途的实际就绪事件提交启动命令完成。
		l.watch.prepared = true
		for _, id := range l.watch.starts {
			if err := l.journal.finish(id, true, "DONE"); err != nil {
				return err
			}
		}
		return l.flush(ctx, client)
	}
	// 结束事件在资源清理之后发出。
	// 此时才可以释放唯一观看容量。
	if event.kind == "ended" {
		if err := l.finishWatch(event.code); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	return nil
}

// applyCameraPermission 在唯一控制循环中提交真实许可结果。
// 正常事件与断线期间的迟到事件使用同一入口，避免录像漏恢复。
// 只登记录像工作，实际磁盘和 SDK 操作仍由后台执行。
func (l *liveCoordinator) applyCameraPermission(enabled bool) {
	// 只有真实属性工作成功才更新运行许可；失败仍保留 journal 的关闭意图。
	// 根上下文限制重启，断线迟到事件也不能让主控退出后再次开始采集。
	// 登记成功不冒充已录制，首片是否提交由后台存储结果表达。
	// 网络连接生命周期只收口观看，显式全局摄像头关闭才取消本地录像。
	l.enabled = enabled
	l.journal.CameraAllowed = enabled
	if enabled && l.properties.Recording.Enabled && l.recording.Load() != nil {
		if err := l.recording.Load().SetAllowed(l.root, true); err != nil {
			slog.Warn("recording restart deferred", "error", err)
		}
	}
}

// finishWatch 完成观看的业务收口并释放协调器容量。
// 尚未完成的启动得到结束原因，已完成的启动保持原确认。
// 匹配停止命令得到 DONE，观看身份记入关闭集合后保存。
// 此入口不直接执行磁盘关闭或 SDK 退房，调用前后台已完成清理。
// 多个相同会话启动请求各自保存原始最终阶段，不因停止改写旧成功。
// 同一会话的停止请求可以合并等待，但必须逐个获得持久结果。
// 日志保存失败时向控制层返回错误，不能继续宣称新的容量已经可用。
func (l *liveCoordinator) finishWatch(code string) error {
	// 保存当前观看引用，允许统一遍历启动和停止身份。
	// 空观看的清理为幂等无操作。
	w := l.watch
	if w == nil {
		return nil
	}
	for _, id := range w.starts {
		if err := l.journal.finish(id, false, code); err != nil {
			return err
		}
	}
	for _, id := range w.stops {
		if err := l.journal.finish(id, true, "DONE"); err != nil {
			return err
		}
	}
	// 先记住已结束身份，再清空当前观看。
	// 状态一并保存，避免重启后重新接纳旧观看。
	l.journal.closeSession(w.session)
	l.watch = nil
	return l.journal.save()
}

// controlLost 在控制连接丢失时取消正在运行的媒体任务。
// 属性与观看清理各有等待预算，超时则停止外层重连。
// 后台停止后排空摄像头事件，把已完成结果留在持久发件箱。
// 不会凭借先前授权在下一连接上继续旧观看。
// 正常重连路径先关闭 MQTT，再调用本方法等待媒体清理。
// 回放虽不拥有摄像头引用，仍需等待读取器、发送者和独立房间退出。
// w.done 由所属后台关闭，本方法不能用已发出 cancel 代替该证据。
// 后台先关闭 done 再投递 ended，重连清理允许直接收口同一业务身份。
// 随后迟到的旧观看事件不再有匹配对象，不能释放后来观看的容量。
// 十二秒等待超限会中止本次重连，不能假装旧任务已经释放。
// 属性工作先取消并等待，避免结束观看后仍有迟到操作重启采集。
// 断线不停止独立全时录像，摄像头全局关闭仍按原属性结果处理。
// 最终日志更新失败同样交还上层，不能跳过持久确认继续接单。
func (l *liveCoordinator) controlLost() error {
	if err := l.stopRecordingExport(); err != nil {
		return err
	}
	// 已接单的持久属性不因 MQTT 断线撤销；等其有界完成再补存最终结果。
	// 此等待不取消本地录像的根上下文。
	if l.propertyDone != nil {
		select {
		case <-l.propertyDone:
		case <-time.After(25 * time.Second):
			return errors.New("property operation cleanup timed out")
		}
	}

	// 麦克风属性工作取消后等待有界结束，再排空最终确认。
	if l.microphoneWork != nil {
		l.microphoneWork()
		timer := time.NewTimer(25 * time.Second)
		select {
		case <-l.microphoneDone:
			timer.Stop()
		case <-timer.C:
			return errors.New("microphone cleanup timed out")
		}
	}
	// 先取消属性工作，防止其稍后重新启动摄像头。
	// 等待预算独立于已断开的控制连接。
	if l.cameraWork != nil {
		l.cameraWork()
		timer := time.NewTimer(12 * time.Second)
		select {
		case <-l.cameraDone:
			timer.Stop()
		case <-timer.C:
			return errors.New("camera operation cleanup timed out")
		}
	}

	// 取消观看后等待其关闭完成信号。
	// 未曾启动后台的观看无需等待不存在的清理任务。
	if w := l.watch; w != nil {
		w.cancel()
		if w.started {
			timer := time.NewTimer(12 * time.Second)
			defer timer.Stop()
			select {
			case <-w.done:
			case <-timer.C:
				return errors.New("media cleanup exceeded reconnect budget")
			}
		}
		if err := l.finishWatch("SESSION_ENDED"); err != nil {
			return err
		}
	}
	// 本地全时录像不依赖 MQTT 的连接寿命，重连不重置文件或 UTC 锚点。
	// 若断线前正在处理显式摄像头属性，仍需完成该属性最终结果。
	// 正常事件和迟到事件共用许可提交入口，避免重开命令确认后录像未恢复。
	// 工作退出后再排空结果，避免最终状态晚于重连恢复。
	// 此循环只消费已有事件，不等待新的事件到达。
	for {
		select {
		case event := <-l.events:
			if event.kind == "property" {
				l.propertyChanging = false
				l.propertyCancel = nil
				l.propertyDone = nil
				if errors.Is(event.err, errControlState) {
					return event.err
				}
				code := "DONE"
				if event.err != nil {
					code = "MEDIA_ERROR"
				} else if event.properties != nil {
					l.properties = *event.properties
					l.display.Store(event.properties)
				}
				if err := l.journal.finish(event.request, event.err == nil, code); err != nil {
					return err
				}
			}
			if event.kind == "storage" {
				l.storageSnapshot = event.storage
			}

			if event.kind == "microphone" {
				if err := l.finishMicrophone(event); err != nil {
					return err
				}
			}
			if event.kind == "camera" {
				l.changing = false
				l.cameraWork = nil
				l.cameraDone = nil
				if event.err == nil {
					l.applyCameraPermission(event.enabled)
				}
				code := "DONE"
				if event.err != nil {
					code = "MEDIA_ERROR"
				}
				if err := l.journal.finish(event.request, event.err == nil, code); err != nil {
					return err
				}
			}
		default:
			return nil
		}
	}
}

// close 在协调器退出时取消工作并停止真实摄像头。
// 最终停止使用独立的五秒上下文，避免父上下文取消导致无法清理。
// 该路径尽力释放资源，控制丢失的严格错误处理由运行循环完成。
func (l *liveCoordinator) close() {
	if l.deletionCancel != nil {
		l.deletionCancel()
		select {
		case <-l.deletions.done:
		case <-time.After(5 * time.Second):
			slog.Warn("recording deletion shutdown incomplete")
		}
	}
	if l.propertyCancel != nil {
		l.propertyCancel()
		select {
		case <-l.propertyDone:
		case <-time.After(25 * time.Second):
		}
	}

	_ = l.controlLost()
	// 先撤销 Recorder，防止强制停机后后台重试再次获取媒体通道。
	// 即使卡同步超时，最后仍执行全局 camera.Stop 收口全部引用。
	// 清理预算独立于已经取消的根上下文，给 SDK 保留正常释放机会。
	// 关闭错误只记录元数据，不能打印帧、平台 Token 或设备密钥。
	if l.recording.Load() != nil {
		stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		if err := l.recording.Load().SetAllowed(stop, false); err != nil {
			slog.Warn("recording shutdown incomplete", "error", err)
		}
		cancel()
	}
	if err := l.standbyStore.Close(); err != nil {
		slog.Warn("recording standby store shutdown incomplete", "error", err)
	}
	stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	_ = l.camera.Stop(stop)
}

// resolve 按 reqId 和消息类型投递平台授权响应。
// 取请求引用时持锁，投递使用非阻塞通道。
// 重复或迟到响应不会拖住 MQTT 控制循环。
// 类型与 reqId 同时匹配，封面工作者继续检查上传授权的内容。
// 响应槽已满时丢弃重复副本，原始请求身份和重试节奏保持不变。
func (l *liveCoordinator) resolve(e cubee.Envelope) {
	l.requestMu.Lock()
	// 只在短锁内取请求引用。
	// 投递通道时不持锁，防止授权工作相互等待。
	request := l.requests[e.RequestID]
	l.requestMu.Unlock()
	if request == nil || request.kind != e.Type {
		return
	}
	select {
	case request.response <- e:
	default:
	}
}
