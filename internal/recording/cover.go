// 封面来自设备实际 JPEG 抓图，不能从演示图或空数据构造。
// 每张图片与一条逻辑录像及其原始采集 PTS 关联。
// 采集通知不持有 SDK 缓冲，图片进入本模块前已经复制。
// 保存阶段先核对当前索引仍属于相同业务身份。
// 最终录像结束之前可以缓存图片，但不能提前上传为有效封面。
// 上传阶段再次核对图片 PTS 是否落入真实可播放分片。
// 当视频很早结束时，越过结束边界的抓图必须拒绝。
// 视频开始前的帧不能被借作当前录像的封面。
// JPEG 的实际格式、尺寸、文件长度和摘要分别检查。
// 文件扩展名不是图片真实格式的证明。
// 摘要只能证明缓存内容一致，不能代替后端对象归属校验。
// 图片字节保存在已固定真实挂载的 TF 目录中。
// 卡缺失、换卡或挂载失效不能回退到 NAND 同名目录。
// 所有文件名均由受管本地 ID 派生，不接受自由路径。
// cover 文件保存请求身份、原始请求时间和非秘密资源身份。
// 签名 URL、签名请求头和长期 COS 密钥都不进入该文件。
// 同一请求重传沿用原身份和文件约束。
// 过期地址重新申请时由设备工作者另建请求身份。
// 结果报文在一次真实尝试结束后冻结。
// 未确认的结果在视频删除后仍需保留补报。
// ResultSent 代表可靠收件，不代表服务器已激活封面。
// 失败结果不会清除服务端此前核验成功的封面。
// 每张封面最多进行三次失败尝试，重试时间有明确间隔。
// 图片缓存和结果状态均有条数与字节上限。
// 缓存满时可以省略新的封面，不能阻塞或伪造录像。
// 无视频且没有待发结果的旧状态可以回收。
// 抓图工作者与上传工作者通过已发布快照衔接。
// 临时快照发布前，读取者仍只能看到旧完整状态。
// 媒体清理与网络发送可能交错，因此每次访问都重新核对。
// 本模块只提供本地状态接口，不主动连接网络或调用 SDK。
// 封面缓存只保存真实 JPEG、采集时间和非秘密业务状态。
// PUT 地址与签名头仅在请求工作者内短期借用，从不写入磁盘。
package recording

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
	"image/jpeg"
	"io"
	"os"
	"sort"
	"strings"
	"time"
)

// CoverState 描述一次逻辑录像的唯一封面和最新已冻结结果。
// ResultSent 仅表示可靠收件，不能据此宣称后端封面核验已完成。
type CoverState struct {
	// Schema 是本地封面状态版本，不能与 MQTT schemaVersion 混用。
	Schema int `json:"schemaVersion"`
	// RecordingID 是原录像业务身份，不包含 TF 文件名或目录。
	RecordingID string `json:"recordingId"`
	// PTS 使用原始采集微秒，上传前须落入原录像真实分片。
	PTS uint64 `json:"pts"`
	// Size 是 JPEG 实际长度，签名请求与 PUT 必须保持一致。
	Size int `json:"size"`
	// SHA256 绑定缓存图片字节，文件名一致仍必须复核摘要。
	SHA256 string `json:"sha256"`
	// 请求身份与原时间跨重连保持；过期重申才更换身份。
	RequestID string `json:"requestId,omitempty"`
	// RequestTS 为首次申请的 Unix 秒，重发不能刷新成当前时间。
	RequestTS int64 `json:"requestTs,omitempty"`
	// MediaRef 是服务端预留资源身份，失败结果不能携带它。
	MediaRef string `json:"mediaRef,omitempty"`
	// ExpiresAt 仅保存非秘密期限，过期后换 reqId 重新申请。
	ExpiresAt string `json:"expiresAt,omitempty"`
	// 次数和下次时刻限制失败重试，不生成无界后台任务。
	Attempts int `json:"attempts"`
	// NextAt 是本地失败退避的 Unix 秒，不参与平台业务时间轴。
	NextAt int64 `json:"nextAt,omitempty"`
	// Done 表示本地不再申请上传，不能推导后端已核验通过。
	Done bool `json:"done"`
	// Result 保存一次真实尝试的冻结报文，网络恢复后原字节重发。
	Result json.RawMessage `json:"result,omitempty"`
	// ResultSent 只能在 QoS1 发布确认及状态同步后推进。
	ResultSent bool `json:"resultSent"`
}

