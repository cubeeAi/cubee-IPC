// 封面采集和云端传输的寿命与实时录像分别管理。
// 采集只能使用已经运行的媒体服务，不能偷偷启动摄像头。
// 通知队列最多八条，队列满时允许本段没有封面。
// 网络不可用不能阻塞媒体回调或持有厂商帧引用。
// 设备根退出会取消抓图等待，工作者数量不会按录像段增加。
// 请求身份在首次发送前持久保存，重启后可以恢复原申请。
// 资源身份只表示预留，不表示封面已生效。
// 上传成功结果使用原 recordingId 与返回 mediaRef。
// 失败结果必须省略 mediaRef，并携带稳定原因码。
// 成功和失败都不能带视频 ranges。
// 结果报文的 messageId 和 timestamp 在生成时一次性冻结。
// 可靠发送失败后恢复原结果，不重新制造业务身份。
// PUBACK 只允许推进本地结果发送状态。
// 后端核验和客户端封面可见性不由本模块假定。
// 失败不会删除平台以前已确认的成功封面。
// 每张图片失败最多重试三次，重试有明确时间间隔。
// 过期重申使用新 reqId，不能给相同请求延长授权。
// 相同请求返回不同 mediaRef 时拒绝继续上传。
// 上传前再次核对本地图片的长度、格式、摘要和录像时间归属。
// 视频已被淘汰时不再为它发起新的图片上传。
// 已经形成的最终结果仍要在视频删除后可靠补报。
// HTTP 连接数、总时长和响应读取量都有固定上限。
// 签名地址与头不会写进结果、属性或录像索引。
// 真实 COS 实传需要隔离配置与另行验收，内存传输测试不代替实传。
// 封面采集和上传各有固定工作者；SDK 回调不等待磁盘或网络。
// 缺少显式 COS 主机授权时不采集待上传图片，功能保持关闭。
package device

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"log/slog"
	"net"
	"net/http"
	"time"
)

// randomCoverID 仅为新操作产生身份，已有重试沿用持久原值。
// 身份不包含设备密钥、租户和媒体内容。
// 随机源失败必须中止新业务动作。
// 调用者在重试时应读取已有身份而非再次调用。
// 返回值适合正式 reqId/messageId 字符长度限制。
func randomCoverID() (string, error) {
	var data [16]byte
	if _, err := rand.Read(data[:]); err != nil {
		return "", err
	}
	return "cover-" + hex.EncodeToString(data[:]), nil
}

// queueCover 只投递有界通知，录像不等待 SDK、磁盘写入或网络。
func (l *liveCoordinator) queueCover(index recording.Index) {
	if len(l.allowedUploadHosts) == 0 {
		return
	}
	select {
	case l.thumbnailJobs <- index:
	default:
		l.thumbnailDrops.Add(1)
	}
}

// coverCapture 只由抓图工作者持有。逻辑事件跨段时保留一张尚待核对的 JPEG，
// 按实际 PTS 绑定到其中一个物理段。下一逻辑事件不会继承前一事件的字节或状态。
type coverCapture struct {
	eventID, fileID string
	attempts        int
	saved           bool
	pts             uint64
	jpeg            []byte
}

// observe 用提交通知推进事件封面。每个物理段最多抓两次，成功后忽略该逻辑事件后续通知。
func (c *coverCapture) observe(ctx context.Context, index recording.Index,
	snapshot func(context.Context) (uint64, []byte, error), save func(recording.Index, uint64, []byte) error,
) error {
	if index.Mode != "events" {
		*c = coverCapture{}
		pts, data, err := snapshot(ctx)
		if err != nil {
			return fmt.Errorf("snapshot: %w", err)
		}
		return save(index, pts, data)
	}
	if c.eventID != index.RecordingID {
		*c = coverCapture{eventID: index.RecordingID}
	}
	if c.saved {
		return nil
	}
	if c.fileID != index.ID {
		c.fileID, c.attempts = index.ID, 0
	}
	for {
		if c.jpeg != nil {
			err := save(index, c.pts, c.jpeg)
			switch {
			case err == nil:
				c.jpeg, c.saved = nil, true
				return nil
			case errors.Is(err, recording.ErrCoverWaitingCoverage), errors.Is(err, recording.ErrCoverAfterSegment):
				return nil // 录像末端或下一物理段尚不可证实，保留原始 PTS 和图片。
			case errors.Is(err, recording.ErrCoverOutside):
				c.jpeg = nil // 已知缺口或图片早于当前段。活动段仍可用剩余次数抓一张。
			default:
				c.jpeg = nil
				return fmt.Errorf("save: %w", err)
			}
		}
		if index.Complete || c.attempts >= 2 || ctx.Err() != nil {
			return nil
		}
		c.attempts++
		pts, data, err := snapshot(ctx)
		if err != nil {
			if c.attempts < 2 && ctx.Err() == nil {
				continue // 两次调用共用同一通知的截止时间，超时后不再启动 SDK。
			}
			return fmt.Errorf("snapshot: %w", err)
		}
		c.pts, c.jpeg = pts, data
	}
}

