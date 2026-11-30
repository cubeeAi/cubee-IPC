// 目标检测使用 VPSS 的采集时钟。结果只进入对应录像的持久索引，不单独发送平台事件。
package recording

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"math"
	"os"
	"regexp"
	"sync"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// DetectionConfig 是本机录像分析许可。缺省关闭，不替现场定义禁区或警戒线。
type DetectionConfig struct {
	// 总许可只在有效录像引用内执行，停录后归还分析通道。
	Enabled bool `json:"enabled"`
	// 规则属于现场安装配置；空列表无需维护几何轨迹。
	Rules []DetectionRule `json:"rules,omitempty"` // 顺序固定，四条以内的规则槽位供所有类别共用。
}

// DetectionRule 使用原图万分比坐标。线段双向生效，矩形用左上与右下角表示。
type DetectionRule struct {
	// 规则身份进入段末报告，因此只允许有限长度的可重放标识。
	ID       string `json:"id"`
	Behavior string `json:"behavior"` // 只接收已实现的几何行为，每次命中保留该规则 ID。
	X1       int    `json:"x1"`       // 原图横向从左到右，0 对应左边缘。
	Y1       int    `json:"y1"`       // 纵坐标基于去除模型灰边后的有效图像。
	X2       int    `json:"x2"`       // 对于线段，此端点允许在第一端点左边。
	Y2       int    `json:"y2"`       // 对于矩形，此端点必须在第一端点下方。
}

// ruleID 也约束生成的检测过程身份，以保证磁盘和网络解析使用相同边界。
var ruleID = regexp.MustCompile(`^[A-Za-z0-9_.-]{1,64}$`)

// validate 在接触硬件以前拒绝无面积区域、零长度线及重复身份。
func (c DetectionConfig) validate() error {
	// 同一录像许可内的规则标识必须唯一，否则同一次越线无法确定所属规则。
	ids := make(map[string]bool)
	if len(c.Rules) > 4 { // 与每个轨迹固定存放的四组状态一一对应。
		return errors.New("at most four detection rules")
	}
	for _, r := range c.Rules {
		if !ruleID.MatchString(r.ID) || ids[r.ID] || r.X1 < 0 || r.Y1 < 0 || r.X2 < 0 || r.Y2 < 0 || r.X1 > 10000 || r.Y1 > 10000 || r.X2 > 10000 || r.Y2 > 10000 {
			return errors.New("invalid detection rule coordinates or identity")
		}
		// 几何定义随规则类型校验，端点顺序只对矩形的左上、右下有意义。
		switch r.Behavior {
		case "lineCrossing":
			if r.X1 == r.X2 && r.Y1 == r.Y2 { // 无长度的线无法判定方向或垂距。
				return errors.New("empty crossing line")
			}
		case "regionIntrusion":
			if r.X2-r.X1 <= 200 || r.Y2-r.Y1 <= 200 { // 两侧各 100 单位的滞回带之间须有可确认的内部区域。
				return errors.New("region smaller than hysteresis band")
			}
		default:
			return errors.New("unsupported visual behavior")
		}
		ids[r.ID] = true
	}
	return nil
}

// detectionMark 的时间相对于该录像第一帧。ID 在同一过程跨文件时不变。
type detectionMark struct {
	ID       string `json:"id"`
	Target   string `json:"target"`
	Behavior string `json:"behavior,omitempty"`
	Rule     string `json:"rule,omitempty"`
	First    uint64 `json:"firstUs"` // 持久化时为相对段首的微秒，同一次存在的范围可从零开始。
	Last     uint64 `json:"lastUs"`  // 瞬时行为的尾点等于起点。
}

// detectionEvent 只写正式物模型字段；客户端用 Start 减录像 startAt 得到第几秒。
type detectionEvent struct {
	ID       string `json:"detectionId"`
	Target   string `json:"target,omitempty"`
	Behavior string `json:"behavior,omitempty"`
	Start    string `json:"startAt"`          // 与段公共的 startAt 一样按 UTC 毫秒编码。
	End      string `json:"endAt"`            // 持续目标裁剪到当前完成段的结束时刻。
	Rule     string `json:"ruleId,omitempty"` // 仅行为命中带 ruleId，单纯在场时省略该字段。
}

var targetNames = [...]string{"", "person", "vehicle", "pet", "motion"} // 零号保留供数组索引使用，不对应可发布的目标。

const (
	// defaultPresenceGapUS 是车、宠物和通用移动的在场标记续接窗口。
	defaultPresenceGapUS = 750_000
	// personPresenceGapUS 允许已确认的人形在短暂遮挡后接回原在场标记。
	personPresenceGapUS = 3_000_000
)

// validDetection 对磁盘及发件箱使用同一套类别和规则身份检查。
func validDetection(id, target, behavior, rule string) bool {
	if !ruleID.MatchString(id) || (target != "person" && target != "vehicle" && target != "pet" && target != "motion") {
		return false
	}
	return behavior == "" && rule == "" || target != "motion" && (behavior == "lineCrossing" || behavior == "regionIntrusion") && ruleID.MatchString(rule) // 只有两种合法组合，纯目标无规则，几何行为必须有关联规则。
}

