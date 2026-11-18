// 上传是本期用户明确授权的缩略图流程，不包含云录像。
// 默认配置没有目的地主机，因此功能保持关闭。
// 允许的主机集合只能由设备配置提供。
// 平台响应可以选择集合内地址，但不能扩大该集合。
// 白名单匹配完整桶主机名，不使用模糊后缀匹配。
// HTTPS 校验不能代替目的地授权，两项都必须满足。
// URL 用户信息、非标准端口和 fragment 都不接纳。
// 签名 URL 只在当前请求与 HTTP 操作寿命内使用。
// 协议和 HTTP 错误不向普通日志传播原始地址。
// 地址申请复用既有 MQTT req/resp，不走 cmd/ack。
// 请求的五个输入固定来自真实封面及原录像身份。
// 设备不能在请求中自行指定租户、桶、对象 key 或权限。
// 上传申请占一个独立等待槽，给观看授权保留另一个槽。
// 登记等待入口早于发送，防止快速响应丢失。
// 同一申请的重试使用相同身份、时间和载荷。
// 成功响应仍必须匹配原请求类型与完成状态。
// 签名头数组受数量、名称和值的独立容量约束。
// Content-Length 必须等于实际 JPEG 字节数。
// Content-Type 必须对应设备实际生成的 JPEG。
// Host 头不能把请求转向另一主机。
// 传输级跳转和分块边界不允许由响应头任意改写。
// PUT 请求体就是图片原始字节，不采用 multipart 封装。
// HTTP 客户端禁止重定向，并保留系统 TLS 证书验证。
// 超时或非成功状态只能产生失败原因码。
// 真实 HTTP 成功只证明上传阶段完成，后端仍需验证对象后关联封面。
// 缩略图直传只允许配置中明确授权的 COS 桶域名。
// 不配置域名时不申请上传地址，也不发送任何真实图片。
package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"io"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"
)

// errUploadExpired 只表示已收到的签名到期事实，不包含地址。
var errUploadExpired = errors.New("upload grant expired")

// uploadGrant 在工作栈中短期拥有，URL 和签名头禁止持久化或记录日志。
type uploadGrant struct {
	// MediaRef 仅供本次录像关联，不能作为访问权限或 COS 对象路径。
	MediaRef string `json:"mediaRef"`
	// URL 包含短期签名；仅当前工作者借用，禁止写日志和持久状态。
	URL string `json:"uploadUrl"`
	// Method 本期只能是 PUT，不能采用 POST 或 multipart 兼容回退。
	Method string `json:"method"`
	// Headers 即使为空也必须显式存在，最多十六个且发送前严格校验。
	Headers []uploadHeader `json:"headers"`
	// ExpiresAt 是服务端给定的绝对期限，设备不能自行续期。
	ExpiresAt string `json:"expiresAt"`
}

// uploadHeader 原样保留签名值，发送前检查名称与 CR/LF 边界。
type uploadHeader struct {
	// Name 按 HTTP token 验证并对重复名称做不区分大小写的拒绝。
	Name string `json:"name"`
	// Value 原样用于签名请求，控制字符会在网络调用前被拒绝。
	Value string `json:"value"`
}

// uploadInput 显式包含五个必填输入，不接收设备或 COS 对象路径。
type uploadInput struct {
	// RecordingID 继承待上传图片的原录像身份，不生成新录像。
	RecordingID string `json:"recordingId"`
	// MediaType 当前只能为 thumbnail，未扩展视频上传合同。
	MediaType string `json:"mediaType"`
	// FileName 固定 cover.jpg，只用于合法后缀检查而非对象位置。
	FileName string `json:"fileName"`
	// ContentType 固定 image/jpeg，并与本地真实图片头一起验证。
	ContentType string `json:"contentType"`
	// Size 以实际字节数申请；服务端策略上限不能由 URL 响应放宽。
	Size int `json:"size"`
}