// captureCovers 只从已运行的媒体进程抓图。每条通知共用三秒的抓图预算；TF 与 SDK
// 操作均留在后台工作者，录像提交回调只发送消息。
func (l *liveCoordinator) captureCovers(ctx context.Context) {
	if len(l.allowedUploadHosts) == 0 {
		return
	}
	options, err := l.recordingConfig.Options(l.recordingRoot)
	if err != nil {
		return
	}
	var capture coverCapture
	save := func(index recording.Index, pts uint64, jpeg []byte) error {
		return l.catalog.SaveCover(options.Storage, index, pts, jpeg)
	}
	for {
		select {
		case <-ctx.Done():
			return
		case index := <-l.thumbnailJobs:
			if dropped := l.thumbnailDrops.Swap(0); dropped != 0 {
				slog.Warn("recording cover notices dropped", "count", dropped)
			}
			work, cancel := context.WithTimeout(ctx, 3*time.Second)
			err := capture.observe(work, index, l.camera.Snapshot, save)
			cancel()
			if err != nil && ctx.Err() == nil {
				slog.Warn("recording cover capture failed", "recording_id", index.RecordingID, "file_id", index.ID, "error", err)
			}
		}
	}
}

// uploadOutcome 只描述 thumbnail，成功和失败字段互斥，不存在 ranges。
type uploadOutcome struct {
	RecordingID string `json:"recordingId"`
	MediaType   string `json:"mediaType"`
	Status      string `json:"status"`
	MediaRef    string `json:"mediaRef,omitempty"`
	Reason      string `json:"reason,omitempty"`
}

// finishCover 冻结真实尝试的结果，重发保留身份与时间，最多三次失败尝试。
// 每次真实结果生成独立消息身份。
// 原 recordingId 保持不变，不创建第二条录像。
// 成功引用必须来自本次申请返回的资源。
// 失败主动去掉 mediaRef，不能残留旧成功字段。
// 结果时间记录实际尝试结束时刻。
// 重传使用保存好的 Result 原字节。
// ResultSent 在新结果生成时重新置为未确认。
// 结束标志只约束本地后续尝试，不代表后端业务核验状态。
// 有界重试不会覆盖尚未确认的上一结果。
// 该函数不执行 MQTT 发布或修改录像覆盖。
func finishCover(state *recording.CoverState, reason string) error {
	id, err := randomCoverID()
	if err != nil {
		return err
	}
	outcome := uploadOutcome{RecordingID: state.RecordingID, MediaType: "thumbnail", Status: "success", MediaRef: state.MediaRef}
	if reason != "" {
		outcome.Status = "failure"
		outcome.MediaRef = ""
		outcome.Reason = reason
	}
	state.Result, err = json.Marshal(struct {
		Event     string        `json:"eventId"`
		Message   string        `json:"messageId"`
		Type      string        `json:"eventType"`
		Timestamp int64         `json:"timestamp"`
		Params    uploadOutcome `json:"params"`
	}{"mediaUploadCompleted", id, "info", time.Now().UnixMilli(), outcome})
	state.ResultSent = false
	state.Attempts++
	state.Done = reason == "" || state.Attempts >= 3
	state.NextAt = time.Now().Add(time.Duration(state.Attempts) * 30 * time.Second).Unix()
	return err
}