// Cover 是一个有界缓存快照，FileID 只用于本地描述符相对寻址。
// Index 可为空，表示视频已淘汰但仍有未确认上传结果需要补报。
type Cover struct {
	// FileID 只用于固定目录内的受管叶子名称。
	FileID string
	// State 是读取时的独立状态副本，更新通过原子文件重新发布。
	State CoverState
	// Index 缺失时只可补报冻结结果，不能新发起媒体上传。
	Index *Index
}

// readCover 验证缓存结构，不从损坏元数据推导成功资源。
// 请求和资源有长度上限，JPEG 字节另有摘要与实际格式检查。
// 读取对象必须来自受管本地文件名。
// 整个元数据对象限制在八 KiB 内。
// 类型错误与未知字段必须拒绝。
// 状态文件不能提供目标域名或签名头。
// 图片字节数受当前五 MiB 合同限制。
// 摘要必须是完整十六进制 SHA-256。
// 请求身份、资源身份和期限各有长度约束。
// 尝试次数不能突破预定重试上限。
// 返回值是独立副本，后续上传状态不修改读取缓冲。
func readCover(dir directory, id string) (CoverState, error) {
	var state CoverState
	file, err := dir.Open(id+".cover", false)
	if err != nil {
		return state, err
	}
	data, err := io.ReadAll(io.LimitReader(file, 8193))
	closed := file.Close()
	if err != nil || closed != nil || len(data) > 8192 {
		return state, errors.New("invalid bounded cover state")
	}
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.DisallowUnknownFields()
	if err = decoder.Decode(&state); err != nil {
		return state, err
	}
	if state.Schema != 1 || !businessID.MatchString(state.RecordingID) || state.PTS == 0 || state.Size < 1 || state.Size > 5242880 ||
		!digest(state.SHA256) || len(state.RequestID) > 64 || len(state.MediaRef) > 256 || len(state.ExpiresAt) > 64 ||
		state.Attempts < 0 || state.Attempts > 3 || len(state.Result) > 2048 {
		return state, errors.New("cover state outside bounds")
	}
	if decoder.Decode(&struct{}{}) != io.EOF {
		return state, errors.New("cover state has trailing data")
	}
	if state.RequestTS < 0 || state.RequestTS > MaxUTCUS/1000000 || state.NextAt < 0 || state.NextAt > MaxUTCUS/1000000 {
		return state, errors.New("cover state timestamp outside bounds")
	}
	if state.RequestID != "" && (len(state.RequestID) != 38 || !strings.HasPrefix(state.RequestID, "cover-") || state.RequestTS < MinUTCUS/1000000) {
		return state, errors.New("invalid persisted cover request identity")
	}
	if state.ExpiresAt != "" {
		if _, err := time.Parse(time.RFC3339Nano, state.ExpiresAt); err != nil {
			return state, errors.New("invalid persisted cover expiry")
		}
	}
	if strings.Contains(state.MediaRef, "://") || strings.ContainsAny(state.MediaRef, "?\r\n\x00") {
		return state, errors.New("cover resource must not contain credentials")
	}
	if len(state.Result) > 0 {
		if err := validateCoverOutcome(state); err != nil {
			return state, err
		}
	} else if state.ResultSent || state.Done || state.Attempts != 0 {
		return state, errors.New("cover terminal state without a result")
	}
	return state, nil
}

// validateCoverOutcome 不允许磁盘状态伪装另一种业务事件或媒体用途。
// 成功和失败字段分别检查，thumbnail 结果不能夹带视频覆盖。
func validateCoverOutcome(state CoverState) error {
	var event struct {
		Event     string `json:"eventId"`
		Message   string `json:"messageId"`
		Kind      string `json:"eventType"`
		Timestamp int64  `json:"timestamp"`
		Params    struct {
			Recording string  `json:"recordingId"`
			Type      string  `json:"mediaType"`
			Status    string  `json:"status"`
			Ref       *string `json:"mediaRef,omitempty"`
			Reason    *string `json:"reason,omitempty"`
		} `json:"params"`
	}
	if cubee.DecodeJSON(state.Result, &event) != nil || event.Event != "mediaUploadCompleted" || event.Kind != "info" ||
		len(event.Message) < 1 || len(event.Message) > 100 || event.Timestamp < MinUTCUS/1000 || event.Timestamp > MaxUTCUS/1000 ||
		event.Params.Recording != state.RecordingID || event.Params.Type != "thumbnail" {
		return errors.New("invalid persisted thumbnail result")
	}
	params := event.Params
	if params.Status == "success" {
		if params.Ref == nil || *params.Ref == "" || *params.Ref != state.MediaRef || params.Reason != nil {
			return errors.New("invalid thumbnail success fields")
		}
	} else if params.Status == "failure" {
		if params.Ref != nil || params.Reason == nil || len(*params.Reason) < 1 || len(*params.Reason) > 256 {
			return errors.New("invalid thumbnail failure fields")
		}
	} else {
		return errors.New("invalid thumbnail result status")
	}
	return nil
}