// detectPoint 指向原图坐标。脚底中心比框中心更接近地面的规则边界。
type detectPoint struct{ x, y int }

// detectBox 只保存短时关联需要的信息，定位完成后不保留图像或身份特征。
type detectBox struct {
	target        byte           // 本机产品类别编号，代际内与 C 端枚举对应。
	foot          detectPoint    // 使用检测框底边中点判断越线与入区。
	width, height int            // 同一位置若尺度差异过大，也放弃关联。
	score         byte           // v3 的逐框整数分数；旧回复只供旧格式读取。
	prior         [2]detectPoint // 首次确认可回看最多两个有效脚点。真实框底边严格大于零，y=0 表示空槽。
}

// decodeObservation 不依赖 C 结构体填充。空画面也有 PTS，未知版本不能被当成空画面。
func decodeObservation(raw []byte) (uint64, []detectBox, error) {
	if len(raw) < 12 || raw[1] > 32 { // 先检查固定头部和计数，后续读版本、步幅和分配均受此边界约束。
		return 0, nil, errors.New("invalid detection length")
	}
	// v1 仅包含有框目标；v2 使用保留位表示真实移动与逐类别的强证据。
	stride := 9 // v1 与 v2 共用相同的矩形行宽。
	switch raw[0] {
	case 1:
		if raw[2] != 0 || raw[3] != 0 {
			return 0, nil, errors.New("invalid reserved detection flags")
		}
	case 2:
		if raw[2] > 1 || raw[3] > 15 { // 旧版的强证据掩码有四位，保留历史观察的读取能力。
			return 0, nil, errors.New("invalid detection evidence flags")
		}
	case 3:
		stride = 10                             // 第十个字节是本框自己的分数；只有移动继续使用强证据位。
		if raw[2] > 1 || raw[3]&^byte(8) != 0 { // 逐框分数已取代物体的整类强标志，只有帧差可以占用该字节。
			return 0, nil, errors.New("invalid scored detection flags")
		}
	default:
		return 0, nil, errors.New("invalid detection header")
	}
	if len(raw) != 12+int(raw[1])*stride { // 拒绝截断和尾随数据，不能用旧步幅逐行错读新结果。
		return 0, nil, errors.New("invalid detection payload length")
	}
	// 与视频共享设备单调时基，禁止把错误的最大无符号值换算成 Unix 时间。
	pts := binary.LittleEndian.Uint64(raw[4:])
	if pts == 0 || pts > math.MaxInt64 {
		return 0, nil, errors.New("invalid detection PTS")
	}
	// 条数已通过线协议上限校验，容量至多 32，空结果照常推进采样进度。
	boxes := make([]detectBox, 0, raw[1])
	// 各版本共用前九字节矩形，零面积或超出归一化边界的输入整体拒绝。
	for b := raw[12:]; len(b) > 0; b = b[stride:] {
		var c [4]int // 依序为左、上、右、下，单位是原图宽高的万分之一。
		for i := range c {
			c[i] = int(binary.LittleEndian.Uint16(b[1+2*i:])) // 避免奇数地址上按本机对齐要求读取 uint16。
		}
		if b[0] < 1 || b[0] > 3 || c[2] > 10000 || c[3] > 10000 || c[2] <= c[0] || c[3] <= c[1] {
			return 0, nil, errors.New("invalid detection box")
		}
		box := detectBox{target: b[0], foot: detectPoint{(c[0] + c[2]) / 2, c[3]}, width: c[2] - c[0], height: c[3] - c[1]}
		if stride == 10 {
			box.score = b[9] // 取本行最后一个字节，多个同类框可以有不同分数。
			if box.score > 100 {
				return 0, nil, errors.New("invalid detection score")
			}
		}
		boxes = append(boxes, box)
	}
	// v2、v3 的移动位只有在真实帧差命中时置位，没有可供几何规则关联的框。
	if raw[2] == 1 {
		boxes = append(boxes, detectBox{target: 4}) // 移动项只参与在场区间，坐标和模型分数字段均为空。
	}
	// 强证据必须来自本帧实际交付的类别，不能用保留位为另一类绕过连续确认。
	var observed byte
	for _, box := range boxes {
		observed |= 1 << (box.target - 1)
	}
	if raw[3]&^observed != 0 {
		return 0, nil, errors.New("unobserved strong detection")
	}
	return pts, boxes, nil
}

// ruleSide 保存上次离开抖动带的位置，在线上停留时不会来回触发。
type ruleSide struct {
	side  int         // 只记录已越过滞回带的正、负两侧。
	point detectPoint // 上次确定在哪一侧时的脚点，用于验证有限线相交。
}

// detectTrack 只连接相邻分析帧的框；新出现或无法确定关联时重建规则状态。
type detectTrack struct {
	trackPosition
	states [4]ruleSide // 固定规则顺序属于当前配置代际。
}

