// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
)

// sequencedCommand 生成按平台秒递增的测试命令。
// 身份和时间都由序号决定。
// 回收水位不依赖执行测试的墙上时间。
func sequencedCommand(n int, kind, payload string) cubee.Envelope {
	e := liveCommand(fmt.Sprintf("command-%d", n), kind, payload)
	// 平台时间由序号控制。
	// 即使用例运行跨秒也不改变回收顺序。
	// 测试水位不用设备 ACK 时间。
	stamp := cubee.Seconds(1794844800 + n)
	e.Timestamp = &stamp
	return e
}

// requireLiveCommand 发送命令并校验最后一条业务确认。
// 必须已识别、无处理错误且确实产生输出。
// reqId、阶段和成功位共同校验。
// 返回独立字节副本供后续重放比较。
func requireLiveCommand(t *testing.T, l *liveCoordinator, f *liveCaptureClient, e cubee.Envelope, code string) []byte {
	t.Helper()
	before := len(f.sent)
	handled, err := l.command(context.Background(), f, e)
	if !handled || err != nil || len(f.sent) <= before {
		t.Fatalf("command %q: handled=%t err=%v acknowledgements=%d", e.RequestID, handled, err, len(f.sent)-before)
	}
	// 只解析本次新增的最后确认。
	// 之前缓存消息不能冒充本次结果。
	// 返回副本避免后续切片修改影响基线。
	raw := f.sent[len(f.sent)-1].Payload
	var ack cubee.CommandAck
	if err := json.Unmarshal(raw, &ack); err != nil || ack.Code != code || ack.RequestID != e.RequestID || ack.OK != (code == "DONE" || code == "ACCEPTED") {
		t.Fatalf("unexpected command result: %s", raw)
	}
	return append([]byte(nil), raw...)
}

// TestLiveCompletedHistoryContinuesPast128AndRestart 验证历史可持续回收。
// 执行 512 次已完成停止，跨越命令表容量。
// 重载后保留水位和最近结果。
// 最近重复请求按字节重放。
// 已退役请求拒绝重新执行。
// 新命令仍可继续接纳。
func TestLiveCompletedHistoryContinuesPast128AndRestart(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	first := sequencedCommand(0, "writeProperty", `{"identifier":"cameraEnabled","value":true}`)
	requireLiveCommand(t, l, f, first, "DONE")
	// 每轮结果都被成功传输。
	// 这种完成项才允许持续回收。
	// 命令数量不得随操作次数增长。
	for n := 1; n <= 512; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"finished"}`), "DONE")
		if len(l.journal.Commands) > maxLiveCommands || len(l.journal.Outbox) != 0 {
			t.Fatal("unbounded history or unconfirmed normal result")
		}
	}
	last := sequencedCommand(512, "stopLive", `{"sessionId":"finished"}`)
	expected := append([]byte(nil), l.journal.find(last.RequestID).Ack...)
	// 真实落盘后重新载入。
	// 水位与最新 ACK 都必须跨进程保留。
	// 只在内存正确不足以满足幂等。
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	if err = l.connected(context.Background(), f); err != nil {
		t.Fatal(err)
	}
	if len(journal.Commands) != maxLiveCommands || journal.RetiredThrough == 0 || journal.find(first.RequestID) != nil {
		t.Fatal("history not reclaimed or replay boundary not durable")
	}
	if actual := requireLiveCommand(t, l, f, last, "DONE"); !bytes.Equal(actual, expected) {
		t.Fatal("retained duplicate did not replay exact durable result")
	}
	// 最早命令已被退役。
	// 重放它只能拒绝，不能再执行属性操作。
	// 随后较新命令仍应可服务。
	requireLiveCommand(t, l, f, first, "BUSY")
	if journal.find(first.RequestID) != nil || l.changing {
		t.Fatal("retired property command was executed again")
	}
	requireLiveCommand(t, l, f, sequencedCommand(513, "stopLive", `{"sessionId":"finished"}`), "DONE")
	info, err := os.Stat(journal.path)
	if err != nil || info.Size() > maxLiveStateBytes || info.Mode().Perm() != 0600 {
		t.Fatal("journal exceeded private storage budget")
	}
}

// TestLiveRecyclingProtectsPendingUnconfirmedAndActiveViewing 验证受保护条目。
// 分别建立执行中、待发确认和活跃观看记录。
// 填满表后只能淘汰其他已完成项。
// 恢复后旧观看关闭、未完成命令收口。
// 原本 DONE 的结果不能改写。
func TestLiveRecyclingProtectsPendingUnconfirmedAndActiveViewing(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	pending := sequencedCommand(0, "startLive", `{"sessionId":"preparing"}`)
	active := sequencedCommand(1, "startLive", `{"sessionId":"active"}`)
	if err := l.journal.record(pending, "preparing", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.record(active, "active", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.finish(active.RequestID, true, "DONE"); err != nil {
		t.Fatal(err)
	}
	if err := l.flush(context.Background(), f); err != nil {
		t.Fatal(err)
	}
	for n := 2; n < maxLiveCommands; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"other"}`), "DONE")
	}
	// 把已完成结果重新放入待发箱。
	// 它尚未确认，重新获得保护。
	// 不能单凭 Pending=false 淘汰。
	unconfirmed := l.journal.find("command-2")
	queued := append([]byte(nil), unconfirmed.Ack...)
	if err := l.journal.enqueue(queued); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.record(sequencedCommand(128, "stopLive", `{"sessionId":"other"}`), "other", true, "DONE"); err != nil {
		t.Fatal(err)
	}
	// 三个保护条件各留一个样例。
	// 新增命令后逐一核对它们仍在。
	// 淘汰对象必须是其他安全历史。
	for _, id := range []string{pending.RequestID, active.RequestID, unconfirmed.ID} {
		if l.journal.find(id) == nil {
			t.Fatalf("protected command %q evicted", id)
		}
	}
	if l.journal.find("command-3") != nil || !bytes.Equal(l.journal.Outbox[0], queued) || !l.journal.find(pending.RequestID).Pending {
		t.Fatal("incorrect victim or lost pending/queued acknowledgement")
	}
	// 恢复时完成项与在途项分别处理。
	// 旧观看全部结束。
	// 已完成业务结果不因此重写。
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	if err = l.connected(context.Background(), f); err != nil {
		t.Fatal(err)
	}
	if !journal.isClosed("active") || !journal.isClosed("preparing") || journal.find(pending.RequestID).Pending {
		t.Fatal("restart failed to close old viewings and finalize pending commands")
	}
	if got := journal.find(active.RequestID); !bytes.Contains(got.Ack, []byte(`"DONE"`)) {
		t.Fatal("restart rewrote completed viewing result")
	}
}

