// 事件模式共享采集、编解码、目录锁和回放格式。只有已确认观察才授权媒体落盘。
package recording

import "github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"

// EventOptions 只影响事件窗口。全时模式保留平台配置但按原有分段策略执行。
type EventOptions struct {
	PreRecordSec, PostRecordSec, RetriggerSec int
	StopWhenInactive                          bool
}

// EventOptions 从完整属性中提取窗口参数。启停、音轨许可仍由设备执行器独立检查。
func (s Settings) EventOptions() EventOptions {
	return EventOptions{s.PreRecordSec, s.PostRecordSec, s.RetriggerSec, s.StopWhenInactive}
}

func (o EventOptions) valid() bool {
	return o.PreRecordSec >= 0 && o.PreRecordSec <= 60 && o.PostRecordSec >= 0 && o.PostRecordSec <= 60 && o.RetriggerSec >= 0 && o.RetriggerSec <= 360
}

// eventHit 位于视频生产者的微秒时基。相同 PTS 的多个类别属于同一窗口。
type eventHit struct {
	pts  uint64
	mask byte
}

// eventSignals 只保留已通过灵敏度确认的正观察，空场仅推进检测水位。
// 视频停顿超过约十秒时先淘汰过期观察；不为已经错过的视频构造历史。
type eventSignals struct {
	queue      [32]eventHit
	head, size int
}

func (s *eventSignals) add(pts uint64, boxes []detectBox) {
	var mask byte
	for _, box := range boxes {
		mask |= 1 << (box.target - 1)
	}
	if s.size == len(s.queue) {
		s.head = (s.head + 1) % len(s.queue)
		s.size--
	}
	s.queue[(s.head+s.size)%len(s.queue)] = eventHit{pts, mask}
	s.size++
}

