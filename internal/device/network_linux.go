// Linux 板端的接入网口由启动配置和已建立的 MQTT 连接确定。
// 网络数据是本地内核与解析器的即时视图，不持久化到用户属性文件。
// 读取期间 DHCP 仍可更新状态，后续网络通知会触发完整重读。
// 平台按顶层键替换对象，每个可选字段都只在此次采样有证据时设置。
package device

import (
	"encoding/binary"
	"io"
	"net"
	"net/netip"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"golang.org/x/sys/unix"
)

// networkInfo 是本次采集的完整只读对象。每次构建新值，地址撤销后自然移除旧字段。
// 指针区分无法确认与已确认的 false、空列表；未知属性不会编码为 null。
type networkInfo struct {
	// ConnectionType 来自已确认的有线接口；该合同没有其他可编码的连接类型。
	ConnectionType string `json:"connectionType"`
	// LinkUp 区分断线与载波不可读；在线状态由平台连接独立维护。
	LinkUp *bool `json:"linkUp,omitempty"`
	// MAC 是本次内核接口的链路层地址，与云端接入 IP 无关。
	MAC string `json:"mac,omitempty"`
	// IPAddress 只取当前接口地址，不从网络就绪文件恢复 DHCP 历史租约。
	IPAddress string `json:"ipAddress,omitempty"`
	// SubnetMask 与选中的 IPv4 共用一条内核记录，不能从别的别名补齐。
	SubnetMask string `json:"subnetMask,omitempty"`
	// Gateway 缺省也允许本子网通信；读取失败不应阻止其余字段发布。
	Gateway string `json:"gateway,omitempty"`
	// DNSServers 的元素保留使用顺序，非 nil 的空切片编码为 []。
	DNSServers *[]string `json:"dnsServers,omitempty"`
}

// wiredNetwork 固定一次 MQTT 连接使用的接口及只读数据源。
// source 仅用于优先选中仍属于这个接口的本地地址，连接旧地址不能当成当前事实。
type wiredNetwork struct {
	// name 属于当前会话，resolver 路径同时供快照读取和目录事件过滤使用。
	name, resolver string
	source         net.IP // 会话级地址副本，IPv6 源同样可用来识别有线接口。
}

// sourceInterface 用本地源地址匹配接口，不发数据包，也不依赖默认路由只有一条。
// net.Interfaces 和 Addrs 都取自内核，因此可用于未导出板级配置的旧版启动器。
// 同一地址出现在多个网口时，只在其中包含明确配置的网口时采用该口。
func sourceInterface(source net.IP, configured string) string {
	if source == nil { // 构建初始快照时允许只依据板级声明。
		return configured
	}
	// 只在建立会话时枚举一次。既有配置可在枚举失败时定位该板唯一的接入网口。
	interfaces, err := net.Interfaces()
	if err != nil {
		return configured
	}
	name := configured // 源地址刚被撤销时仍能观察同一物理口的载波。
	matches := 0
	for _, iface := range interfaces {
		// MQTT 可经 IPv6 建立连接，定位出口时同时考虑两种地址族。
		addrs, _ := iface.Addrs() // 接口消失时视为没有可匹配的地址。
		for _, addr := range addrs {
			ip, ok := addr.(*net.IPNet)
			if !ok || !ip.IP.Equal(source) { // Equal 兼容 IPv4 的四字节与映射表示。
				continue
			}
			// 重复配置同一 IP 时，实际匹配到单板声明可解除歧义。
			if iface.Name == configured {
				return configured
			}
			name = iface.Name
			matches++ // 每块接口最多计一次，别名不会增加歧义计数。
			break
		}
	}
	// 仍有歧义时不能把另一块网卡的 MAC 和地址附到本设备状态上。
	if matches > 1 {
		return ""
	}
	// DHCP 在握手后撤下地址时使用原单板声明；没有声明也没有匹配则省略。
	return name
}