// validateUploadGrant 在 HTTP 请求前核对精确主机授权，禁止任意动态目的地。
// 只允许 HTTPS/443，不允许 URL 用户信息、fragment 和重定向。
// allowedHosts 来自本地显式配置，不从 grant 反推授权。
// 空授权集合必须在网络调用之前拒绝。
// URL 解析成功也不能跳过主机精确比较。
// 返回方法仅支持本期定义的 PUT。
// mediaRef 是非秘密资源身份，不是下载或上传地址。
// 头名称按 ASCII HTTP token 范围检查。
// 头值不能包含消息分割控制字符。
// 重复签名头会造成歧义，因此拒绝。
// 文件长度由实际 JPEG 字节确定。
// 到期时刻是绝对时间，不人为附加固定业务期限。
// 这里不修改服务端返回 URL、查询串或签名值。
// 检查失败只返回概括错误，不携带签名原文。
func validateUploadGrant(g uploadGrant, size int, now time.Time, hosts []string) error {
	u, err := url.Parse(g.URL)
	if err != nil || u.Scheme != "https" || u.User != nil || u.Fragment != "" || (u.Port() != "" && u.Port() != "443") ||
		len(g.URL) > 16384 || g.Method != "PUT" || len(g.MediaRef) < 1 || len(g.MediaRef) > 256 || len(g.Headers) > 16 || g.Headers == nil || strings.Contains(g.MediaRef, "://") || strings.ContainsAny(g.MediaRef, "?\r\n\x00") {
		return errors.New("invalid upload grant")
	}
	permitted := false
	for _, host := range hosts {
		if u.Hostname() == host {
			permitted = true
			break
		}
	}
	if !permitted {
		return errors.New("upload host not explicitly authorized")
	}
	expiry, err := time.Parse(time.RFC3339Nano, g.ExpiresAt)
	if err != nil {
		return errors.New("invalid upload expiry")
	}
	if !expiry.After(now) {
		return errUploadExpired
	}
	seen := map[string]bool{}
	for _, h := range g.Headers {
		name := strings.ToLower(h.Name)
		if name == "" || len(name) > 128 || len(h.Value) > 8192 || strings.ContainsAny(h.Value, "\r\n\x00") || seen[name] {
			return errors.New("invalid signed upload headers")
		}
		for _, c := range h.Name {
			if c < 33 || c > 126 || strings.ContainsRune("()<>@,;:\\\"/[]?={} ", c) {
				return errors.New("invalid HTTP header name")
			}
		}
		seen[name] = true
		if name == "content-length" && h.Value != strconv.Itoa(size) {
			return errors.New("upload size mismatch")
		}
		if name == "content-type" && h.Value != "image/jpeg" {
			return errors.New("upload MIME mismatch")
		}
		if name == "host" && h.Value != u.Host {
			return errors.New("upload host mismatch")
		}
		if name == "connection" || name == "transfer-encoding" {
			return errors.New("unsupported transport header")
		}
	}
	return nil
}

