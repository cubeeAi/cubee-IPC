// 分包测试故意保留三十五个分离区间。
// 三十二条限制必须导致第二个分包，而不是丢弃尾部。
// 逻辑总边界包含缺口，不能直接当成一个来源区间。
// 业务身份与文件名故意不同，以检查关联边界。
// 同一记录的公共字段必须在全部分包中保持一致。
// 没有检测器时空列表仍需明确编码。
// 校验使用最终 JSON 字节数，不能只数结构体字段。
// 被冻结内容被修改时必须拒绝恢复。
// 报告原始时间不会因重新读取而改变。
// 发件箱测试使用真正排他创建和目录同步。
// 重复保存同一条目只核对一致性。
// 视频删除只模拟文件回收，不声称模拟了整张卡掉电。
// 未确认报告在媒体文件删除后仍能读取。
// 不依赖 MQTT packetId 去判断跨连接的业务身份。
// 这些测试不连接真实平台，不代表后端已合并记录。
// 本文件用真实临时文件和人工索引验证报告冻结与跨删除保留。
// 不使用真实录像或外部 MQTT，不把这些结果当作板端媒体验收。
package recording

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// TestReportPartsAndIdentity 验证缺口保持、32 区间分包与稳定业务身份。
// 文件名与业务 recordingId 使用不同值，防止绑定到物理名称。
func TestReportPartsAndIdentity(t *testing.T) {
	index := Index{ID: "rec-00001794880800000000-1111111111111111", RecordingID: "rec-22222222222222222222222222222222", StartUTCUS: 1794880800000000, EndUTCUS: 1794880870000000, VolumeID: "01AB32CD", Complete: true}
	for i := 0; i < 35; i++ {
		index.Fragments = append(index.Fragments, Fragment{StartUS: uint64(i) * 2000000, EndUS: uint64(i)*2000000 + 1000000})
	}
	stamp := time.Now().UnixMilli()
	packets, err := buildReports(index, stamp)
	if err != nil || len(packets) != 2 {
		t.Fatalf("partition: %v %d", err, len(packets))
	}
	for n, packet := range packets {
		var event indexEvent
		if err = json.Unmarshal(packet, &event); err != nil {
			t.Fatal(err)
		}
		if event.Params.Part != n || event.Params.Count != 2 || event.Params.RecordingID != index.RecordingID || len(event.Params.Detections) != 0 || len(event.Params.Media) != 1 {
			t.Fatal("event contract changed")
		}
		// 超长录像的每个本地来源分片都继承同一持久卷号。
		if event.Params.Media[0].VolumeID != index.VolumeID {
			t.Fatalf("part %d lost the recording volume", n)
		}
		if len(event.Params.Media[0].Ranges) > 32 || len(packet) > 16384 {
			t.Fatal("packet budget exceeded")
		}
		if bytes.Contains(packet, []byte(index.ID)) {
			t.Fatal("physical filename became business identity")
		}
	}
	index.Reports = packets
	index.ReportedAt = stamp
	if err = validateReports(index); err != nil {
		t.Fatal(err)
	}
	index.Reports[0] = append([]byte(nil), packets[0]...)
	index.Reports[0] = bytes.Replace(index.Reports[0], []byte("continuous"), []byte("events"), 1)
	if validateReports(index) == nil {
		t.Fatal("frozen payload changed without rejection")
	}
}

// TestReliableReportSurvivesVideoRemoval 验证独立事件文件的持久边界。
// 媒体淘汰后原报告仍可重读，不能因文件名不存在而丢掉未确认事实。
func TestReliableReportSurvivesVideoRemoval(t *testing.T) {
	path := t.TempDir()
	dir := newTestDirectory(t, path)
	defer dir.Close()
	index := Index{ID: "rec-00001794880800000000-1111111111111111", RecordingID: "rec-22222222222222222222222222222222", StartUTCUS: 1794880800000000, EndUTCUS: 1794880801000000, Complete: true, Fragments: []Fragment{{StartUS: 0, EndUS: 1000000}}}
	var err error
	index.Reports, err = buildReports(index, time.Now().UnixMilli())
	if err != nil {
		t.Fatal(err)
	}
	if err = saveReport(dir, index); err != nil {
		t.Fatal(err)
	}
	// 原始内容重试不得换身份或时间，重复保存只核对一致性。
	if err = saveReport(dir, index); err != nil {
		t.Fatal(err)
	}
	saved, err := readReport(dir, index.ID)
	if err != nil {
		t.Fatal(err)
	}
	// 历史发件箱沿用原字节，保持旧报告未声明卷归属的事实。
	if bytes.Contains(saved.Packets[0], []byte("volumeId")) {
		t.Fatal("legacy report acquired a volume ID")
	}
	if !bytes.Equal(saved.Packets[0], index.Reports[0]) {
		t.Fatal("outbox rewrote frozen report")
	}
	marker := filepath.Join(path, index.ID+".mp4")
	if err = os.WriteFile(marker, []byte("fixture"), 0600); err != nil {
		t.Fatal(err)
	}
	if err = os.Remove(marker); err != nil {
		t.Fatal(err)
	}
	if _, err = readReport(dir, index.ID); err != nil {
		t.Fatal("video recycle removed reliable report", err)
	}
}