// writeCover 以临时快照原子替换，任何 Sync 失败都向上传播。
// 调用者不能使用绝对路径或外部文件名。
// 调用方必须已经持有自己的目录描述符。
// 不在这里创建挂载点或选择另一块介质。
// 元数据编码后再次核对总字节数。
// 临时名称只能对应当前录像身份。
// 任何遗留临时项都不作为成功状态读取。
// 同步错误不允许发布半份状态。
// 原子替换成功后继续同步父目录。
// 调用者仍负责释放目录和其他句柄。
// 该函数不写入或修改媒体原始数据。
func writeCover(dir directory, id string, state CoverState) error {
	data, err := json.Marshal(state)
	if err != nil || len(data) > 8192 {
		return errors.New("cover state exceeds budget")
	}
	temp := id + ".cover.tmp"
	if err = dir.Remove(temp); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	file, err := dir.Open(temp, true)
	if err != nil {
		return err
	}
	_, err = file.Write(data)
	if err == nil {
		err = file.Sync()
	}
	closed := file.Close()
	if err != nil || closed != nil {
		return errors.Join(err, closed)
	}
	if err = dir.Rename(temp, id+".cover", true); err != nil {
		return err
	}
	return dir.Sync()
}

var (
	// ErrCoverWaitingCoverage 表示图片在活动段尚未同步的尾部，下一次提交可重新核对。
	ErrCoverWaitingCoverage = errors.New("cover frame waiting for recording coverage")
	// ErrCoverAfterSegment 表示图片晚于已完成段，可尝试同一事件的下一物理段。
	ErrCoverAfterSegment = errors.New("cover frame after recording segment")
	// ErrCoverOutside 表示图片早于本段，或落入已知录像缺口。
	ErrCoverOutside = errors.New("cover timestamp outside real recording coverage")
)

// containsCoverPTS 按采集时钟查询真实分片，右端点属于后继片段。
func containsCoverPTS(index Index, pts uint64) bool {
	if pts < index.CaptureStartUS {
		return false
	}
	offset := pts - index.CaptureStartUS
	for _, fragment := range index.Fragments {
		if fragment.StartUS <= offset && offset < fragment.EndUS {
			return true
		}
	}
	return false
}

// eventCoverCoverage 对事件封面先确定物理归属。预录和输入中断可能留下多个物理段，
// 在录像写者提交前，不能从逻辑事件起止时间推断图片所在的片段。
func eventCoverCoverage(index Index, pts uint64) error {
	if containsCoverPTS(index, pts) {
		return nil
	}
	if pts < index.CaptureStartUS || pts-index.CaptureStartUS < uint64(index.EndUTCUS-index.StartUTCUS) {
		return ErrCoverOutside
	}
	if index.Complete {
		return ErrCoverAfterSegment
	}
	return ErrCoverWaitingCoverage
}

// SaveCover 仅在原录像仍存在且抓图确实属于该采集代际时保存。
// 早于视频首帧的图片不能绑定，最终结束边界在上传前再次核对。
// notice 来自录像工作者已解析的真实 IDR。
// 图片归调用者所有，函数返回后不再借用该切片。
// 标准 JPEG 头解析必须与预期尺寸范围匹配。
// 图像大小不能由服务端响应任意放宽。
// 打开目录时重新核对真实挂载和卡身份。
// 读取的录像业务身份必须与通知一致。
// 已经存在的封面不重复抓取或替换。
// 缓存清理只作用于本应用受管状态。
// 没有待发结果的孤立状态可以回收。
// 仍有未确认结果的状态不能因视频缺失被清除。
// 本次图片写入使用排他创建，禁止覆盖其他内容。
// 文件同步和元数据发布分别检查。
// 摘要在实际图片字节上计算。
// 抓图失败不创建伪造空封面。
// 本函数只缓存图片，不宣布后端已关联封面。
func SaveCover(options storage.Options, notice Index, pts uint64, data []byte) error {
	return new(Catalog).SaveCover(options, notice, pts, data)
}