// trackPosition 供时间确认和越线关联共用距离与采集时钟约束，各自持有独立的状态。
type trackPosition struct {
	box detectBox // 最后实测的类别、位置、尺寸，借助值拷贝避免复用原始响应时失效。
	pts uint64    // 上次命中的采集 PTS，用于判定关联是否跨过允许的遮挡时长。
}

// position 仅返回几何与时间值；匹配器不能修改调用方的规则或确认票数。
func (p trackPosition) position() trackPosition { return p }

// detectionTimeline 只在短持锁区处理元数据。NPU、TF、MQTT 不持这把锁。
// facts 只保留最近 GOP 附近的事实；已提交的标记由当前索引拥有。
type detectionTimeline struct {
	// signals 仅事件模式启用。观察按采集时间交给录像线程，预录与写卡均在锁外。
	signals *eventSignals
	mu      sync.Mutex // 录像采集和检测线程共同访问时间轴，文件句柄由录像端另行管理。
	// config 与 prefix 在启动后只读，活动过程和两种唤醒信号由同一把锁协调。
	config                                          DetectionConfig
	prefix                                          string
	seq, pts, samples, failures, late, backpressure uint64
	// 目标按类别聚合，移动按连续帧差聚合；每种类别独立保持一个活动过程。
	enabled  atomic.Bool // 写者按实际分析意图选择索引版本，采集线程从不持有写卡锁。
	active   [len(targetNames)]detectionMark
	tracks   []detectTrack   // 上一帧的可靠候选，最多与单次观察框数相同。
	facts    []detectionMark // 已经结束的在场过程与瞬时行为共用待提交缓冲。
	sealed   uint64          // 前一已完成段的 PTS 右边界，迟到事实不改写已发报告。
	progress chan struct{}   // 通知段末收口者有新观察，实际水位仍须读锁内状态。
	room     chan struct{}   // 待提交事实水位下降时唤醒分析工作者。
}

// newTimeline 为一次录像采集引用生成随机前缀，配置在该代际内不可变。
// 只缓存唤醒信号，当前采样进度总是在锁内重新读取。
func newTimeline(cfg DetectionConfig) *detectionTimeline {
	// 重启或换代时更换随机前缀，分段本身不创建新的检测过程。
	var salt [12]byte  // 96 位随机数足以让新代际独立分配检测标识。
	rand.Read(salt[:]) // 每代前缀由系统熵产生，跨设备时也无需共享计数器。
	t := &detectionTimeline{config: cfg, prefix: hex.EncodeToString(salt[:]), progress: make(chan struct{}, 1), room: make(chan struct{}, 1)}
	t.enabled.Store(cfg.Enabled)
	return t
}

