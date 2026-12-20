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
