# 2026-11-16 实板网口与运行条件验证

通过用户释放的 COM8 实际执行，串口 115200/8N1、无流控、DTR/RTS=false；各次结束已关闭端口。没有 SSH；没有把主机 TCP/TLS 结果混作板卡结果。

## 参考与原始记录

快速测试手册 v1.1 实际文件为 `D:\Download\02_【北京迅为】itop-Hi3516CV610开发板快速测试手册v1.1.pdf`，22 页、3577240 字节，SHA-256 `3cc139b5ca33e853cd82a256807990d7ebf71373eef4bf3dc77ea9c2203566b9`。已提取阅读，渲染核对第 6～7 页的接路由器、ifconfig 和 ping 步骤；第 17～18 页区分系统时钟与 RTC。手册示例地址不是当前路由器配置。

证据在忽略目录 build/verification-20261116/：quick-manual/source.json、pages.json 与 page-06/07.png；board-short-queries.json、board-runtime-queries.json、board-network-storage-queries.json、board-applets-storage-queries.json、board-tls-runtime-inventory.json。整段脚本首轮输出含异常字符，后续以逐条查询、PromptReturned=true、UnexpectedCharacters=0 的记录为准。

## 有线网络

| 检查 | 实际结果 |
| --- | --- |
| 开发机 | WLAN 192.168.0.111/24，网关 192.168.0.1；用户确认与板卡同路由器/交换机 |
| 板卡出厂配置 | eth0 192.168.1.222/24，网关 192.168.1.1；原网关 ARP 未解析、ping 丢包 |
| 物理链路 | carrier=1、100 Mbps、full duplex；当时收发 errors=0 |
| 临时地址选择 | 主机对 192.168.0.222 做 ARP 探测未获响应，仅说明当时未观测到占用，不代表已有 DHCP 保留 |
| 临时配置 | eth0 192.168.0.222/24，默认网关 192.168.0.1；未改启动配置 |
| 网关 ICMP | 2 发 2 收，0% 丢包；0.629/1.004/1.380 ms 最小/平均/最大 |
| 开发机到板卡 ICMP | Windows ping 192.168.0.222，2 发 2 收，0% 丢包；2～486 ms，小样本不作吞吐/稳定性验收 |
| DNS | 板端 nslookup mqtt.cubee.chat 成功，返回 43.153.134.2；沿用原 DNS 配置，没有新增解析器 |
| MQTT 8883 TCP | 板端 timeout 5 busybox telnet mqtt.cubee.chat 8883，输出 Connected，退出 0；无 MQTT 身份、无 TLS 验证 |
| 实板 Go TLS/getConfig | 未执行；不能把 TCP 成功当作证书验证、身份认证或平台在线/版本通过 |

首次临时配置脚本在 ifconfig 后继续删除旧默认路由，但内核已随地址变化自动移除该路由，因此删除失败并触发回滚。保留 network-temporary-test.json；按实际行为省去多余删除后，通过记录为 network-temporary-test-fixed.json。最终仍使用临时 192.168.0.222。末次串口核对与 boot_id 一致，未重启；开发机直达结果见 host-to-board-ping.json，末次状态见 board-session-final-check.json。

本次有效命令：

```sh
ifconfig eth0 192.168.0.222 netmask 255.255.255.0 up
route add default gw 192.168.0.1 eth0
ping -c 2 -W 2 192.168.0.1
timeout 8 nslookup mqtt.cubee.chat
timeout 5 busybox telnet mqtt.cubee.chat 8883 </dev/null
```

若需恢复本次之前的运行时配置，在当前串口中执行以下命令；本轮没有执行此恢复，也没有重启：

```sh
ifconfig eth0 192.168.1.222 netmask 255.255.255.0 up
route add default gw 192.168.1.1 eth0
```

持久配置前需确认地址规划或租约；目前镜像未提供 udhcpc，未冒充 DHCP 成功。

## 时钟、CA 与 TLS 边界