// resetClock 仅在录像工作者已经结束旧 PTS 代际时清理关联。
// 序号与健康计数继续向前，不能把复位后的过程分配成已发过的业务身份。
func (t *detectionTimeline) resetClock() {
	if t == nil {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.signals != nil {
		*t.signals = eventSignals{}
	}
	t.pts = 0                                    // 旧 PTS 水位不能用来判断新时钟代际的迟到观察。
	t.sealed = 0                                 // 新代际可以使用比旧录像段末更小的单调时间。
	t.tracks = nil                               // 复位两侧坐标之间不存在连续轨迹。
	t.facts = nil                                // 旧事实名单只属于已经结束并裁剪的录像代际。
	t.active = [len(targetNames)]detectionMark{} // 新画面的在场状态需要实际采样重新确认。
	select {
	case t.room <- struct{}{}:
	default:
	}
}

// mark 用产品目标枚举生成过程标识，几何规则身份只属于确认的规则事件。
func (t *detectionTimeline) mark(target byte, rule *DetectionRule, pts uint64) detectionMark {
	t.seq++ // 同一随机前缀下递增，多个规则在同一 PTS 也能分配不同身份。
	// 初次命中是一个时间点，同类的后续观察可以延长其范围。
	m := detectionMark{ID: fmt.Sprintf("det-%s-%x", t.prefix, t.seq), Target: targetNames[target], First: pts, Last: pts}
	if rule != nil {
		m.Behavior = rule.Behavior // 仅几何命中在场区间之外另建独立标记。
		m.Rule = rule.ID           // 保存现场规则身份以区分同类行为的不同边界。
	}
	return m
}

// side 的零值表示处在 1% 滞回带内，保留上一次确定位置以滤除框抖动。
func (r DetectionRule) side(p detectPoint) int {
	if r.Behavior == "regionIntrusion" {
		if p.x < r.X1-100 || p.x > r.X2+100 || p.y < r.Y1-100 || p.y > r.Y2+100 { // 任意一个方向离开外缘达到规定余量即可确认在区外。
			return -1
		}
		if p.x > r.X1+100 && p.x < r.X2-100 && p.y > r.Y1+100 && p.y < r.Y2-100 { // 四条边同时留有余量才能确认已进入矩形。
			return 1
		}
		return 0
	}
	dx, dy := r.X2-r.X1, r.Y2-r.Y1 // 线向量不需要归一化；判边时同时考虑它的实际长度。
	// 有向面积除线段长度就是有符号垂距，将 1% 抖动带应用到任意方向的线。
	cross := dx*(p.y-r.Y1) - dy*(p.x-r.X1)
	if math.Abs(float64(cross)) <= 100*math.Hypot(float64(dx), float64(dy)) {
		return 0
	}
	if cross > 0 {
		return 1
	}
	return -1
}

// crossing 额外检查交点落在线段上，避免把穿过警戒线延长线记成越线。
func (r DetectionRule) crossing(a, b detectPoint) bool {
	dx, dy := b.x-a.x, b.y-a.y // 在轨迹所在直线上分别测试两个规则端点的位置。
	// 前置的两侧判断已证明轨迹跨越无限直线；此处验证线段两端也分处轨迹两侧。
	l := dx*(r.Y1-a.y) - dy*(r.X1-a.x)
	h := dx*(r.Y2-a.y) - dy*(r.X2-a.x)
	return l == 0 || h == 0 || (l < 0) != (h < 0) // 触及有限线段端点也有效，两侧判定已排除线边停留。
}

// boxDistance 使用归一化脚底点的平方距离，不对不同产品类别做关联。
// 尺度变化超过两倍时重新建立轨迹，遮挡后优先放弃不确定的行为。
func boxDistance(a, b detectBox) int {
	if a.target != b.target || max(a.height, b.height) > 2*min(a.height, b.height) || max(a.width, b.width) > 2*min(a.width, b.width) {
		return 1 << 30 // 与合法画幅的最大距离平方分离，作为不匹配标记。
	}
	dx, dy := a.foot.x-b.foot.x, a.foot.y-b.foot.y // 关联指标基于原图平面，与模型灰边无关。
	return dx*dx + dy*dy
}

// matchTrack 在相邻采样中寻找双向唯一的最近邻。
// 两个候选落在约 1% 画幅的歧义范围内时，保留目标检测但跳过这次规则关联。
func matchTrack[T interface{ position() trackPosition }](index int, boxes []detectBox, tracks []T, pts uint64) int {
	const ambiguity = 100 * 100             // 比较的是归一化距离的平方，使近似等距目标保持未关联。
	best, first, second := -1, 1<<30, 1<<30 // 保留前两名距离以检验最近邻是否唯一。
	for i, item := range tracks {
		tr := item.position()
		if pts <= tr.pts || pts-tr.pts > 750000 { // 设备时钟回退或长遮挡后不能推断期间穿过哪个区域。
			continue
		}
		d := boxDistance(boxes[index], tr.box) // 历史和当前框必须属于同一产品类且尺度相容。
		if d < first {
			best, first, second = i, d, first // 更近的候选出现时，旧最佳转为第二名。
		} else if d < second {
			second = d
		}
	}
	if best < 0 || first >= 1800*1800 || second-first <= ambiguity { // 拒绝超出位移上限及几乎等距的两条历史轨迹。
		return -1
	}
	// 旧框也必须首选当前框。两个目标交会时，处理顺序不能决定哪一个触发规则。
	for j, other := range boxes {
		if j != index && boxDistance(other, tracks[best].position().box) <= first+ambiguity { // 反向也要唯一，避免两个当前框同时继承旧轨迹。
			return -1
		}
	}
	return best
}

// advance 只在离开滞回带时更新最后可靠脚点，返回这一小段是否经过规则边界。
func (s *ruleSide) advance(r DetectionRule, p detectPoint) bool {
	side := r.side(p)
	if side == 0 { // 处在线边模糊区域时保留上次已确认的侧别。
		return false
	}
	old := *s
	*s = ruleSide{side, p}                 // 即使仍在同一侧，也应更新下次判断有限线交点所用的脚点。
	if old.side == 0 || old.side == side { // 首次出现在区内只能建立位置，无法据此认定曾经入侵。
		return false
	}
	if r.Behavior == "regionIntrusion" {
		return side == 1 // 从区外进入才算入侵。
	}
	return r.crossing(old.point, p) // 有限警戒线还需验证两侧轨迹确实经过线段。
}

// observe 按硬件 PTS 更新。丢失采集代际时断开旧身份，不连接两个不同时钟。
func (t *detectionTimeline) observe(pts uint64, boxes []detectBox) {
	t.mu.Lock()
	defer t.mu.Unlock()
	// 音视频工作者以 VENC 的时钟回退作为换代依据，迟到的单个检测响应不能清除已确认事实。
	if pts <= t.pts { // 同一个采集 PTS 重复到达时，不能重复触发瞬时行为。
		t.late++
		return
	}
	// 空画面也是有效观察，必须推进水位以便及时结束已离开的目标。
	t.pts = pts
	t.samples++ // 健康计数包含零框观察，因此可用于核对实际采样率。
	select {
	case t.progress <- struct{}{}: // 单槽通知不需要逐帧排队，等待者总是读取最新 PTS。
	default:
	}
	if pts < t.sealed { // 已经冻结的录像只记录迟到次数，不重新构造 messageId。
		t.late++
		return
	}
	if t.signals != nil && len(boxes) != 0 {
		t.signals.add(pts, boxes)
	}
	var seen [len(targetNames)]bool // 按类别收集本次在场状态，不披露同一类别的人数。
	// 同一采样内同规则同类别的多个过界合并为一条瞬时标记。
	var emitted [4][4]bool

	next := make([]detectTrack, 0, len(boxes)) // 本次候选只继承可靠匹配，剩余历史轨迹在换帧时释放。
	for index, b := range boxes {
		// 目标在场独立于规则匹配，即使临时遮挡使轨迹无法关联仍可标类。
		seen[b.target] = true
		if b.target == 4 || len(t.config.Rules) == 0 { // 现场未画线时跳过个体匹配的计算和状态。
			continue
		}
		tr := detectTrack{}    // 零侧标志代表初次观察，无法单凭位置确定是否穿越。
		if b.prior[1].y == 0 { // 有确认前脚点的是新轨迹，不得从已离开的同类目标继承规则。
			if i := matchTrack(index, boxes, t.tracks, pts); i >= 0 {
				tr = t.tracks[i] // 延续中的目标沿用上一帧的规则状态。
			}
		}
		for i, r := range t.config.Rules {
			crossed := false // 每个规则分别评估；同一目标可同时越线并进入禁区。
			// 首次确认时回看本轨迹的投票位置；即使越线发生在等待确认期间也可在当前帧报出。
			// 每次实际定位都需推进几何状态，包括同一观察内已经触发过此规则的情形。
			for _, point := range b.prior { // 脚点已按时间从早到晚保存，路径方向决定是否入区。
				if point.y > 0 && tr.states[i].advance(r, point) { // 零槽没有对应的真实图像，必须跳过以免伪造区外起点。
					crossed = true
				}
			}
			if (tr.states[i].advance(r, b.foot) || crossed) && !emitted[i][b.target] {
				t.facts = append(t.facts, t.mark(b.target, &r, pts)) // 报告时间使用确认帧 PTS，已冻结的录像不回填。
				emitted[i][b.target] = true                          // 同帧同规则同类别最多一条。
			}
		}
		tr.box = b   // 用这次观察的框尺寸和脚点作为下次关联依据。
		tr.pts = pts // 历史位置和对应的采集时间共同参与下一轮门限判断。
		next = append(next, tr)
	}
	t.tracks = next // 同一历史候选不能在之后数帧中反复触发。
	for target := byte(1); target < byte(len(targetNames)); target++ {
		// 只为人形在场合并较长的短暂漏检，窗口从最后一次确认命中开始计算。
		gap := uint64(defaultPresenceGapUS)
		if targetNames[target] == "person" {
			gap = personPresenceGapUS
		}
		a := &t.active[target]
		if a.ID != "" && pts-a.Last > gap { // 超时结算使用最后一次真的看见目标的时刻。
			t.facts = append(t.facts, *a) // 使用结束时的值副本，释放活动槽不会抹去待提交事实。
			*a = detectionMark{}          // 下一次见到该类时创建新过程 ID。
		}
		if !seen[target] { // 超时检查即使在空场也运行，但空场不能延长目标区间。
			continue
		}
		if a.ID == "" {
			*a = t.mark(target, nil, pts) // 新在场记录初始为时间点，等待之后同类观察延长。
		} else {
			a.Last = pts // 延长已有过程不会重复追加段内标记。
		}
	}
}

// seal 等待最多 100 ms，只等待理论上仍可能属于上段的在途采样。
// 已见下一段 PTS、未启动或长时间故障时立即返回，避免卡住视频消费者。
func (t *detectionTimeline) seal(index *Index) {
	if t == nil || len(index.Fragments) == 0 {
		return
	}
	end := index.CaptureStartUS + uint64(index.EndUTCUS-index.StartUTCUS)
	// 等待只发生在有真实在途分析可能的段末，所有退出路径释放计时器。
	timer := time.NewTimer(100 * time.Millisecond)
	defer timer.Stop()
	for {
		t.mu.Lock()
		last := t.pts // 在锁内读取水位，等待异步推理时必须先释放锁。
		t.mu.Unlock()
		if last == 0 || last >= end || end-last < 330000 || end-last > 750000 { // 只有按三帧每秒推算仍可能归属本段的观察才值得等待。
			break
		}
		select {
		case <-t.progress:
			continue
		case <-timer.C: // 即使设备失去响应，当前段末也能有界冻结。
		}
		break
	}
	t.collect(index, true) // 收口时同步推进右边界，后到的采集结果不能改写历史。
}

// collect 将真实观察与该段相交，允许瞬时标记起止相等。段尾点属于下一段。
// seal 为真时才推进已完成段的边界；活动目标仍可沿用 ID 跨到下一段。
func (t *detectionTimeline) collect(index *Index, seal bool) {
	if t == nil || len(index.Fragments) == 0 {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	first := index.CaptureStartUS // 时间换算固定以本段首帧的采集 PTS 为零点。
	end := first + uint64(index.EndUTCUS-index.StartUTCUS)
	// 同一对象可能既在上一 GOP 的快照中，又在当前活动集合中，按 ID 合并。
	positions := make(map[string]int, len(index.Marks))
	for i, m := range index.Marks {
		positions[m.ID] = i // 索引内同一过程的早期 GOP 已有一条记录。
	}
	merge := func(m detectionMark) {
		if m.ID == "" || m.Last < first || m.First >= end { // 与本段无交集的事实交给后续段或在前段完成回收。
			return
		}
		// 先在绝对 PTS 上求交，再换算为段内偏移，避免无符号减法下溢。
		m.First = max(m.First, first) - first
		m.Last = min(m.Last, end) - first // 活动范围允许止于段尾，段尾的瞬时行为归下一段。
		if i, ok := positions[m.ID]; ok { // 跨 GOP 延续时只扩展原有过程的覆盖。
			index.Marks[i].Last = max(index.Marks[i].Last, m.Last) // 持久区间尾端只向后扩展，迟到观察不能回缩已有范围。
			return
		}
		// 段中热开启时，首次写入标记与索引升级出现在同一检查点。
		index.SchemaVersion = 3
		positions[m.ID] = len(index.Marks) // 同次收集中的第二个来源可以复用刚追加的槽位。
		index.Marks = append(index.Marks, m)
	}
	// 尚越过已写 GOP 边界的事实继续留在原缓冲，下一次提交可再次裁剪。
	pending := t.facts[:0]
	for _, m := range t.facts {
		merge(m)
		if m.Last >= end { // 跨过本段右边界的事实保留原始绝对 PTS 供下段裁剪。
			pending = append(pending, m)
		}
	}
	wasFull := len(t.facts) >= 256     // 仅水位从满变为可写时发出解除背压信号。
	t.facts = pending                  // 复用原有容量，在正常写卡时持续回收已完成事实。
	if wasFull && len(pending) < 256 { // 背压只影响后继分析请求，视频写路径不会等通知被消费。
		select {
		case t.room <- struct{}{}:
		default:
		}
	}
	for _, a := range t.active { // 仍然在场的类别也要加入本次持久检查点。
		merge(a)
	}
	if seal {
		// 完成后该范围的原始报告必须冻结。后来才到的历史观察只计迟到。
		t.sealed = end
	}
}

// detectionSession 只在 Recorder 已取得真实采集引用时存在，退出后禁止旧命令操作新资源。
type detectionSession struct {
	changes chan detectionChange
	done    chan struct{}
}

// detectionChange 由唯一分析线程处理；已接收的请求总有一个最终结果。
type detectionChange struct {
	ctx    context.Context
	policy detectionPolicy
	result chan error
}

// SetDetection 在录像运行期间用一帧真实观察确认策略；无活动录像只保存下次运行意图。
// 正常录像、未来的事件录像均可在持有录像引用期间使用同一个分析会话。
func (r *Runner) SetDetection(ctx context.Context, settings DetectionSettings) error {
	change := detectionChange{ctx, settings.policy(), make(chan error, 1)}
	for {
		r.mu.Lock()
		if err := ctx.Err(); err != nil {
			r.mu.Unlock()
			return err
		}
		s := r.analysis
		if s == nil {
			r.policy = change.policy
			r.mu.Unlock()
			return nil
		}
		r.mu.Unlock()
		// 等待不占录像锁；若恰好换卡或停录，重新检查当前代际。
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-s.done:
			continue
		case s.changes <- change:
		}
		if err := <-change.result; err != nil {
			return err
		}
		r.mu.Lock()
		if r.analysis == s || r.analysis == nil {
			r.policy = change.policy
			r.mu.Unlock()
			return nil
		}
		r.mu.Unlock()
	}
}

// reconfigurePresence 结算被取消类别的在场区间，仍选中的目标沿用原 detectionId。
// 录像工作者可同时提交 GOP，活动槽、几何关联和待写事实一起在时间轴锁内更新。
func (t *detectionTimeline) reconfigurePresence(mask byte) {
	t.mu.Lock()
	defer t.mu.Unlock()
	// 尚未被视频工作者领取的触发同样服从新许可，不能在停用后开启一个窗口。
	if t.signals != nil {
		for i := 0; i < t.signals.size; i++ {
			t.signals.queue[(t.signals.head+i)%len(t.signals.queue)].mask &= mask
		}
	}
	for i := 1; i < len(t.active); i++ {
		a := t.active[i]
		if a.ID != "" && mask&(1<<(i-1)) == 0 {
			t.facts = append(t.facts, a)
			t.active[i] = detectionMark{}
		}
	}
	// 删除已禁用类别的轨迹，不能让以后重新启用的检测与旧几何点构成越线。
	tracks := t.tracks[:0]
	for _, tr := range t.tracks {
		if mask&(1<<(tr.box.target-1)) != 0 {
			tracks = append(tracks, tr)
		}
	}
	t.tracks = tracks
}

// detectionDevice 只借用录像已取得的控制端点；分析模块没有独立启动摄像头的权限。
type detectionDevice interface {
	DeviceControl(context.Context, byte, []byte) ([]byte, error)
	Running() bool
}

// detectionCapture 只由分析线程持有；即便一次 RPC 读回应失败，仍需释放可能已取得的通道。
type detectionCapture struct {
	device          detectionDevice
	owned, verified bool // owned 记录可能已占用的通道，verified 表示本次模型摘要已核对。
}

// stop 与录像生命周期配对，使用独立清理期限，以便在录像上下文取消后归还 VPSS。
func (c *detectionCapture) stop() error {
	if !c.owned {
		return nil
	}
	cleanup, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	_, err := c.device.DeviceControl(cleanup, media.DeviceDetectStop, nil)
	if err == nil || !c.device.Running() { // 服务退出时其通道随进程回收，后续录像重新取得所有权。
		c.owned = false
	}
	c.verified = false // 下次重新打开物体检测时再次校验权重。
	return err
}

// read 只返回与本次设置匹配的完整观察；纯移动模式的端点会卸载之前的模型。
func (c *detectionCapture) read(ctx context.Context, p detectionPolicy) (uint64, []detectBox, byte, error) {
	if p.mask&7 == 0 {
		c.verified = false // 帧差不依赖 OM；稍后重新选择物体检测时需要核对模型。
	} else if !c.verified {
		if err := verifyDetectionModel(); err != nil {
			return 0, nil, 0, err
		}
		c.verified = true
	}
	c.owned = true // 请求到达后即使回复丢失也可能已经打开硬件，需要走释放路径。
	entry := p.entryScores()
	// 将接续下限同步交给 C，低于下限的框不占用候选容量。用户原始滑杆值不离开属性层。
	request := []byte{2, p.mask, byte(p.sensitivity), entry[1] - continuationMargin, entry[2] - continuationMargin, entry[3] - continuationMargin}
	data, err := c.device.DeviceControl(ctx, media.DeviceDetect, request)
	if err != nil {
		return 0, nil, 0, err
	}
	pts, boxes, err := decodeObservation(data)
	if err != nil {
		return 0, nil, 0, err
	}
	if data[0] != 3 { // 历史字节布局可解码，但缺少分数无法为新执行策略提供证据。
		return 0, nil, 0, errors.New("configured detection requires scored observation v3")
	}
	for _, b := range boxes {
		if b.target <= 3 && b.score < entry[b.target]-continuationMargin { // 防止错误后端向已确认轨迹续入低于本类接续下限的框。
			return 0, nil, 0, errors.New("detection below requested score floor")
		}
		if p.mask&(1<<(b.target-1)) == 0 { // 连同帧差一起核对类别选择，平台禁用的类型不能出现在索引中。
			return 0, nil, 0, errors.New("unrequested detection class")
		}
	}
	return pts, boxes, data[3], nil // 强度字节此时已经过版本、位掩码和同帧命中检查。
}

// run 串行处理所有推理、释放、自动确认和重配置；取帧/写盘不共享一把锁。
func (t *detectionTimeline) run(ctx context.Context, p detectionDevice, s *detectionSession, policy detectionPolicy) {
	capture := detectionCapture{device: p}
	defer func() {
		if err := capture.stop(); err != nil && p.Running() {
			slog.Warn("recording detector release failed", "error", err)
		}
	}()
	var window sensitivityWindow // 只有本线程改动候选、干扰窗口和移动连续性。
	// 统计本策略处理的有效观察与跨帧确认抑制的候选；日志只有汇总计数和采集时钟。
	var observed, candidateFrames, confirmedFrames, suppressed int
	var firstPTS, lastPTS uint64 // 上下界使用真实采集时间，和服务日志墙钟区分。
	reportPolicy := func() {
		if observed != 0 {
			slog.Info("recording detection policy window", "mask", policy.mask, "sensitivity", policy.sensitivity, "auto", policy.auto, "first_pts", firstPTS, "last_pts", lastPTS, "observations", observed, "candidate_frames", candidateFrames, "confirmed_frames", confirmedFrames, "suppressed", suppressed)
		}
		observed, candidateFrames, confirmedFrames, suppressed = 0, 0, 0, 0
	}
	defer reportPolicy()
	var retry <-chan time.Time
	var lastLog time.Time
	for ctx.Err() == nil {
		// 低水位唤醒、配置命令、退避和根取消一起等待，停用时不轮询硬件。
		t.mu.Lock()
		full := len(t.facts) >= 256
		if full {
			t.backpressure++
		}
		t.mu.Unlock()
		var change detectionChange
		if full || policy.mask == 0 || retry != nil {
			var room <-chan struct{}
			if full {
				room = t.room
			}
			select {
			case <-ctx.Done():
				return
			case <-retry:
				retry = nil
				// 首次开启失败且释放也失败时，即使旧策略关闭，仍须限频重试清理。
				if policy.mask == 0 && capture.owned {
					if err := capture.stop(); err != nil && capture.owned {
						retry = time.After(5 * time.Second)
					}
				}
				continue
			case <-room:
				continue
			case change = <-s.changes:
			}
		} else {
			select {
			case change = <-s.changes:
			default:
			}
		}
		requested := policy
		work := ctx
		finish := func() {}
		if change.result != nil {
			requested = change.policy
			// 停录和请求超时均取消准备；被接纳的请求在确认硬件结果后才返回。
			op, cancel := context.WithCancel(change.ctx)
			detach := context.AfterFunc(ctx, cancel)
			work = op
			finish = func() { detach(); cancel() }
		}
		var pts uint64
		var boxes []detectBox
		var strong byte // 仅通用移动仍需要单独的强弱信息。
		err := work.Err()
		if err == nil {
			switch {
			case requested.mask == 0:
				err = capture.stop()
			case full:
				err = errors.New("recording detection timeline full")
			default:
				pts, boxes, strong, err = capture.read(work, requested)
			}
		}
		if err == nil {
			err = work.Err() // 采集结束前请求若已取消，禁止将试运行结果当作正式配置生效。
		}
		finish()
		if err == nil {
			if requested != policy {
				reportPolicy() // 在更换档位前结算旧策略计数，以免混合两套门槛。
				t.reconfigurePresence(requested.mask)
				window = sensitivityWindow{} // 不同档位或类别选择的候选不能相互补票。
			}
			policy = requested
			t.enabled.Store(policy.mask != 0)
			retry = nil
			if pts != 0 {
				// 原始候选和确认计数来自同一次实际 VPSS/NPU 观察，取帧失败不计入分母。
				if observed == 0 {
					firstPTS = pts
				}
				observed++
				lastPTS = pts
				before := len(boxes) // 计数包含进入 Go 的接续候选，区别于已写入录像的事件数。
				if before != 0 {
					candidateFrames++ // 每次采集只累加一次，即使同一帧有多个框。
				}
				boxes = window.filter(pts, boxes, strong, policy)
				suppressed += before - len(boxes) // 按被抑制的框或移动项累加，一帧内可大于一。
				if len(boxes) != 0 {
					confirmedFrames++
				}

				t.observe(pts, boxes) // 没有目标通过也交付真实 PTS，让已离开目标的区间自然结束。
			}
		} else {
			// 故障绝不生成空场；恢复时重新预热弱信号确认，失败命令保留原策略。
			window = sensitivityWindow{}
			err = errors.Join(err, capture.stop()) // 将释放错误同时反馈给配置调用者，硬件未确认时不会持久化新策略。
			t.mu.Lock()
			t.failures++
			t.mu.Unlock()
			if ctx.Err() == nil {
				var executor *media.AudioError
				if errors.As(err, &executor) {
					slog.Warn("recording detector unavailable", "error", err, "device_code", executor.Code)
				} else {
					slog.Warn("recording detector unavailable", "error", err)
				}
			}
			retry = time.After(5 * time.Second)
		}
		if change.result != nil {
			if err == nil {
				// pts=0 表示停用已释放；此前最后一次采集时间仍可用于录像边界审计。
				slog.Info("recording detection policy applied", "mask", policy.mask, "sensitivity", policy.sensitivity, "auto", policy.auto, "capture_pts", pts, "last_pts", lastPTS)
			}
			change.result <- err
		}
		if pts != 0 && time.Since(lastLog) >= 30*time.Second {
			t.mu.Lock()
			samples, failures, late, backpressure := t.samples, t.failures, t.late, t.backpressure
			t.mu.Unlock()
			slog.Info("recording detector status", "capture_pts", pts, "samples", samples, "failures", failures, "late", late, "backpressure", backpressure)
			lastLog = time.Now()
		}
	}
}

// verifyDetectionModel 读取固定长度的受管 OM，拒绝相同布局的其他权重。
// 读取量和摘要缓冲均有上限，工作者退出以后不保留模型副本。
func verifyDetectionModel() error {
	f, err := os.Open("/etc/cubee/models/recording-640.om")
	if err != nil {
		return errors.New("detection model unavailable")
	}
	defer f.Close()
	info, err := f.Stat() // 在同一个已打开文件上验证大小和流式摘要。
	if err != nil || !info.Mode().IsRegular() || info.Size() != 7547906 {
		return errors.New("unexpected detection model file")
	}
	h := sha256.New()                                // 边读边校验，Go 堆无需容纳七兆多字节的整份权重。
	n, err := io.Copy(h, io.LimitReader(f, 7547907)) // 额外允许读一个字节，检测校验期间变长的文件。
	if err != nil || n != 7547906 || hex.EncodeToString(h.Sum(nil)) != "70b787fbaaaea957e8412818d39c501cb7b429cfbae62f2e3a8518d145fb5e5d" {
		return errors.New("detection model checksum failed")
	}
	return nil
}
