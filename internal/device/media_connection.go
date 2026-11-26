package device

import (
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

// mediaUTCMillis 是回放授权采用的规范 UTC 格式。
const mediaUTCMillis = "2006-01-02T15:04:05.000Z"

// mediaConnection 表示启动命令信封顶层的短期入房授权。
// 指针区分缺少作用域、音频许可与合法的零通道、false。
// SessionCredentials 保留通用入房字段，但用途由 Purpose 单独验证。
// ViewerIdentity 来自 Core 冻结的精确观看者，不接受客户端自报。
// ActiveUntil 限制已连接会话，区别于 Token 的新入房有效期。
// Source 与 StorageID 必须匹配已接纳的原命令。
// Channel 为指针，缺字段不能被解释成合法通道零。
// AudioAllowed 为指针，缺授权不能被解释成 false 后继续。
// 整个结构只在后台短期持有，不写持久 journal 或状态快照。
type mediaConnection struct {
	cubee.SessionCredentials
	Purpose        string `json:"purpose"`
	ViewerIdentity string `json:"viewerIdentity"`
	ActiveUntil    string `json:"activeUntil"`
	Source         string `json:"source"`
	StorageID      string `json:"storageId"`
	Channel        *int   `json:"channel"`
	AudioAllowed   *bool  `json:"audioAllowed"`
}

// commandMediaConnection 在占用媒体资源前检查 MQTT 下发的会话授权。
// 设备身份和房间名从本地设备 ID 与业务 session 推导，不从 Token 中获取。
// LiveKit 入房时继续验证 Token 签名及实际房间和参与者身份；拒绝回执只携带稳定错误码。
func (l *liveCoordinator) commandMediaConnection(e cubee.Envelope, session string) (mediaConnection, string) {
	var conn mediaConnection
	if cubee.DecodeJSON(e.MediaConnection, &conn) != nil ||
		conn.SessionID != session || conn.Room != "ipc/"+l.id+"/"+session ||
		conn.Identity != "device:"+l.id || !hasJWTParts(conn.Token) {
		return mediaConnection{}, "BAD_PAYLOAD"
	}
	now := time.Now()
	expiry, err := time.Parse(time.RFC3339, conn.ExpiresAt)
	if err != nil || expiry.After(now.Add(3*time.Minute)) {
		return mediaConnection{}, "BAD_PAYLOAD"
	}
	if !expiry.After(now) {
		return mediaConnection{}, "TIMEOUT"
	}
	if rtc.ValidateCredentials(conn.SessionCredentials) != nil {
		return mediaConnection{}, "BAD_PAYLOAD"
	}
	// 直播基础凭据也允许标明用途；回放必须提供完整的独立读取授权。
	if e.Type == "startLive" {
		if conn.Purpose != "" && conn.Purpose != "live" ||
			conn.Source != "" || conn.StorageID != "" || conn.Channel != nil || conn.AudioAllowed != nil ||
			conn.ViewerIdentity != "" && !audio.ValidViewer(conn.ViewerIdentity, session) {
			return mediaConnection{}, "BAD_PAYLOAD"
		}
		if conn.ActiveUntil != "" {
			until, err := time.Parse(time.RFC3339, conn.ActiveUntil)
			if err != nil {
				return mediaConnection{}, "BAD_PAYLOAD"
			}
			if !until.After(now) {
				return mediaConnection{}, "TIMEOUT"
			}
		}
	}
	return conn, ""
}

// hasJWTParts 检查 JWT 三段均有内容。签名和权限只由 LiveKit 验证。
func hasJWTParts(token string) bool {
	header, rest, found := strings.Cut(token, ".")
	payload, signature, split := strings.Cut(rest, ".")
	return found && split && header != "" && payload != "" && signature != "" && !strings.Contains(signature, ".")
}

// matchesPlayback 确认凭据授权的是本次回放和同一份本地副本。
// 观看有效期独立于入房 Token；控制器在到期时停止读取、退房并释放观看槽。
func (c mediaConnection) matchesPlayback(scope playbackAdmission) bool {
	expiry, err := time.Parse(mediaUTCMillis, c.ExpiresAt)
	until, untilErr := time.Parse(mediaUTCMillis, c.ActiveUntil)
	return err == nil && expiry.UTC().Format(mediaUTCMillis) == c.ExpiresAt &&
		untilErr == nil && until.UTC().Format(mediaUTCMillis) == c.ActiveUntil && until.After(time.Now()) &&
		c.Purpose == "playback" && c.Source == scope.Source && c.StorageID == scope.StorageID &&
		c.Channel != nil && *c.Channel == scope.Channel && c.AudioAllowed != nil &&
		audio.ValidViewer(c.ViewerIdentity, c.SessionID)
}