// TestLiveProtectedFullHistoryReturnsBusyAndKeepsServing 验证全表受保护。
// 新命令得到 BUSY，但日志不能改变。
// 已有请求仍能重放结果。
// 关闭一个观看后才可回收对应项。
// 容量不足不能拖垮正常 MQTT。
func TestLiveProtectedFullHistoryReturnsBusyAndKeepsServing(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	for n := 0; n < maxLiveCommands; n++ {
		e := sequencedCommand(n, "startLive", fmt.Sprintf(`{"sessionId":"view-%d"}`, n))
		if err := l.journal.record(e, fmt.Sprintf("view-%d", n), true, "DONE"); err != nil {
			t.Fatal(err)
		}
		if err := l.flush(context.Background(), f); err != nil {
			t.Fatal(err)
		}
	}
	// 编码整个已提交状态作为对照。
	// 拒绝新操作时不能为了记录拒绝而改表。
	// 保护容量是硬性边界。
	before, _ := json.Marshal(l.journal)
	requireLiveCommand(t, l, f, sequencedCommand(128, "stopLive", `{"sessionId":"other"}`), "BUSY")
	after, _ := json.Marshal(l.journal)
	if !bytes.Equal(before, after) {
		t.Fatal("full protected history was mutated")
	}
	// 满表仍须服务已有请求重放。
	// 容量问题只阻止新动作。
	// 不能把健康连接整体拖入失败。
	old := sequencedCommand(0, "startLive", `{"sessionId":"view-0"}`)
	expected := append([]byte(nil), l.journal.find(old.RequestID).Ack...)
	if got := requireLiveCommand(t, l, f, old, "DONE"); !bytes.Equal(got, expected) {
		t.Fatal("full history broke duplicate replay")
	}
	// 主动关闭一个旧观看解除保护。
	// 新命令此后才可回收该项。
	// 被淘汰身份重放转为拒绝。
	l.journal.closeSession("view-0")
	requireLiveCommand(t, l, f, sequencedCommand(129, "stopLive", `{"sessionId":"other"}`), "DONE")
	requireLiveCommand(t, l, f, old, "BUSY")
}