// sendCovers 优先补发已冻结结果，随后申请并上传有界候选。
// TLS 使用系统信任链；重定向明确禁止；每次 PUT 都检查显式 COS 主机。
// 每轮候选数量由磁盘分页接口限制。
// 优先发送已有结果，不能先用新尝试覆盖旧结果。
// 成功发送之后才持久设置 ResultSent。
// 没有真实可验证图片的候选只能产生失败事实。
// 请求身份在第一次发布前写入磁盘。
// 重新申请过期地址时旧资源身份不能被沿用为新预留。
// 同一请求返回冲突资源时拒绝 PUT。
// 授权头只在 grant 局部变量和 HTTP 请求内存在。
// HTTP 传输连接数和空闲连接数均有独立限制。
// 每次尝试同时受连接上下文和操作总预算约束。
// 失败最多产生一个冻结结果。
// 状态写入失败立即退出本批，等待后续恢复。
// 函数不打印网络错误对象，以免包含签名地址。
// 视频在发送过程中被淘汰，不等于可以丢掉已产生结果。
// 返回游标只服务于本地公平扫描。
// 不会自行添加视频上传、下载或回放接口。
func (l *liveCoordinator) sendCovers(ctx context.Context, client mqtt.Client) {
	if len(l.allowedUploadHosts) == 0 {
		return
	}
	options, err := l.recordingConfig.Options(l.recordingRoot)
	if err != nil {
		return
	}
	batch, err := l.catalog.PendingCovers(ctx, options.Storage)
	if err != nil && ctx.Err() == nil {
		// 只输出阶段；具体错误可以带本地路径，且坏项仍将在后续轮次复核。
		slog.Debug("recording cover candidates unavailable")
	}
	if len(batch) == 0 {
		return
	}
	transport := &http.Transport{Proxy: nil, DialContext: (&net.Dialer{Timeout: 5 * time.Second}).DialContext, TLSHandshakeTimeout: 5 * time.Second, ResponseHeaderTimeout: 10 * time.Second, MaxConnsPerHost: 1, MaxIdleConns: 1, IdleConnTimeout: 15 * time.Second}
	defer transport.CloseIdleConnections()
	uploader := &http.Client{Transport: transport, Timeout: 20 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	for _, cover := range batch {
		// 状态是这轮分页的独立副本；每次推进先写原子快照再转下一步。
		// 视频清理可以与发送交错，读取图片时还会重新核对索引和真实 PTS。
		// 已形成的最终结果不再依赖图片存在，因此优先可靠补报。
		state := cover.State
		if len(state.Result) > 0 && !state.ResultSent {
			send, cancel := context.WithTimeout(ctx, 5*time.Second)
			err = client.Publish(send, mqtt.Message{Topic: l.topics.Event, Payload: state.Result, QoS: 1})
			cancel()
			if err != nil {
				return
			}
			state.ResultSent = true
			if recording.UpdateCover(options.Storage, cover.FileID, state) != nil {
				return
			}
			continue
		}
		// 终态仍可能有上一轮待发结果，因此这个判断必须位于补报分支之后。
		// 成功上传不会自动启动视频云存储，Done 只结束本张 thumbnail 的尝试。
		// 后端对象核验与 UI 关联由正式合同处理，设备不预先宣称可见。
		if state.Done {
			continue
		}
		data, err := recording.ReadCoverImage(options.Storage, cover)
		if err != nil {
			if finishCover(&state, "LOCAL_COVER_UNAVAILABLE") == nil {
				_ = recording.UpdateCover(options.Storage, cover.FileID, state)
			}
			continue
		}
		// 签名地址本身不持久化，重连先用原 reqId 重新取得同一授权结果。
		// 只有已经确认期限到达，才换新请求身份并清空旧非秘密资源引用。
		// 申请被拒绝或暂时超时不会以当前时间偷偷更新原 RequestTS。
		expiry, expiryErr := time.Parse(time.RFC3339Nano, state.ExpiresAt)
		if state.RequestID == "" || (expiryErr == nil && !expiry.After(time.Now())) {
			// 过期地址重新申请时更换 reqId，原请求本身不能续期。
			state.RequestID, err = randomCoverID()
			state.RequestTS = time.Now().Unix()
			state.MediaRef = ""
			state.ExpiresAt = ""
			if err != nil || recording.UpdateCover(options.Storage, cover.FileID, state) != nil {
				return
			}
		}
		work, cancel := context.WithTimeout(ctx, 35*time.Second)
		grant, err := l.requestUploadGrant(work, client, state)
		reason := "UPLOAD_URL_UNAVAILABLE"
		if errors.Is(err, errUploadExpired) {
			state.ExpiresAt = grant.ExpiresAt
			reason = "UPLOAD_URL_EXPIRED"
		}
		if err == nil {
			if state.MediaRef != "" && state.MediaRef != grant.MediaRef {
				reason = "UPLOAD_RESOURCE_CONFLICT"
			} else {
				state.MediaRef = grant.MediaRef
				state.ExpiresAt = grant.ExpiresAt
				if recording.UpdateCover(options.Storage, cover.FileID, state) == nil {
					reason = putCover(work, uploader, grant, data, l.allowedUploadHosts)
				}
			}
		}
		cancel()
		if finishCover(&state, reason) != nil || recording.UpdateCover(options.Storage, cover.FileID, state) != nil {
			return
		}
	}
	return
}