// sessionNetwork 以实际 TCP 源地址和单板配置确定接入网口；旧启动器无需迁移配置。
// 当前会话内接口名称固定，变化时优先使用该接口上仍然生效的源地址。
// 选择失败时跳过整个属性，不因缺少网络遥测而中断当前控制连接。
func sessionNetwork(client mqtt.Client) *wiredNetwork {
	// 仅查询传输对象保存的本地端点，函数不持有、关闭或重新使用 TCP 句柄。
	var source net.IP
	if conn, ok := client.(interface{ LocalIP() net.IP }); ok {
		source = conn.LocalIP()
	}
	configured := os.Getenv("CUBEE_IFACE") // 与 DHCP 脚本共享板级配置。
	name := sourceInterface(source, configured)
	// 本地配置用于 sysfs 路径。Linux 接口名预算包含结尾的 NUL。
	if name == "" || name == "." || name == ".." || len(name) >= unix.IFNAMSIZ || strings.ContainsRune(name, '/') {
		return nil
	}
	dir := filepath.Join("/sys/class/net", name)
	// 无显式板级声明时只认有设备节点的接口，跳过 bridge、veth 等软件链路。
	if name != configured {
		if _, err := os.Stat(filepath.Join(dir, "device")); err != nil { // 包括无法确认的情况。
			return nil
		}
	}
	// 回环及非以太网封装在 type 已能识别。无线设备同样可能标记为 ARPHRD_ETHER。
	if strings.TrimSpace(networkFile(filepath.Join(dir, "type"), 32)) != strconv.Itoa(unix.ARPHRD_ETHER) {
		return nil
	}
	for _, wireless := range []string{"wireless", "phy80211"} {
		// 权限或其他读取错误不能证明无线标记不存在。
		if _, err := os.Lstat(filepath.Join(dir, wireless)); !os.IsNotExist(err) {
			return nil
		}
	}
	resolver := os.Getenv("CUBEE_RESOLV") // 只读实际文件，不执行租约或 shell 配置。
	if resolver == "" {
		// 老启动器使用系统解析器的标准路径。
		resolver = "/etc/resolv.conf"
	}
	return &wiredNetwork{name: name, resolver: filepath.Clean(resolver), source: source}
}

// readNetworkFile 只读取有界普通文件，兼容大小为零的 procfs/sysfs 节点。
// 解析器路径意外变成 FIFO 时非阻塞打开再检查类型，不能卡住 MQTT 控制循环。
// 超限和读取错误均返回未知；成功读取空文件须与这些故障区分。
func readNetworkFile(path string, limit int64) (string, bool) {
	f, err := os.OpenFile(path, os.O_RDONLY|unix.O_NONBLOCK, 0)
	if err != nil {
		return "", false
	}
	// 每份文件独立持有到本次读取结束，不在长生命周期的会话内缓存描述符。
	defer f.Close()
	stat, err := f.Stat() // 核对已打开的对象，避免路径被 rename 后检查错文件。
	if err != nil || !stat.Mode().IsRegular() {
		return "", false
	}
	// 多读一字节以区分刚好达到上限与内容被截断；部分 DNS 列表不能冒充全量。
	data, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil || int64(len(data)) > limit { // 读取中途失败时丢弃不完整的前缀。
		return "", false
	}
	return string(data), true
}

// networkFile 用于空文本和读取失败均表示未知的内核字段。
func networkFile(path string, limit int64) string {
	value, _ := readNetworkFile(path, limit)
	return value
}

// snapshot 只读采样；接口短暂消失或某一来源失效时，其他可确认的字段仍可上报。
// 只在首报基线、全量校准及网络通知时执行，不依赖存储或媒体定时器。
func (n *wiredNetwork) snapshot() *networkInfo {
	if n == nil {
		return nil
	}
	// 从空对象开始，因此读取可选字段失败不需要查找并清理上次快照。
	result := &networkInfo{ConnectionType: "ethernet"}
	// carrier 反映物理网线。接口管理状态、租约就绪和 MQTT 状态均不能替代它。
	carrier := strings.TrimSpace(networkFile(filepath.Join("/sys/class/net", n.name, "carrier"), 32))
	if carrier == "0" || carrier == "1" {
		up := carrier == "1"
		result.LinkUp = &up // 非 nil 才表示已从驱动确认。
	}
	if iface, err := net.InterfaceByName(n.name); err == nil { // 同名口重建后重新取当前 ifindex。
		// 标准六字节格式刚好占用合同允许的 17 个字符。
		if len(iface.HardwareAddr) == 6 {
			result.MAC = strings.ToUpper(iface.HardwareAddr.String())
		}
		addrs, _ := iface.Addrs()
		result.IPAddress, result.SubnetMask = wiredIPv4(addrs, n.source)
	}
	// 只看目标接口当前生效的路由；DHCP 曾经下发的值可能已过期。
	result.Gateway = defaultGateway(networkFile("/proc/net/route", 64<<10), n.name)
	// DNS 是系统解析器状态，独立于接口地址是否仍存在。
	if data, ok := readNetworkFile(n.resolver, 16<<10); ok {
		result.DNSServers = nameservers(data) // 包括可读空文件。
	}
	return result
}

