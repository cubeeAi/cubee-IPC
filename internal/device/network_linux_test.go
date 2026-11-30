// 主机回归覆盖网络字段进入普通 MQTT 属性的边界。
// 内存客户端捕获真实发布函数编码的字节，既可检查顶层变化集也可检查嵌套替换。
// 内核的 inotify 由临时目录驱动，测试文件的内容不会进入宿主解析器。
// 地址和路由用固定样本验证接口选择，避免依赖开发机是否接线或有默认路由。
package device

import (
	"context"
	"encoding/json"
	"net"
	"os"
	"path/filepath"
	"slices"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
)

// TestNetworkTelemetry 使用同一个协调器观察全量、撤址增量和重复通知的 MQTT 输出。
// 固定地址是文档测试网段。整个用例不会设置网口、连接代理或写系统解析器。
func TestNetworkTelemetry(t *testing.T) {
	live := testLive(t)            // 独立设备控制状态，不启动摄像头。
	client := &liveCaptureClient{} // 按发布顺序捕获消息。
	up := true                     // 已读到物理载波，和未读取状态有不同编码。
	dns := []string{"192.0.2.53"}
	live.exportAvailable = true
	live.network = &networkInfo{ConnectionType: "ethernet", LinkUp: &up, MAC: "02:00:00:00:00:01",
		IPAddress: "192.0.2.2", SubnetMask: "255.255.255.0", Gateway: "192.0.2.1", DNSServers: &dns}
	// 从真正的组包入口发布，验证 QoS、顶层键和对象编码，而不只检查内存结构。
	report := func(full bool) map[string]json.RawMessage {
		t.Helper()                 // 合包或增量断言出错时定位到实际的发布步骤。
		before := len(client.sent) // 一个触发点只能增加一个普通包。
		if err := live.publishOrdinary(context.Background(), client, full); err != nil {
			t.Fatal(err)
		}
		if len(client.sent) != before+1 {
			t.Fatalf("expected one new telemetry message, got %d", len(client.sent)-before)
		}
		m := client.sent[before] // 不复用上一轮捕获的消息。
		var fields map[string]json.RawMessage
		if err := json.Unmarshal(m.Payload, &fields); err != nil || m.QoS != 0 || m.Topic != live.topics.Telemetry {
			t.Fatalf("invalid ordinary telemetry: %v", err)
		}
		return fields
	}
	full := report(true) // 模拟连接首个或周期全量包。
	// 同一条消息同时有媒体许可和网络状态即证明没有额外拆包。
	if full["cameraEnabled"] == nil || full["microphoneEnabled"] == nil || full["networkInfo"] == nil {
		t.Fatal("network and media properties missing from shared full report")
	}
	// 默认关闭值随首次全量同包发送，下面的增量仍只带变化的网络对象。
	if string(full["notificationMode"]) != `"off"` {
		t.Fatal("notificationMode must default to off in full telemetry")
	}
	if string(full["recordingExportVersion"]) != "1" {
		t.Fatal("recording export capability missing from first full telemetry")
	}
	// 释放租约后，后端会以这一对象覆盖旧对象；MAC 和显式 false 必须仍然可见。
	up = false          // 初次发布时的 true 已冻结在比较基线中。
	empty := []string{} // DNS 已明确清空，数组必须保留。
	live.network = &networkInfo{ConnectionType: "ethernet", LinkUp: &up, MAC: "02:00:00:00:00:01", DNSServers: &empty}
	delta := report(false) // 只有网络属性产生变化。
	// 顶层只能有两个协议元数据及一个变化属性。
	if len(delta) != 3 || string(delta["schemaVersion"]) != "1" || delta["ts"] == nil {
		t.Fatal("delta contains unrelated properties or lacks metadata")
	}
	// 保留原始 JSON 类型，防止 false、[] 与字段缺失被 Go 零值混淆。
	var fields map[string]json.RawMessage
	if err := json.Unmarshal(delta["networkInfo"], &fields); err != nil {
		t.Fatal(err)
	}
	// 严格核对剩余四键；多出来的网关、掩码或 IP 都会留脏平台快照。
	if len(fields) != 4 || string(fields["mac"]) != `"02:00:00:00:00:01"` || string(fields["connectionType"]) != `"ethernet"` ||
		string(fields["linkUp"]) != "false" || string(fields["dnsServers"]) != "[]" {
		t.Fatalf("address withdrawal did not replace the entire object: %v", fields)
	}
	// 相同租约或两类监听器先后报告同一事实时，QoS 0 消息数不应增加。
	if err := live.publishOrdinary(context.Background(), client, false); err != nil || len(client.sent) != 2 {
		t.Fatalf("unchanged network republished: %v", err)
	}
	// 周期全量即便没有变化也继续校准，且必须使用撤址后的完整快照。
	if next := report(true); string(next["networkInfo"]) != string(delta["networkInfo"]) || next["cameraEnabled"] == nil ||
		string(next["notificationMode"]) != `"off"` || string(next["recordingExportVersion"]) != "1" {
		t.Fatal("full report did not preserve latest snapshot")
	}
	// 在同一协调器上尝试平台写入，必须走既有拒绝分支，不能接单后修改采集值。
	command := liveCommand("network-read-only", "writeProperty", `{"identifier":"networkInfo","value":{}}`)
	if err := live.property(context.Background(), client, command); err != nil {
		t.Fatal(err)
	}
	// 通过最终业务确认核对拒绝原因；传输发布成功本身不足以证明属性只读。
	var ack cubee.CommandAck
	if err := json.Unmarshal(client.sent[len(client.sent)-1].Payload, &ack); err != nil || ack.OK || ack.Code != "UNSUPPORTED" {
		t.Fatalf("unexpected network write result: %v %s", err, ack.Code)
	}
}