// TestLiveAcknowledgementCapacityReservesFinalResults 验证阶段容量预留。
// 每条 ACCEPTED 都必须预留最终结果槽位。
// 预算耗尽时新动作拒绝。
// 所有已接动作仍可完成为 DONE。
// 恢复与重放保持阶段发送顺序。
// 补发后恢复接纳能力。
func TestLiveAcknowledgementCapacityReservesFinalResults(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	// 每个接单占当前 ACK 和未来终态两份空间。
	// 半满的接单数已耗尽可接纳预算。
	// 不能等发件箱全满才停止接单。
	for n := 0; n < maxLiveOutbox/2; n++ {
		if err := l.journal.record(sequencedCommand(n, "stopLive", `{"sessionId":"x"}`), "x", true, "ACCEPTED"); err != nil {
			t.Fatal(err)
		}
	}
	before, _ := json.Marshal(l.journal)
	requireLiveCommand(t, l, f, sequencedCommand(128, "stopLive", `{"sessionId":"x"}`), "BUSY")
	// 拒绝后比较完整日志。
	// 不能消耗给最终结果预留的槽位。
	// 旧动作必须仍能全部完成。
	after, _ := json.Marshal(l.journal)
	if !bytes.Equal(before, after) {
		t.Fatal("reserved final result slots consumed by new action")
	}
	// 模拟所有已接动作完成。
	// 最终结果必须全部容纳。
	// 即使此时离线也不能丢失。
	for n := 0; n < maxLiveOutbox/2; n++ {
		if err := l.journal.finish(fmt.Sprintf("command-%d", n), true, "DONE"); err != nil {
			t.Fatal(err)
		}
	}
	if len(l.journal.Outbox) != maxLiveOutbox || l.journal.pendingCount() != 0 {
		t.Fatal("missing accepted/final result")
	}
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	// 清空捕获记录，只观察重载后的补发。
	// 重复请求先排空旧阶段。
	// 最后再重放最新结果。
	f.sent = nil
	requireLiveCommand(t, l, f, sequencedCommand(0, "stopLive", `{"sessionId":"x"}`), "DONE")
	if len(f.sent) != maxLiveOutbox+1 || len(journal.Outbox) != 0 {
		t.Fatal("full outbox lost results or duplicate could not drain it")
	}
	for n := 0; n < maxLiveOutbox/2; n++ {
		// 逐个 reqId 核对阶段配对。
		// ACCEPTED 必须先于 DONE。
		// 只检查总条数无法发现乱序。
		var accepted, final cubee.CommandAck
		json.Unmarshal(f.sent[n].Payload, &accepted)
		json.Unmarshal(f.sent[n+maxLiveOutbox/2].Payload, &final)
		if accepted.RequestID != final.RequestID || accepted.Code != "ACCEPTED" || final.Code != "DONE" {
			t.Fatal("ACK phases reordered")
		}
	}
	requireLiveCommand(t, l, f, sequencedCommand(129, "stopLive", `{"sessionId":"x"}`), "DONE")
}