- 起初系统和 RTC 均为 1970 年。开发机 UTC 与独立时钟读取相差约 3 秒，按开发机 Unix 秒单次执行 `date -u -s @1794808040` 成功，板端回读为 2026-11-16 05:47:20 UTC；随后读取 RTC 仍为 1970 年。未执行 hwclock 写入，不代表重启后时钟可自动保持或网络校时已实现。
- 常用 /etc/ssl、/usr/share/ca-certificates 目录和两个标准 CA 文件路径未找到；不据此断言任意路径均无证书。板端有 libssl.so.3/libcrypto.so.3，没有 openssl 命令。BusyBox ssl_client 的帮助仅有 FD/SNI 参数，没有用它替代带证书链及主机名校验的正式客户端。
- 从主机受验证 TLS 链得到 TrustAsia TLS RSA Root CA，主机用该单一根再次验证服务成功。公开 PEM 1968 字节送入 `/run/cubee-check-66ad9641/mqtt-root.pem`，板端与主机文件 SHA-256 均为 `76ae2d0df1228b565cf3533a7c22d59fc3683f240ce7192201072260fc6f0e27`。目录 0700、文件 0600；未改全局系统信任库，没有传输设备密钥。它只是后续显式 ca_cert_file 的准备，不算实板 TLS 握手通过。
- 证据：board-system-clock-test.json、board-system-clock-source.json、board-tls-clock-preflight.json、board-ca-transfer-fixed.json。首次公开 CA 单行输入被 shell 截断，取消未完成命令并改用短行 heredoc 后摘要一致；board-ca-transfer.json / board-ca-transfer-recovery.json 保留该过程。

## 内存、最小程序和 TF

- MemTotal 25748 KiB；本轮 MemAvailable 7160～7424 KiB 为不同时间快照，最小 C 测试后 7192 KiB；无 swap、未发现 cgroups 挂载。MMZ 总量 98304 KiB、占用 392 KiB、剩余 97912 KiB 为无摄像负载时的一次快照，不当作媒体峰值。
- 7260 字节的最小 C 产物经串口送入 /run，SHA-256 `4075438814c5e16cbfb43590340bcf87bcfe108f26f3bca595b120db62c9c064` 核对一致后运行成功，退出 0；BusyBox time -v 报告峰值 RSS 1536 KiB。未运行 MPP 链接探针、C 媒体主程序或 Go 主程序，不能把该数字当作应用预算。
- 当前 Go ARM 产物 6750368 字节；x86_64 主机单次真实 getConfig 峰值 RSS 12828 KiB，只说明主机行为，不能推算准确 ARM 峰值。尚未在约 7 MiB 余量内证明稳定运行；需要先确定 ARM 资源预算和有界监测/退出方案。
- /tmp 位于 UBI 根文件系统，不是内存盘；/run 为 tmpfs。本次只在 /run 留下公开 CA 和最小测试程序，没有把二进制写入 NAND 根分区。系统时钟与网络调整仅为运行时状态。
- TF `/dev/mmcblk0p1` 可见、未挂载；只读获取的引导扇区偏移 3 显示 `EXFAT   `。当前已注册文件系统中有 vfat、未列 exFAT，没有核对到可加载模块。手册要求 FAT32，不能把格式差异当作卡坏；没有挂载、格式化或写卡。

下一项先明确 ARM Go 控制程序的内存条件，再做实板带校验的 TLS/getConfig、真实安装清单 versionInfo 与客户端状态；不直接修改 bootargs/MMZ，也不停止未知服务来腾空间。正式视频仍按容量 1 的 startLive/startLiveSession 合同推进。

## 后续 Go 评估状态

本页“Go 尚未上板”与“只在 /run 留文件”是此前网口阶段状态。后续已通过 COM8 XMODEM-CRC 传输程序到本次专用 `/tmp/cubee-go-check-66ad9641/`，该目录位于 UBI 根文件系统，为普通应用测试文件，未刷写镜像或改分区。Go 离线装载失败，尚未进入 TLS/getConfig。详见 [Go 内存验证](go-memory-verification-20261116.md)；临时 TFTP 服务和本轮防火墙规则已清理，原有 Python 阻止规则保留。