// TestNetworkResolverEvents 重现 DHCP 的临时文件加 rename 流程，两次替换跨越不同 inode。
// 收到文件变化通知后才采样；不用周期任务等待下一次刷新，也不操作主机 DNS。
func TestNetworkResolverEvents(t *testing.T) {
	n := &wiredNetwork{name: "missing-test-if", resolver: filepath.Join(t.TempDir(), "resolv.conf")}
	updates, stop := n.watch() // 文件尚不存在时就要能订阅创建通知。
	defer stop()
	// 解析器不可读与明确无 DNS 在平台上有不同含义。
	if s := n.snapshot(); s.DNSServers != nil || s.LinkUp != nil || s.IPAddress != "" {
		t.Fatal("unavailable DNS or interface became a fabricated value")
	}
	// 超时只用于明确暴露漏通知，不能依赖主控全量定时器使测试通过。
	await := func() {
		t.Helper()
		select {
		case <-updates: // 后续从文件重新采样，不从通知提取 DNS 内容。
		case <-time.After(2 * time.Second): // 小于默认的全量校准周期。

			t.Fatal("missing DNS file notification")
		}
	}
	for _, tc := range []struct {
		content string   // 写入临时解析器的有效配置文本。
		want    []string // 值和使用顺序必须与实际文件一致。
	}{
		// 混合 IPv4、IPv6 及第四项，核对地址族与三项截断。
		{"nameserver 192.0.2.11\nnameserver 2001:db8::2\nnameserver 192.0.2.12\nnameserver 192.0.2.13\n", []string{"192.0.2.11", "2001:db8::2", "192.0.2.12"}},
		// 有其他配置而无 nameserver，仍应明确报告空数组。
		{"search example.invalid\n# no configured DNS\n", []string{}},
	} {
		// 检查与单板一致的原子替换；临时文件名本身不承载使用中的解析器配置。
		if err := os.WriteFile(n.resolver+".new", []byte(tc.content), 0600); err != nil {
			t.Fatal(err)
		}
		// rename 完成后原先的文件描述符即使仍可读，也不代表当前解析器。
		if err := os.Rename(n.resolver+".new", n.resolver); err != nil {
			t.Fatal(err)
		}
		await()
		got := n.snapshot().DNSServers // 真实读取目标路径，不能从测试用例直接回填。
		// slices.Equal 会把 nil 与空切片视作相等，报文协议必须另行区分。
		if got == nil || *got == nil || !slices.Equal(*got, tc.want) {
			t.Fatalf("snapshot lost resolver order/empty list: %v", got)
		}
	}
	// 文件随后被移除，整对象里的 DNS 字段也要随之省略，不能保留最后一次成功值。
	if err := os.Remove(n.resolver); err != nil {
		t.Fatal(err)
	}
	await()
	// 读取失败或仅有非法配置时都无法断言用户明确配置了零个服务器。
	if n.snapshot().DNSServers != nil || nameservers("nameserver invalid") != nil {
		t.Fatal("unavailable DNS treated as an explicitly empty configuration")
	}
}

