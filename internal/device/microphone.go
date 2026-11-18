// 全局麦克风许可持久保存，但不等同于本次观看的听音开关。
// 关闭只能撤销采集，不能自动关闭手机到扬声器的合法对讲。
package device

import (
	"context"
	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"time"
)

// attachAudio 与全局许可操作串行，解决入房初始化和关闭麦克风的竞争。
// 新控制器先为 disabled，应用当前持久许可后才向上层发布引用。
// attachAudio 与属性执行共享操作锁。
// 新观看不继承临时听音状态。
// 全局许可从原子值读取。
// 必须先应用许可再公布控制入口。
// 取消的观看不能成功挂接。
// 没有在 SDK 回调中执行硬件操作。
func (l *liveCoordinator) attachAudio(control *audio.Controller) error {
	l.audioMu.Lock()
	defer l.audioMu.Unlock()
	ctx, cancel := context.WithTimeout(l.root, 5*time.Second)
	defer cancel()
	if err := control.SetMicrophoneEnabled(ctx, l.microphone.Load()); err != nil {
		return err
	}
	l.audio.Store(control)
	return nil
}

// microphoneProperty 接单落盘后异步执行，不能堵塞 MQTT 消息回调。
// 全局关闭立即撤销新采集许可，旧采集的最终停止由控制器确认。
// microphoneProperty 只处理已有 TSL 布尔属性。
// 同一属性只允许一个在途变更。
// 接单必须先持久保存。
// MQTT 发送失败不继续启动后台。
// 关闭先阻止新采集准备。
// 后台不直接修改持久命令表。
// 真实结果通过有限事件队列返回。
// 不等待手机发话结束才关闭听音。
// 视频仍由原观看上下文管理。
func (l *liveCoordinator) microphoneProperty(ctx context.Context, client mqtt.Client, e cubee.Envelope, enabled bool) error {
	if l.microphoneChanging || l.propertyChanging || l.changing {
		return l.final(ctx, client, e, "", false, "BUSY")
	}
	if err := l.journal.record(e, "", true, "ACCEPTED"); err != nil {
		return err
	}
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	// 相同实际许可不重复切换录像或音频通道。
	if enabled == l.microphone.Load() && l.journal.MicrophoneAllowed != nil && enabled == *l.journal.MicrophoneAllowed {
		if err := l.journal.finish(e.RequestID, true, "DONE"); err != nil {
			return err
		}
		return l.flush(ctx, client)
	}
	previousAllowed := l.microphone.Load()
	settings := l.properties.Recording
	detection := l.properties.Detection // 音轨重建的录像器必须沿用当前已提交的分析策略。
	cameraAllowed := l.enabled
	l.microphoneChanging = true
	run, cancel := context.WithTimeout(l.root, 20*time.Second)
	done := make(chan struct{})
	l.microphoneWork = cancel
	l.microphoneDone = done
	if !enabled {
		l.microphone.Store(false)
	}
	go func() {
		defer close(done)
		defer cancel()
		l.audioMu.Lock()
		var err error
		if l.sharedAudio != nil {
			err = l.sharedAudio.SetMicrophoneAllowed(run, enabled)
		}
		if control := l.audio.Load(); control != nil && err == nil {
			err = control.SetMicrophoneEnabled(run, enabled)
		}
		if err == nil {
			l.microphone.Store(enabled)
		}
		if err != nil && enabled && l.sharedAudio != nil {
			cleanup, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			_ = l.sharedAudio.SetMicrophoneAllowed(cleanup, false)
			cancel()
		}
		l.audioMu.Unlock()
		if err == nil && settings.Enabled && settings.AudioEnabled {
			err = l.applyRecording(run, settings, detection, cameraAllowed)
		}
		// 录音轨重建失败时，不能留下尚未持久保存的首次开启许可。
		if err != nil && enabled && !previousAllowed {
			l.microphone.Store(false)
			cleanup, stop := context.WithTimeout(context.Background(), 2*time.Second)
			if l.sharedAudio != nil {
				_ = l.sharedAudio.SetMicrophoneAllowed(cleanup, false)
			}
			stop()
		}
		select {
		case l.events <- liveEvent{kind: "microphone", request: e.RequestID, enabled: enabled, err: err}:
		case <-l.root.Done():
		}
	}()
	return nil
}

// finishMicrophone 在唯一控制循环提交持久目标和最终 ACK。
// 关闭失败仍保持禁止新采集，不能为回滚状态重新开启录音。
// finishMicrophone 只在主控制循环调用。
// 完成事件到达才释放 changing 标记。
// 成功更新持久许可目标。
// 关闭失败仍保守保持禁止采集。
// 错误不会回滚成再次打开麦克风。
// 原请求通过持久日志得到最终确认。
// 临时 listenEnabled 不写入此日志。
// 对讲 SID 也不会在此持久保存。
// 未真实停止不能回 DONE。
func (l *liveCoordinator) finishMicrophone(event liveEvent) error {
	l.microphoneChanging = false
	l.microphoneWork = nil
	l.microphoneDone = nil
	if event.err == nil || !event.enabled {
		value := event.enabled
		l.journal.MicrophoneAllowed = &value
	}
	code := "DONE"
	if event.err != nil {
		code = "MEDIA_ERROR"
	}
	return l.journal.finish(event.request, event.err == nil, code)
}