// wiredIPv4 只接受接口上仍存在的 IPv4，掩码取自同一条地址记录。
// IPv6 MQTT 或地址撤换时取该板有线口的首个可用 IPv4，不复用旧地址的掩码。
func wiredIPv4(addrs []net.Addr, source net.IP) (string, string) {
	// 临时借用本次 Addrs 的记录，返回的字符串不再引用内核快照。
	var selected *net.IPNet
	for _, addr := range addrs {
		ip, ok := addr.(*net.IPNet)
		if !ok || ip.IP.To4() == nil || ip.IP.IsUnspecified() || ip.IP.IsMulticast() || ip.IP.IsLoopback() {
			continue
		}
		// 单板 DHCP 正常只配置一个 IPv4。MQTT 使用 IPv6 时也应报告现有 IPv4。
		if selected == nil {
			selected = ip
		}
		// 多个地址共存时实际 MQTT 源地址优先于枚举顺序。
		if ip.IP.Equal(source) {
			selected = ip // 只使用当前仍分配给接口的匹配项。
			break
		}
	}
	if selected == nil {
		return "", ""
	}
	// Size 同时校验位数和掩码连续性；无法确认的掩码单独省略。
	if _, bits := selected.Mask.Size(); bits == 32 {
		return selected.IP.String(), net.IP(selected.Mask).String() // 点分形式，掩码不发 CIDR 前缀长度。
	}
	return selected.IP.String(), ""
}

// defaultGateway 解码 Linux 主路由表，单板 DHCP 在该表安装默认路由。
// 同口按最低 metric 选择，直连默认路由没有下一跳；其他接口的默认路由不作候选。
func defaultGateway(table, name string) string {
	var gateway string
	var best uint64 // metric 可能为零，不能借零值表示尚无候选。
	found := false
	// Destination 和 Mask 同时为零才是默认路由，更具体的主机路由不参与选举。
	for line := range strings.SplitSeq(table, "\n") {
		f := strings.Fields(line)
		if len(f) < 8 || f[0] != name || f[1] != "00000000" || f[7] != "00000000" {
			continue
		}
		// 内核以十六进制输出 flags 和下一跳，以十进制输出 metric。
		flags, e1 := strconv.ParseUint(f[3], 16, 32)
		metric, e2 := strconv.ParseUint(f[6], 10, 32)
		raw, e3 := strconv.ParseUint(f[2], 16, 32)
		// 拒绝路由即使携带下一跳也不能作为可用网关上报。
		if e1 != nil || e2 != nil || e3 != nil || flags&unix.RTF_UP == 0 || flags&unix.RTF_REJECT != 0 || (found && metric >= best) {
			continue
		}
		// /proc/net/route 将网络序地址作为宿主整数打印，先还原内存中的四个字节。
		found, best, gateway = true, metric, ""
		// 低 metric 的直连项也参与比较，避免误报仅在次选路径上出现的网关。
		if flags&unix.RTF_GATEWAY != 0 && raw != 0 {
			var ip [4]byte
			binary.NativeEndian.PutUint32(ip[:], uint32(raw))
			gateway = netip.AddrFrom4(ip).String()
		}
	}
	return gateway
}

// nameservers 按解析器顺序返回前三个有效地址，IPv6 使用标准紧凑文本。
// 可读且没有 nameserver 配置时返回显式空数组；仅有损坏配置时保留未知语义。
func nameservers(data string) *[]string {
	servers := make([]string, 0, 3) // nil 切片会被 JSON 编码为 null。
	// 损坏的 nameserver 行与完全没有该指令含义不同，前者不能声称明确无配置。
	invalid := false
	for line := range strings.SplitSeq(data, "\n") {
		// 忽略搜索域、选项和注释，不能把其他配置文本作为地址交给平台。
		if i := strings.IndexAny(line, "#;"); i >= 0 {
			line = line[:i]
		}
		f := strings.Fields(line)
		if len(f) == 0 || f[0] != "nameserver" {
			continue
		}
		if len(f) != 2 { // 有 nameserver 指令但没有单个可用值。
			invalid = true
			continue
		}
		ip, err := netip.ParseAddr(f[1]) // 解析字面地址，不用 LookupHost 解析不受信的名字。
		if err != nil {
			invalid = true
			continue
		}
		// IPv6 链路本地解析器可带 %接口。平台字段只容纳地址本身，保留原顺序。
		servers = append(servers, ip.WithZone("").String())
		// 合同只取实际顺序的前三个地址。后面的服务器不改变当前可见快照。
		if len(servers) == 3 {
			break
		}
	}
	if invalid && len(servers) == 0 {
		return nil
	}
	return &servers
}