// SaveCover 在持久状态可见后通知轮询器，断电后的发现由首次目录扫描负责。
func (c *Catalog) SaveCover(options storage.Options, notice Index, pts uint64, data []byte) error {
	if !recordID.MatchString(notice.ID) || !businessID.MatchString(notice.RecordingID) || pts == 0 || len(data) < 1 || len(data) > 5242880 {
		return errors.New("invalid recording cover")
	}
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return err
	}
	defer dir.Close()
	return c.saveCover(dir, notice, pts, data)
}

// saveCover 校验此次抓图的物理归属并持久化，再唤醒同一挂载代际的上传队列。
func (c *Catalog) saveCover(dir directory, notice Index, pts uint64, data []byte) error {
	c.coverCommit.Lock()
	defer c.coverCommit.Unlock()
	index, err := readIndex(dir, notice.ID)
	if err != nil {
		return err
	}
	if index.RecordingID != notice.RecordingID {
		return errors.New("cover recording generation changed")
	}
	if index.Mode == "events" {
		if err = eventCoverCoverage(index, pts); err != nil {
			return err
		}
	} else if pts < index.CaptureStartUS {
		return ErrCoverOutside
	}
	config, err := jpeg.DecodeConfig(bytes.NewReader(data))
	if err != nil || config.Width < 1 || config.Height < 1 || config.Width > 1920 || config.Height > 1080 {
		return errors.New("invalid JPEG cover")
	}
	if _, err = readCover(dir, notice.ID); err == nil {
		return nil
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	// 缓存有固定条数上限；淘汰且无待发结果的旧状态可安全回收。
	if err = coverSpace(dir); err != nil {
		return err
	}
	// JPEG 完整同步后才发布 .cover，读取者不会从半张图片开始上传。
	// 图片写入失败不创建成功状态，抓图也不会阻塞录像提交回调。
	// 留下的局部文件没有可信 cover 时不能作为上传候选。
	file, err := dir.Open(notice.ID+".jpg", true)
	if err != nil {
		return err
	}
	_, err = file.Write(data)
	if err == nil {
		err = file.Sync()
	}
	closed := file.Close()
	if err != nil || closed != nil {
		return errors.Join(err, closed)
	}
	sum := sha256.Sum256(data)
	state := CoverState{Schema: 1, RecordingID: notice.RecordingID, PTS: pts, Size: len(data), SHA256: hex.EncodeToString(sum[:])}
	if err := writeCover(dir, notice.ID, state); err != nil {
		return err
	}
	c.covers.touch(dir.Identity(), notice.ID)
	return nil
}

// Covers 每轮枚举后只返回最多八条候选，结果包含稳定分页游标。
// 即使视频已循环淘汰，也必须先补发已经产生的真实上传结果。
// 调用者提供的游标只用于稳定分页。
// 枚举项只接受受管后缀与受管 ID。
// 当前状态读取失败不会被当成默认成功。
// 尚未结束的录像不能进入新的上传阶段。
// 已完成且到达下次重试时刻的项才可尝试。
// 有未确认结果的项优先于新的尝试。
// 媒体已消失但仍有待发结果时保留该状态。
// 无媒体且无待发结果的状态可以安全摘除。
// 完整扫描只返回八个轻量候选。
// 读取过程中的取消始终传播给调用者。
// 没有全局扫描结果缓存随历史增长。
// 遍历完一轮后允许下一轮发现较早记录的新状态。
func Covers(ctx context.Context, options storage.Options, after string) ([]Cover, string, error) {
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return nil, after, err
	}
	defer dir.Close()
	var ids []string
	err = dir.Names(func(name string) error {
		if err := ctx.Err(); err != nil {
			return err
		}
		if strings.HasSuffix(name, ".cover") {
			id := strings.TrimSuffix(name, ".cover")
			if recordID.MatchString(id) && id > after {
				ids = append(ids, id)
			}
		}
		if len(ids) > 16384 {
			return errors.New("cover scan capacity exceeded")
		}
		return nil
	})
	if err != nil {
		return nil, after, err
	}
	sort.Strings(ids)
	var batch []Cover
	cursor := after
	for i, id := range ids {
		if i >= 8 {
			return batch, cursor, nil
		}
		cursor = id
		if err := ctx.Err(); err != nil {
			return nil, cursor, err
		}
		cover, _, err := inspectCover(dir, id)
		if err != nil {
			return nil, cursor, err
		}
		if cover != nil {
			batch = append(batch, *cover)
		}
	}
	return batch, "", nil
}