// nextHit 将已经到达的视频 PTS 之前的一个观察转交唯一录像写者。
// 分析可能略先于编码，未来的结果留到对应的视频帧，不能提前开始录像。
func (t *detectionTimeline) nextHit(pts uint64) (eventHit, bool) {
	if t == nil {
		return eventHit{}, false
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	s := t.signals
	if s == nil || s.size == 0 || s.queue[s.head].pts > pts {
		return eventHit{}, false
	}
	hit := s.queue[s.head]
	s.head = (s.head + 1) % len(s.queue)
	s.size--
	return hit, true
}

// releaseEventFacts 释放已冻结事件的历史标记。纯检测窗口也走这里，
// 即使没有首个 IDR、没有媒体检查点，也不会耗尽检测器的待写队列。
func (t *detectionTimeline) releaseEventFacts(before uint64) {
	if t == nil {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	full := len(t.facts) >= 256
	keep := t.facts[:0]
	for _, m := range t.facts {
		if m.Last >= before {
			keep = append(keep, m)
		}
	}
	clear(t.facts[len(keep):])
	t.facts = keep
	if full && len(keep) < 256 {
		select {
		case t.room <- struct{}{}:
		default:
		}
	}
}

// armed 让关闭分析的配置可正常待命，有检测许可时须等真实有效观察。
// 包括零目标的正常画面，启动属性事务无需等待现场出现目标。
func (t *detectionTimeline) armed() bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	return !t.enabled.Load() || t.samples != 0
}

// eventGOP 独占封装后的压缩样本。音轨与视频一起缓存、淘汰和提交。
// init 在参数集变化时替换；同一编码代际的各组共享只读初始化块。
type eventGOP struct {
	init         []byte
	pts          uint64
	utc          int64
	video, audio []*fmp4.Sample
	firstAudio   uint64
	bytes        int
}

// eventPreBytes 按 1440p 主路 4 Mbps 给五秒历史及 IDR 波动留余量。
// 超出时仍只淘汰完整 GOP，较长预录继续服从这个固定载荷上限。
const eventPreBytes = 4 << 20
const eventPreGroups = 120

// eventWindow 只在单个录像线程内使用。floor 截断上一窗口或旧时钟的迟到信号。
// minStart 是本次允许保存的最早 IDR，等候 IDR 期间也受时间上限约束。
type eventWindow struct {
	policy                                       EventOptions
	pre                                          []eventGOP
	bytes                                        int
	active, started                              bool
	minStart, firstHit, lastHit, deadline, floor uint64
	lastTrigger                                  [4]uint64
}

// discardOld 从整个 GOP 边界淘汰，显式清除载荷引用后才能复用切片容量。
func (w *eventWindow) discardOld(before uint64, extra int) {
	for len(w.pre) > 0 && (w.pre[0].pts < before || w.bytes+extra > eventPreBytes || len(w.pre) >= eventPreGroups) {
		w.bytes -= w.pre[0].bytes
		w.pre[0] = eventGOP{}
		w.pre = w.pre[1:]
	}
}

func (w *eventWindow) earliest(pts uint64) uint64 {
	width := uint64(w.policy.PreRecordSec) * 1_000_000
	return max(pts-min(pts, width), w.floor)
}

// accept 在待命时仅缓存目标时长和字节预算内的完整 GOP。超限组不能部分保留。
// 活动窗口按首个可解码 IDR 建立业务身份，不把空观察写成空文件。
func (w *eventWindow) accept(s *Store, g eventGOP) error {
	if !w.active {
		if w.policy.PreRecordSec > 0 {
			w.discardOld(w.earliest(g.pts), g.bytes)
			if g.bytes <= eventPreBytes {
				w.pre = append(w.pre, g)
				w.bytes += g.bytes
			}
		}
		return nil
	}
	if g.pts < w.minStart {
		return nil
	}
	if err := w.beginGOP(s, g.init, g.pts, g.utc); err != nil {
		return err
	}
	return s.writeAV(g.init, g.pts, g.utc, g.video, g.audio, g.firstAudio)
}

// beginGOP 打开真正包含该组的物理段，因此非整数 GOP 切段也能计算准确的目标边界。
// 预录回填和正常实时写入走同一入口，重复准备已打开的 GOP 不会创建第二个文件。
func (w *eventWindow) beginGOP(s *Store, init []byte, pts uint64, utc int64) error {
	if !w.active || pts < w.minStart {
		return nil
	}
	first := !w.started
	if first {
		if _, err := s.BeginEvent(); err != nil {
			return err
		}
		w.started = true
	}
	if err := s.BeginGOP(init, pts, utc); err != nil {
		return err
	}
	// 新段若仅用于延录，不能重新延长一整段。零预录的第一帧可晚于首次触发。
	if !w.policy.StopWhenInactive && (first || w.lastHit >= s.index.CaptureStartUS) {
		w.deadline = max(w.deadline, s.index.CaptureStartUS+uint64(s.options.SegmentSeconds)*1_000_000)
	}
	return nil
}

// startEvent 先写入满足时间限制的历史 GOP，再由正常视频输入继续当前参考链。
// 预录为零或缓冲不足时从后继 IDR 开始，绝不写入不可解码的 P 帧。
func (e *Engine) startEvent(h eventHit) error {
	w := e.event
	w.active, w.firstHit, w.lastHit, w.minStart = true, h.pts, h.pts, w.earliest(h.pts)
	groups := w.pre
	w.pre, w.bytes = nil, 0
	for _, g := range groups {
		if err := w.accept(e.store, g); err != nil {
			return err
		}
	}
	// 触发可落在正在组装的 GOP 中间。它已从 IDR 开始，沿用当时的 UTC 映射。
	if len(e.samples) > 0 {
		return w.beginGOP(e.store, e.init, e.firstPTS, e.anchorUTC+int64(e.firstPTS-e.anchorPTS))
	}
	return nil
}

// extendEvent 使用最后有效活动更新延录。750ms 与分析器允许一次漏检的在场判定相同。
// 关闭提前结束时还要到达目标最后出现时所在物理段的目标边界。
func (e *Engine) extendEvent(h eventHit, key bool) {
	w := e.event
	w.lastHit = h.pts
	limit := h.pts + max(uint64(w.policy.PostRecordSec)*1_000_000, 750_000)
	if !w.policy.StopWhenInactive && w.started && e.store.file != nil {
		limit = max(limit, e.store.index.CaptureStartUS+uint64(e.store.options.SegmentSeconds)*1_000_000)
	}

	w.deadline = max(w.deadline, limit)
	// 同源重复命中只限频请求新的恢复点，仍然延长活动窗口。其他类别独立判断。
	// 首次触发若已有可用预录参考链，无需打断编码器的正常关键帧节拍。
	needKey := !key && !w.started && (len(e.samples) == 0 || e.firstPTS < w.minStart)
	request := false
	for i, previous := range w.lastTrigger {
		if h.mask&(1<<i) == 0 {
			continue
		}
		if previous == 0 || h.pts-previous >= uint64(w.policy.RetriggerSec)*1_000_000 {
			w.lastTrigger[i] = h.pts
			request = request || needKey
		}
	}
	if request && e.requestKeyframe != nil {
		e.requestKeyframe()
	}
}

// eventEnding 在媒体时基上判断是否可结束。零预录的瞬时触发最多等一个合法 GOP，
// 至少保留可解码首帧；源中断或超过两个秒的 GOP 预算仍须及时释放。
func (e *Engine) eventEnding(pts uint64) bool {
	w := e.event
	if w == nil || !w.active || pts < w.deadline {
		return false
	}
	return w.started || (len(e.samples) > 0 && e.firstPTS >= w.minStart) || pts >= w.firstHit+2_000_000
}

// advanceEvent 在处理下一帧前消费观察。同一窗口内的多次命中只延长一次录制。
// 空闲期间的帧不会创建文件；结束后必须从下一 IDR 建立新的参考链。
func (e *Engine) advanceEvent(pts uint64, observedUTC int64, key bool) error {
	w := e.event
	for {
		h, ok := e.store.detector.nextHit(pts)
		if !ok {
			break
		}
		if h.mask == 0 || h.pts < w.floor {
			continue
		}
		if h.pts > w.deadline && e.eventEnding(h.pts) {
			if err := e.endWindow(h.pts); err != nil {
				return err
			}
		}
		if !w.started {
			// 逻辑触发可能早于首个可播 IDR。先保存真实检测时刻，再回填预录媒体。
			// 首个 IDR 尚未来到时，借本帧的接收 UTC 建立局部映射；时间差可为负。
			utc := observedUTC + (int64(h.pts) - int64(pts))
			if e.anchored {
				utc = e.anchorUTC + (int64(h.pts) - int64(e.anchorPTS))
			}
			if _, err := e.store.BeginEventAt(h.pts, utc); err != nil {
				return err
			}
		}
		if !w.active {
			if err := e.startEvent(h); err != nil {
				return err
			}
		}
		e.extendEvent(h, key)
	}
	if e.eventEnding(pts) {
		return e.endWindow(pts)
	}
	return nil
}

func (e *Engine) endWindow(pts uint64) error {
	if err := e.finishSamples(); err != nil {
		return err
	}
	if err := e.finishBoundary("event_end"); err != nil {
		return err
	}
	e.event.floor = pts
	e.waiting = true
	return nil
}

// cutMedia 截断物理参考链和旧预录。相同采集时基内的编码换代或丢帧
// 可以保留活动事件身份，后续文件从新的 IDR 开始并单独报告实际覆盖。
func (e *Engine) cutMedia(reason string) error {
	if e.event != nil {
		e.event.pre, e.event.bytes = nil, 0
	}
	return e.store.Finish(reason)
}

// finishBoundary 先结束逻辑窗口，再清空仅属于本代的预录引用和触发节拍。
// 完成空场、换模式及输入断流均不会把未触发的预录内容提交到磁盘。
func (e *Engine) finishBoundary(reason string) error {
	if e.event == nil {
		return e.store.Finish(reason)
	}
	w := e.event
	if w.active {
		if err := e.store.EndEvent(reason); err != nil {
			return err
		}
	}
	e.store.detector.releaseEventFacts(e.last.TimestampUS)
	*w = eventWindow{policy: w.policy, floor: max(w.floor, e.last.TimestampUS)}
	return nil
}