// TestLiveLegacyJournalMigrationKeepsRetiredRequestIDs 验证版本 1 迁移。
// 旧命令没有平台时间，不能用本地确认时间推导水位。
// 淘汰后保留有限原 reqId 集合。
// 再次重载仍须保留保护。
// 伪造更晚时间也不能让旧身份重新执行。
func TestLiveLegacyJournalMigrationKeepsRetiredRequestIDs(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	for n := 0; n < maxLiveCommands; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"old"}`), "DONE")
		l.journal.Commands[n].IssuedAt = 0
	}
	// 把已生成日志降为旧格式样本。
	// IssuedAt 已清零，模拟缺少平台命令时间。
	// 迁移不得拿 Updated 代替。
	l.journal.SchemaVersion = 1
	if err := l.journal.save(); err != nil {
		t.Fatal(err)
	}
	journal, err := loadLiveJournal(l.journal.path)
	if err != nil || journal.SchemaVersion != 3 {
		t.Fatalf("migration failed: %v", err)
	}
	l.journal = journal
	// 持续新命令迫使全部旧记录退出表。
	// 旧身份进入独立保护集合。
	// 保护仍须受固定容量约束。
	for n := maxLiveCommands; n < maxLiveCommands*3; n++ {
		requireLiveCommand(t, l, f, sequencedCommand(n, "stopLive", `{"sessionId":"new"}`), "DONE")
	}
	journal, err = loadLiveJournal(journal.path)
	if err != nil {
		t.Fatal(err)
	}
	l.journal = journal
	if len(journal.LegacyRetired) != maxLiveCommands {
		t.Fatal("legacy replay guards lost")
	}
	replay := sequencedCommand(0, "stopLive", `{"sessionId":"old"}`)
	// 给旧身份伪造最晚允许时间。
	// 仅检查水位会错误放行。
	// 原始 reqId 保护必须继续生效。
	stamp := cubee.Seconds(253402300799)
	replay.Timestamp = &stamp
	requireLiveCommand(t, l, f, replay, "BUSY")
	if journal.find(replay.RequestID) != nil {
		t.Fatal("legacy request executed after eviction and restart")
	}
}

// TestLiveSameSecondSaturationAndOutOfOrderReplay 验证同秒边界。
// 同一秒填满时不能贸然淘汰。
// 更晚命令可推进水位。
// 水位前乱序请求拒绝，仍保留的请求可重放。
// 保留 reqId 的载荷改变必须报 BAD_PAYLOAD。
func TestLiveSameSecondSaturationAndOutOfOrderReplay(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	stamp := cubee.Seconds(1794844800)
	for n := 0; n < maxLiveCommands; n++ {
		e := sequencedCommand(n, "stopLive", `{"sessionId":"old"}`)
		e.Timestamp = &stamp
		requireLiveCommand(t, l, f, e, "DONE")
	}
	// 同秒没有严格先后关系。
	// 满表应保守拒绝。
	// 不能用设备执行顺序代替平台时间。
	next := sequencedCommand(128, "stopLive", `{"sessionId":"old"}`)
	next.Timestamp = &stamp
	requireLiveCommand(t, l, f, next, "BUSY")
	later := sequencedCommand(129, "stopLive", `{"sessionId":"old"}`)
	requireLiveCommand(t, l, f, later, "DONE")
	requireLiveCommand(t, l, f, next, "BUSY")
	// 水位之前的保留项仍可精确重放。
	// 它与已经淘汰的旧身份不同。
	// 载荷冲突继续明确拒绝。
	retained := sequencedCommand(1, "stopLive", `{"sessionId":"old"}`)
	retained.Timestamp = &stamp
	requireLiveCommand(t, l, f, retained, "DONE")
	retained.Payload = json.RawMessage(`{"sessionId":"different"}`)
	requireLiveCommand(t, l, f, retained, "BAD_PAYLOAD")
	requireLiveCommand(t, l, f, sequencedCommand(130, "stopLive", `{"sessionId":"new"}`), "DONE")
}

// TestLiveJournalByteCapacityRejectsBeforeMutation 验证真实 JSON 字节预算。
// 控制字符和引号产生转义膨胀。
// 容量判定必须使用编码后的大小。
// 拒绝前后已提交日志完全相同。
// 较小的新请求仍可继续服务。
func TestLiveJournalByteCapacityRejectsBeforeMutation(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	rejected := false
	for n := 0; n < maxLiveCommands; n++ {
		e := sequencedCommand(n, "stopLive", `{"sessionId":"old"}`)
		// 控制字符和引号会被 JSON 转义。
		// 字符个数小于实际编码字节。
		// 测试专门覆盖这种膨胀。
		e.RequestID = strings.Repeat("\x01", 140) + fmt.Sprintf("-%d", n)
		session := strings.Repeat("\"", 128)
		e.Payload, _ = json.Marshal(map[string]string{"sessionId": session})
		before, _ := json.Marshal(l.journal)
		err := l.journal.record(e, session, true, "DONE")
		// 触发字节预算后检查事务未变。
		// 拒绝不能留下半条命令。
		// 控制层仍可回复 BUSY。
		if errors.Is(err, errControlCapacity) {
			after, _ := json.Marshal(l.journal)
			if !bytes.Equal(before, after) {
				t.Fatal("byte-budget rejection mutated committed state")
			}
			requireLiveCommand(t, l, f, e, "BUSY")
			rejected = true
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		if _, err := loadLiveJournal(l.journal.path); err != nil {
			t.Fatal(err)
		}
		if err = l.flush(context.Background(), f); err != nil {
			t.Fatal(err)
		}
	}
	// 确保样本真的触发预算。
	// 否则循环通过不代表覆盖容量边界。
	// 之后再验证小消息可继续服务。
	if !rejected {
		t.Fatal("fixture did not exercise byte budget")
	}
	requireLiveCommand(t, l, f, sequencedCommand(129, "stopLive", `{"sessionId":"small"}`), "DONE")
}

// TestLivePersistenceFailureStillStopsBeforeAction 验证真实存储故障。
// 用普通文件占据日志父目录。
// 命令必须返回 errControlState。
// 不能设置 changing、保存接单或发出确认。
// 不把持久化失败降级为普通 BUSY。
func TestLivePersistenceFailureStillStopsBeforeAction(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	// 普通文件不能成为日志目录。
	// 这是实际文件系统失败。
	// 无需模拟持久函数返回值。
	parent := filepath.Join(t.TempDir(), "not-directory")
	if err := os.WriteFile(parent, []byte("x"), 0600); err != nil {
		t.Fatal(err)
	}
	l.journal.path = filepath.Join(parent, "journal.json")
	// 属性操作会改变硬件，因此保存失败必须先阻断。
	// 同时检查错误类别、动作状态和确认数量。
	// 不能仅检查返回了某个错误。
	handled, err := l.command(context.Background(), f, sequencedCommand(1, "writeProperty", `{"identifier":"cameraEnabled","value":false}`))
	if !handled || !errors.Is(err, errControlState) || l.changing || len(f.sent) != 0 || len(l.journal.Commands) != 0 {
		t.Fatal("real storage failure was downgraded or action admitted")
	}
}