// TestNetworkIPv4Routes 验证多地址接口取本次会话源地址及它自己的掩码。
// 测试输入同时含其他接口的默认路由、失效路由和同口的两条不同 metric。
func TestNetworkIPv4Routes(t *testing.T) {
	// 掩码使用与接口查询相同的四字节格式，各地址独立持有前缀。
	addr := func(ip string, prefix int) net.Addr {
		return &net.IPNet{IP: net.ParseIP(ip), Mask: net.CIDRMask(prefix, 32)}
	}
	// 未指定地址永远不能作为可上报的 IPv4 占位。
	addrs := []net.Addr{addr("0.0.0.0", 0), addr("192.0.2.1", 24), addr("198.51.100.7", 27)}
	// 目标源地址排在后面，能发现选第一个地址或借用第一个掩码的问题。
	ip, mask := wiredIPv4(addrs, net.ParseIP("198.51.100.7"))
	if ip != "198.51.100.7" || mask != "255.255.255.224" {
		t.Fatalf("wrong source IP/mask: %s %s", ip, mask)
	}
	// 连接的旧源 IP 仍被测试持有，也不得让它通过一次空的内核地址列表复活。
	if ip, mask := wiredIPv4(nil, net.ParseIP(ip)); ip != "" || mask != "" {
		t.Fatalf("withdrawn source leaked: %q %q", ip, mask)
	}
	// 行序故意与优先级不同，无 UP 标志的路由也不得中选。
	table := "other 00000000 0F0200C0 0003 0 0 1 00000000\n" +
		"wired 00000000 0E0200C0 0002 0 0 1 00000000\n" +
		"wired 00000000 0D0200C0 0003 0 0 20 00000000\n" +
		"wired 00000000 010200C0 0003 0 0 10 00000000\n"
	// 样本中的 010200C0 是本目标架构的 /proc/net/route 原始表示。
	if got := defaultGateway(table, "wired"); got != "192.0.2.1" {
		t.Fatalf("wrong default gateway: %s", got)
	}
	// 更优的直连默认路由没有网关，不能沿用次优路由的 via 地址。
	if got := defaultGateway(table+"wired 00000000 00000000 0001 0 0 5 00000000", "wired"); got != "" {
		t.Fatalf("invented gateway for on-link default: %s", got)
	}
}

// TestNetworkResolverLink 验证配置在 /etc、实际 DNS 在运行目录的布局。
// 只替换目标文件不会在配置目录产生通知；必须观察目标所在目录。
// 将链接切换到第三个目录后，再次写入必须从新目标唤醒，不依赖旧 watch。
func TestNetworkResolverLink(t *testing.T) {
	base := t.TempDir()                        // 模拟配置文件目录和运行目录位于不同位置。
	link := filepath.Join(base, "resolv.conf") // 读取者在链接切换前后使用同一路径。
	// 目标使用相同文件名，迫使监听器按路径而非仅按 basename 识别。
	first := filepath.Join(t.TempDir(), "active.conf")
	second := filepath.Join(t.TempDir(), "active.conf") // 初始目录的监听覆盖不到此处。
	// 写入目标 inode，与 DHCP 通过 rename 直接替换配置路径的用例互补。
	write := func(path, content string) {
		t.Helper()
		if err := os.WriteFile(path, []byte(content), 0600); err != nil {
			t.Fatal(err)
		}
	}
	point := func(target string) {
		t.Helper()
		// 先建临时链接再原子替换，避免偶发的无配置窗口影响预期次序。
		if err := os.Symlink(target, link+".new"); err != nil {
			t.Fatal(err)
		}
		if err := os.Rename(link+".new", link); err != nil {
			t.Fatal(err)
		}
	}
	// 监听开始前两个目标已存在，初始化本身不构成变化事件。
	write(first, "")
	write(second, "")
	point(first)
	n := &wiredNetwork{name: "missing-test-if", resolver: link}
	events, stop := n.watch()
	defer stop()
	// 切换目标目录会产生不同类型的文件事件；测试消费同一个单槽通知。
	expect := func(want []string) {
		t.Helper()
		// 通知允许合并。只有从当前配置路径读到期望内容才算这个步骤完成。
		deadline := time.After(2 * time.Second)
		for {
			select {
			case <-events:
				dns := n.snapshot().DNSServers // 以读取者通过符号链接看到的值为准。
				if dns != nil && slices.Equal(*dns, want) {
					return
				}
			case <-deadline: // 无变化事件时失败，不主动采样绕过监听。
				t.Fatal("unobserved DNS change through symlink", want)
			}
		}
	}
	// 链路本地 IPv6 的接口限定符是解析器语法，上报字段仅包含地址。
	write(first, "nameserver fe80::1%eth0\n")
	expect([]string{"fe80::1"})
	point(second) // 此时新目标可读，且明确没有 DNS 配置。
	expect([]string{})
	// 最后只写新目标，确认切换链接时已同步完成目录登记。
	write(second, "nameserver 192.0.2.53\n")
	expect([]string{"192.0.2.53"})
}
