# 板端启动服务

面向当前 iTOP-Hi3516CV610 / SC4336P、Linux/MMZ 64/64。实际安装见 [记录](../../docs/startup-network-time-20261117.md)，后续正常重启和日志修正见 [验收](../../docs/boot-acceptance-20261117.md)。安装时保留原进程，后续已获授权进入受管运行并继续挂测。

## 构建和准备

~~~sh
source scripts/dev-env.sh
make build-startup-net-tools
make build-startup-net-tools-host
python3 scripts/prepare-board-startup.py --original-s50 /path/to/verified-S50_autorun --output-directory build/startup-stage
~~~

从固定官方归档校验后构建，不替换厂家 /bin/busybox；配置为 net-tools.config。许可证和对应来源在 licenses/busybox/。输出摘要以实际 build/startup-net-tools/{host,armv7}/manifest.json 为准，上游构建时间戳会影响最终字节；源码、配置和编译环境均有固定入口。

prepare-board-startup.py 只生成公开文件、板级补丁、安装与下一次开机启用脚本；拒绝未知 S50 原件和覆盖旧准备目录。不打包应用 OTA、不携带设备密钥，不自行部署、设地址、校时或重启。

## 运行约定

- runtime.example.conf 是 root 专用配置模板；安装到 /etc/cubee/runtime.conf，0600。父目录为 0700。
- 当前 iTOP / SC4336P 模组使用 `CUBEE_DAYLIGHT_FILTER=1`。监督器首次启动前运行板级脚本设置日间滤光片，作用于直播和新录入的视频。已确认本板用 `0x02` 后直播颜色正常。仅预留 GPIO 的模组设为 `0`，旧配置缺省为 `0`。
- 独立身份版在 runtime.conf 中设置 `CUBEE_FACTORY_DIR=/etc/cubee/factory`，由 fstab 只读挂载 `ubi2:factory`。卷根归 root 所有，权限 0700，内含 0600 的 device-id、device-secret。启动时将公共模板中的 `@CUBEE_DEVICE_ID@` 替换为校验后的设备编号，私有配置只写入运行目录。身份缺失或权限不符时拒绝启动。旧版不设置该变量，继续使用原配置和密钥。
- device-secret 为另行安全提供的单行数据文件，0600；读取后只在应用环境中导出，不 source、不放在参数中。
- S90 首先验证文件和权限，发现已有匹配主控立即保留；新运行链为 DHCP → 首次 NTP 同步 → MAIN。所有 ready、supervise 和轮转日志在 /run。
- ntp-hook 只在已同步时写 RTC 和 time-floor；未同步 stratum=16 不作成功标记。失败继续有界间隔重试，不关闭 TLS 校验。
- 主控非零退出保持 down；其他意外退出最多 5 次短时重启，间隔 10 秒。BusyBox runsv 不识别 finish 的 125 特殊退出，因此用它自己的控制 FIFO 请求 down。
- 运维使用 cubee-service check/status/start。后续已进入受管运行时，可用 /opt/cubee/bin/busybox-net sv status /run/cubee/services/main 检查，用 sv down/up 显式停止/恢复；应先查看主控故障记录并核对配置，不直接清空持久控制日志。

安装时只启用下次开机入口并保留原挂测。随后已完成一次正常重启验收；run/finish 脚本必须 exec 2>&1，确保主控与媒体服务的标准错误进入 runsv 的 stdout 日志管道。sv 显示的运行秒数会受初始 NTP 跳时影响，实际资源与运行时长按 /proc 单调时间记录。

## 隔离集成验证

先构建 host 工具，在隔离开发环境以 root 运行：

~~~sh
python3 tools/board-startup/test_startup.py
~~~

测试只在私有临时目录写配置，真实网络与时间命令由替身代替；实际运行 BusyBox ash、runsv、svlogd 验证信号/回收和额度。覆盖主控启动前的网络/时间门禁与凭据边界，不替代真实板卡冷启动。
