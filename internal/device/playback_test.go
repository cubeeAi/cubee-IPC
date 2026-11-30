// 回放命令回归复用真实持久日志，不启动网络、采集或格式化。
// 测试区别接单、控制房间就绪与清理完成，不用模拟帧证明实板播放。
package device

import (
	"context"
	"encoding/json"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// playbackWatch 在唯一观看槽放入已存在的测试回放，不启动后台。
// 取消和最终结束事件由用例分别驱动，用于验证确认时序。
// 只建立与生产观看相同的上下文和作用域值。
// 没有 camera 句柄，因此任何误启动现场采集都会暴露为测试失败。
// started 保持 false，防止清理等待不存在的媒体后台。
// 本 helper 不伪造运行中的 SDK 房间或服务端 Token。
// 测试调用者拥有 cancel，退出时必须执行。
// starts 与 stops 列表仍由真实 command 和 handle 更新。
func playbackWatch(l *liveCoordinator, session string) *liveWatch {
	ctx, cancel := context.WithCancel(l.root)
	w := &liveWatch{session: session, playback: &playbackAdmission{Source: "local", StorageID: "sd0", Channel: 0}, ctx: ctx, cancel: cancel, done: make(chan struct{})}
	l.watch = w
	return w
}

// TestPlaybackAdmissionUsesSharedWatchSlot 验证回放与直播共用容量。
// 只能合并同一作用域的回放，不能从新 reqId 改变通道、存储或用途。
// 先占用唯一观看槽，再投递同一回放的另一条启动请求。
// 合并只能增加启动等待者，不能新增后台读取或网络任务。
// 不同回放会话与直播都必须在该槽占用期间返回 BUSY。
// 缺失通道不能被零值默认成已授权通道。
// 合法但尚未实现的其他通道应明确拒绝。
// 另一 storageId 不能被静默映射为当前 TF。
// 用真实 prepared 事件推进持久 ACK，而非直接修改缓存。
// 控制房间就绪以后，同作用域重复建会可以完成。
// 结果不要求读取或发布媒体首帧，区别于原 startLive 边界。
// 测试不会向现场发出录制或采音命令。
// 所有 ACK 检查 reqId、成功位与阶段码。
// 唯一槽始终保持同一个 watch 对象。
func TestPlaybackAdmissionUsesSharedWatchSlot(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	w := playbackWatch(l, "ps-one")
	defer w.cancel()
	requireLiveCommand(t, l, f, viewingCommand("matching", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":0}`), "ACCEPTED")
	if len(w.starts) != 1 || w.started {
		t.Fatal("existing playback started another worker")
	}
	requireLiveCommand(t, l, f, viewingCommand("other", "startPlayback", `{"sessionId":"ps-two","source":"local","storageId":"sd0","channel":0}`), "BUSY")
	requireLiveCommand(t, l, f, viewingCommand("live", "startLive", `{"sessionId":"ls-other"}`), "BUSY")
	requireLiveCommand(t, l, f, liveCommand("missing-channel", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0"}`), "BAD_PAYLOAD")
	requireLiveCommand(t, l, f, liveCommand("wrong-channel", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":1}`), "UNSUPPORTED")
	requireLiveCommand(t, l, f, liveCommand("wrong-storage", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd1","channel":0}`), "STORAGE_ABSENT")
	// 就绪确认只对应控制房间，不要求为了测试伪造媒体首帧。
	if err := l.handle(context.Background(), f, liveEvent{kind: "prepared", session: w.session}); err != nil {
		t.Fatal(err)
	}
	if l.journal.find("matching").Pending || !w.prepared {
		t.Fatal("prepared playback did not finish admission")
	}
	requireLiveCommand(t, l, f, viewingCommand("ready-again", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":0}`), "DONE")
}

// TestPlaybackStopWaitsForCleanup 验证 stopPlayback 不能提前释放观看槽。
// 错用途和旧 session 的停止不会中断当前回放，重复请求重放原阶段。
// 先证明同 session 的 stopLive 不能取消回放用途。
// 旧 session 的 stopPlayback 幂等成功，但当前上下文必须仍有效。
// 匹配停止只能先回 ACCEPTED，观看槽此时必须保留。
// 同一停止请求原包重投应得到相同字节。
// 取消请求已发出不等于完成，所以测试单独推进 done 和 ended。
// 只有 ended 之后才允许从 journal 重放 DONE。
// 结束身份必须落入持久关闭集合，防止新的 reqId 重新打开。
// 这验证的是异步清理协议，不依赖模拟等待耗时。
// 测试不调用不存在的 camera，也不吞掉后台失败。
// 结束后不改变 Recorder、采音或其他全局配置。
// 停止请求与启动请求有各自独立的业务身份。
// 旧请求不能因新观看准备而重新产生副作用。
func TestPlaybackStopWaitsForCleanup(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	w := playbackWatch(l, "ps-one")
	defer w.cancel()
	requireLiveCommand(t, l, f, liveCommand("wrong-purpose", "stopLive", `{"sessionId":"ps-one"}`), "BAD_PAYLOAD")
	requireLiveCommand(t, l, f, liveCommand("old-session", "stopPlayback", `{"sessionId":"old"}`), "DONE")
	if w.ctx.Err() != nil {
		t.Fatal("unmatched stop canceled playback")
	}
	stop := liveCommand("stop-playback", "stopPlayback", `{"sessionId":"ps-one"}`)
	first := requireLiveCommand(t, l, f, stop, "ACCEPTED")
	replay := requireLiveCommand(t, l, f, stop, "ACCEPTED")
	if string(first) != string(replay) || l.watch == nil || w.ctx.Err() == nil {
		t.Fatal("stop did not retain slot or original result")
	}
	// 只有后台清理完成后投递 ended，最终 DONE 与持久关闭一起提交。
	close(w.done)
	if err := l.handle(context.Background(), f, liveEvent{kind: "ended", session: w.session, code: "SESSION_ENDED"}); err != nil {
		t.Fatal(err)
	}
	if l.watch != nil || !l.journal.isClosed(w.session) {
		t.Fatal("cleanup did not close playback session")
	}
	requireLiveCommand(t, l, f, stop, "DONE")
	requireLiveCommand(t, l, f, liveCommand("reopen", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":0}`), "SESSION_ENDED")
}

// TestPlaybackWithClosedCameraAndRestart 验证摄像头关闭仍接受合规回放。
// 复用已准备的会话可验证接纳门禁，无需启动网络或现场采集。
// 重启后仍不能凭原会话续播，已提交的 ACK 保持原结果。
func TestPlaybackWithClosedCameraAndRestart(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	l.enabled = false
	w := playbackWatch(l, "ps-one")
	defer w.cancel()
	w.prepared = true
	start := viewingCommand("start", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":0}`)
	requireLiveCommand(t, l, f, start, "DONE")
	requireLiveCommand(t, l, f, viewingCommand("live-disabled", "startLive", `{"sessionId":"ls-one"}`), "CAMERA_DISABLED")
	if l.watch != w || l.enabled {
		t.Fatal("playback changed the camera permission or the existing session")
	}
	accepted := liveCommand("accepted", "startPlayback", `{"sessionId":"ps-two","source":"local","storageId":"sd0","channel":0}`)
	if err := l.journal.record(accepted, "ps-two", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.finish("accepted", true, "DONE"); err != nil {
		t.Fatal(err)
	}
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	if err = journal.recoverPending(); err != nil {
		t.Fatal(err)
	}
	if !journal.isClosed("ps-two") || journal.find("accepted").Pending {
		t.Fatal("restart restored playback authority")
	}
	var ack cubee.CommandAck
	if err = json.Unmarshal(journal.find("accepted").Ack, &ack); err != nil || !ack.OK || ack.Code != "DONE" {
		t.Fatal("restart rewrote original completion")
	}
}

// TestCameraCloseOnlyCancelsLiveWatch 驱动真实属性命令，以空闲采集管理器完成停止。
// 已授权回放的上下文在回执后仍有效，直播上下文则被撤销。
func TestCameraCloseOnlyCancelsLiveWatch(t *testing.T) {
	for _, kind := range []string{"playback", "live"} {
		t.Run(kind, func(t *testing.T) {
			l, f := testLive(t), &liveCaptureClient{}
			l.camera = &media.Process{}
			w := playbackWatch(l, "current")
			defer w.cancel()
			if kind == "live" {
				w.playback = nil
			}
			cmd := liveCommand("close-camera", "writeProperty", `{"identifier":"cameraEnabled","value":false}`)
			requireLiveCommand(t, l, f, cmd, "ACCEPTED")
			select {
			case event := <-l.events:
				if err := l.handle(t.Context(), f, event); err != nil {
					t.Fatal(err)
				}
			case <-time.After(time.Second):
				t.Fatal("camera stop did not complete")
			}
			requireLiveCommand(t, l, f, cmd, "DONE")
			if l.enabled || (w.ctx.Err() != nil) != (kind == "live") {
				t.Fatal("camera stop changed the wrong viewing session")
			}
		})
	}
}

// TestPlaybackCredentialsFreezeScope 验证响应不能借用直播凭据或换资源。
// 所有 Token 为无签名的演示字符串，只测试 MQTT 顶层凭据的字段边界。
// 有效样例只含演示 Token，设备不验证或生成平台签名。
// 输入绑定当前真实设备、正式房间和当前 session。
// 两个时间字段采用规范 UTC 毫秒，不与控制秒级字段混用。
// live 用途即使 room 相同也不能拿来读取历史录像。
// 另一设备房间和另一会话的观看者必须拒绝。
// 缺少 audioAllowed 不能作为默认 false 接受。
// 缺少 channel 同样不能作为默认零接受。
// 换存储与已过期 activeUntil 分别覆盖资源和有效期门禁。
// 每个子用例复制原值，避免前一错误影响后一断言。
// 指针字段用真实零值和 false，专门验证存在性判断。
// 错误日志不输出原始凭据内容。
// 该验证之后还需由 RTC 校验实际入房结果及 JWT 权限。
func TestPlaybackCredentialsFreezeScope(t *testing.T) {
	l := testLive(t)
	w := playbackWatch(l, "ps-one")
	defer w.cancel()
	channel, audio := 0, false
	valid := mediaConnection{SessionCredentials: cubee.SessionCredentials{SessionID: w.session, Room: "ipc/fixture/ps-one", LiveKitURL: "wss://example.invalid", Token: "header.payload.signature", Identity: "device:fixture", ExpiresAt: time.Now().Add(2 * time.Minute).UTC().Format("2006-01-02T15:04:05.000Z")}, Purpose: "playback", ViewerIdentity: "viewer:123:ps-one", ActiveUntil: time.Now().Add(30 * time.Minute).UTC().Format("2006-01-02T15:04:05.000Z"), Source: "local", StorageID: "sd0", Channel: &channel, AudioAllowed: &audio}
	verify := func(conn mediaConnection) bool {
		e := liveCommand("start", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":0}`)
		e.MediaConnection, _ = json.Marshal(conn)
		validated, code := l.commandMediaConnection(e, w.session)
		return code == "" && validated.matchesPlayback(*w.playback)
	}
	if !verify(valid) {
		t.Fatal("valid top-level playback authorization refused")
	}
	for name, change := range map[string]func(*mediaConnection){
		"live-purpose":             func(c *mediaConnection) { c.Purpose = "live" },
		"other-room":               func(c *mediaConnection) { c.Room = "ipc/other/ps-one" },
		"other-viewer-session":     func(c *mediaConnection) { c.ViewerIdentity = "viewer:123:ps-other" },
		"missing-audio-permission": func(c *mediaConnection) { c.AudioAllowed = nil },
		"missing-channel":          func(c *mediaConnection) { c.Channel = nil },
		"other-storage":            func(c *mediaConnection) { c.StorageID = "sd1" },
		"expired-session": func(c *mediaConnection) {
			c.ActiveUntil = time.Now().Add(-time.Second).UTC().Format("2006-01-02T15:04:05.000Z")
		},
	} {
		t.Run(name, func(t *testing.T) {
			changed := valid
			change(&changed)
			if verify(changed) {
				t.Fatal("mismatched playback credentials accepted")
			}
		})
	}
}

// TestCanceledPlaybackIgnoresLatePrepared 验证停止与入房完成相邻时的结果。
// 先持久接纳启动，再显式取消，迟到 prepared 不能恢复 DONE。
// 最终失败与观看槽释放仍由已经清理完成的 ended 事件决定。
// 用真实日志重放阶段，不在测试中直接篡改命令结果。
func TestCanceledPlaybackIgnoresLatePrepared(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	w := playbackWatch(l, "ps-one")
	defer w.cancel()
	requireLiveCommand(t, l, f, viewingCommand("start-pending", "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":0}`), "ACCEPTED")
	w.cancel()
	if err := l.handle(context.Background(), f, liveEvent{kind: "prepared", session: w.session}); err != nil {
		t.Fatal(err)
	}
	if !l.journal.find("start-pending").Pending || w.prepared {
		t.Fatal("canceled playback was confirmed ready")
	}
	close(w.done)
	if err := l.handle(context.Background(), f, liveEvent{kind: "ended", session: w.session, code: "SESSION_ENDED"}); err != nil {
		t.Fatal(err)
	}
	var ack cubee.CommandAck
	if err := json.Unmarshal(l.journal.find("start-pending").Ack, &ack); err != nil || ack.OK || ack.Code != "SESSION_ENDED" {
		t.Fatal("canceled preparation did not finish truthfully")
	}
}