// requestUploadGrant 先注册响应槽，再按相同身份、时间和内容重试。
// 观看与上传各最多一个请求，上传不占用观看保留槽位。
// 请求载荷由固定结构生成，五个参数始终存在。
// 文件名只用于后缀校验，不包含本地路径。
// 业务录像身份来自当前封面状态。
// 请求时间在首次申请时冻结。
// 同次最多三次重投，不刷新原始时间。
// 响应等待通道只有一个槽位。
// 重复响应不能阻塞 MQTT 主循环。
// 正在等待的请求身份不能被另一条申请覆盖。
// 所有退出路径都移除响应注册。
// 连接取消立即结束等待，不继续产生新的授权。
// 只有正式 DONE 和成功标志同时满足才解析输出。
// 超时与服务端拒绝都不是上传成功。
// 过期事实另行返回，以便下一次使用新请求身份。
// 函数不执行图片 HTTP 发送。
func (l *liveCoordinator) requestUploadGrant(ctx context.Context, client mqtt.Client, state recording.CoverState) (uploadGrant, error) {
	var grant uploadGrant
	if len(l.allowedUploadHosts) == 0 {
		return grant, errors.New("thumbnail upload disabled")
	}
	packet, err := json.Marshal(struct {
		Schema  int         `json:"schemaVersion"`
		Type    string      `json:"type"`
		ID      string      `json:"reqId"`
		TS      int64       `json:"ts"`
		Payload uploadInput `json:"payload"`
	}{1, "getMediaUploadUrl", state.RequestID, state.RequestTS, uploadInput{state.RecordingID, "thumbnail", "cover.jpg", "image/jpeg", state.Size}})
	if err != nil {
		return grant, err
	}
	waiter := &liveRequest{kind: "getMediaUploadUrl", response: make(chan cubee.Envelope, 1)}
	l.requestMu.Lock()
	if _, exists := l.requests[state.RequestID]; exists {
		l.requestMu.Unlock()
		return grant, errors.New("upload request identity already pending")
	}
	if len(l.requests) >= 2 {
		l.requestMu.Unlock()
		return grant, errors.New("upload request capacity exhausted")
	}
	l.requests[state.RequestID] = waiter
	l.requestMu.Unlock()
	defer func() { l.requestMu.Lock(); delete(l.requests, state.RequestID); l.requestMu.Unlock() }()
	for attempt := 0; attempt < 3; attempt++ {
		if client.Publish(ctx, mqtt.Message{Topic: l.topics.Request, Payload: packet, QoS: 1}) != nil {
			return grant, errors.New("upload request publish failed")
		}
		timer := time.NewTimer(5 * time.Second)
		select {
		case <-ctx.Done():
			timer.Stop()
			return grant, ctx.Err()
		case response := <-waiter.response:
			timer.Stop()
			if response.OK == nil || !*response.OK || response.Code != "DONE" {
				return grant, errors.New("upload request rejected")
			}
			if cubee.DecodeJSON(response.Payload, &grant) != nil {
				return grant, errors.New("invalid upload response")
			}
			if err = validateUploadGrant(grant, state.Size, time.Now(), l.allowedUploadHosts); err != nil {
				return grant, err
			}
			return grant, nil
		case <-timer.C:
		}
	}
	return grant, errors.New("upload request timed out")
}

// putCover 再次检查显式域名授权后发送原始 JPEG，不发送 multipart。
// HTTP 错误可能带签名 URL，因此只返回稳定失败码。
// data 是调用者独立持有的图片字节。
// 调用前再次检查域名、期限和文件约束，防止校验后等待过期。
// 原始 Content-Type 与 Content-Length 不得与签名要求矛盾。
// Host 只能与 URL 的已授权主机一致。
// 设备不重新计算或修改 COS 签名。
// 克隆客户端后强制禁止重定向。
// 即使上层以后传入默认客户端，也不能跳转到集合外目的地。
// 请求体来自只读 byte reader，不包含任何本地帧头。
// 网络错误不能通过 error.String 泄漏完整 URL。
// 返回原因码不携带 HTTP 认证头或响应正文。
// 响应只读取有限字节后关闭。
// 所有非二百类状态都按失败处理。
// 函数不会把申请到 URL 视为上传已经完成。
func putCover(ctx context.Context, client *http.Client, g uploadGrant, data []byte, hosts []string) string {
	if validateUploadGrant(g, len(data), time.Now(), hosts) != nil {
		return "UPLOAD_URL_INVALID"
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodPut, g.URL, bytes.NewReader(data))
	if err != nil {
		return "UPLOAD_REQUEST_FAILED"
	}
	req.ContentLength = int64(len(data))
	req.Header.Set("Content-Type", "image/jpeg")
	for _, h := range g.Headers {
		switch strings.ToLower(h.Name) {
		case "content-length":
		case "host":
			req.Host = h.Value
		default:
			req.Header.Set(h.Name, h.Value)
		}
	}
	// 即使后续调用者传入默认客户端，本函数也不能跟随重定向。
	// 克隆的是客户端配置而非请求体，原上层客户端不会被本函数改写。
	// 即使重定向仍指向同一个 COS 域名也拒绝，签名只授权了原始请求。
	// Transport 保留标准 TLS 校验，未设置 InsecureSkipVerify。
	strictClient := *client
	strictClient.CheckRedirect = func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }
	response, err := strictClient.Do(req)
	if err != nil {
		if ctx.Err() != nil {
			return "UPLOAD_TIMEOUT"
		}
		return "UPLOAD_FAILED"
	}
	defer response.Body.Close()
	_, _ = io.Copy(io.Discard, io.LimitReader(response.Body, 4096))
	if response.StatusCode < 200 || response.StatusCode >= 300 {
		return "UPLOAD_HTTP_ERROR"
	}
	return ""
}