// ReadCoverImage 上传前再次检查最终录像覆盖、长度、摘要和 JPEG 格式。
// 不允许仅凭封面存在就增加本地或云端视频区间。
// 只允许上传仍有可验证录像事实的图片。
// 图片 PTS 必须落入某个真实可播分片。
// 逻辑总边界本身不能证明图片时间有效。
// 文件实际长度必须等于申请时的长度。
// 摘要必须与原始保存状态一致。
// 重新解析 JPEG 头防止缓存格式被替换。
// 文件描述符只属于本次读取并及时关闭。
// 返回的图片切片由上传工作者独立持有。
// 上传期间循环删除不影响已取得的自有字节。
// 本函数不生成新的录像来源或检测事实。
func ReadCoverImage(options storage.Options, cover Cover) ([]byte, error) {
	if cover.Index == nil {
		return nil, errors.New("cover video no longer retained")
	}
	// 片段总起止可能含缺口，必须逐个检查实际 GOP 才能建立封面归属。
	// 时间比较保持微秒精度，不能先转毫秒后把边界外图片并入录像。
	// 校验只读取已有索引，不补造新的媒体范围或检测结果。
	if !containsCoverPTS(*cover.Index, cover.State.PTS) {
		return nil, ErrCoverOutside
	}
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return nil, err
	}
	defer dir.Close()
	file, err := dir.Open(cover.FileID+".jpg", false)
	if err != nil {
		return nil, err
	}
	data, err := io.ReadAll(io.LimitReader(file, int64(cover.State.Size)+1))
	closed := file.Close()
	sum := sha256.Sum256(data)
	if err != nil || closed != nil || len(data) != cover.State.Size || hex.EncodeToString(sum[:]) != cover.State.SHA256 {
		return nil, errors.New("cover content changed")
	}
	if _, err = jpeg.DecodeConfig(bytes.NewReader(data)); err != nil {
		return nil, errors.New("cover JPEG metadata invalid")
	}
	return data, nil
}

// UpdateCover 保存已受理请求或真实最终结果，包含结果时允许媒体已被淘汰。
// 元数据不含签名 URL，结果的业务身份由设备发送者一次性冻结。
// 输入同时核对本地文件名和逻辑业务身份。
// 只保存非秘密状态，不接收上传 URL 参数。
// 包含最终结果的状态允许在视频已淘汰后保存。
// 这保证已产生的关键结果不会因回收而遗失。
// 目录身份每次更新都重新核对。
// 失败保持原已发布快照作为恢复依据。
func UpdateCover(options storage.Options, id string, state CoverState) error {
	if !recordID.MatchString(id) || !businessID.MatchString(state.RecordingID) {
		return errors.New("invalid cover update identity")
	}
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return err
	}
	defer dir.Close()
	return writeCover(dir, id, state)
}

// coverSpace 大多只枚举文件名。足额才复核孤儿，离线录像也能回收已无媒体的封面。
// 单个未确认结果依然占一条配额，不能为了继续抓图删除它。
func coverSpace(dir directory) error {
	var names []string
	err := dir.Names(func(name string) error { // 普通切段只列名字，已有索引的分片列表不会被解码。
		id, ok := strings.CutSuffix(name, ".cover")
		if ok && recordID.MatchString(id) {
			if len(names) >= 16384 {
				return errors.New("cover cache capacity exceeded")
			}
			names = append(names, id)
		}
		return nil
	})
	if err != nil || len(names) < 16384 { // 未达容量上限时无需触碰任何历史媒体索引。
		return err
	}
	for _, id := range names {
		file, err := dir.Open(id+".idx", false)
		if err == nil {
			if err = file.Close(); err != nil {
				return err
			}
			continue
		}
		if !errors.Is(err, os.ErrNotExist) { // 挂载或介质错误不能授权清理此项。
			return err
		}
		// 复用相同的结果保护和幂等删除路径；至少释放一项即可排他创建新状态。
		_, removed, err := inspectCover(dir, id)
		if err != nil {
			return err
		}
		if removed {
			return nil
		}
	}
	return errors.New("cover cache capacity exhausted")
}
