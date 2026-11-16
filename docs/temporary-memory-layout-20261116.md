# 临时 64 MiB / 64 MiB 直播验证方案（待用户授权）

后续状态：用户已授权固定并完成正常重启验证；当前以 [固定布局](memory-layout-20261116.md) 为准。下文保留当时临时方案。

当前实测：SC4336P 720p15 单路 MMZ 占用快照 37880 KiB；原 Linux 32 MiB 下，完整 Go 程序与 C 采集刚接上即触发 2 MiB 系统余量保护，返回 125。无 OOM；已恢复 overcommit=0，MMZ 回到 392 KiB。本轮 C/Go 30 帧及 IDR 验证未通过，不能记为桥接通过。

建议仅下一次启动将 128 MiB 划为 Linux 64 MiB / MMZ 64 MiB。MMZ 从 0x44000000 开始，64 MiB 到 0x48000000；与 Linux [0x40000000,0x44000000) 不重叠。实测约 37 MiB 的单路媒体配置在此 MMZ 预算内，完整 WebRTC 稳定性仍须实测。

执行边界：

1. 用户授权后，通过 COM8 执行一次正常重启并中断 2 秒自动启动；先读取 U-Boot printenv bootargs bootcmd，核对与当前只读结果一致。
2. 仅用 setenv 在 U-Boot RAM 中把 bootargs 的 mem=32m 改为 mem=64m，并增加 init=/bin/sh；其余根文件系统、分区和控制台参数原样保留。不使用 saveenv，不写内核或任何分区。
3. 使用现有 bootcmd 启动现有 NAND 内核。原 bootcmd 为 nand read 0x41000000 0x100000 0x400000; bootm 0x41000000。若实际读取不一致，先停止重新评估。
4. init=/bin/sh 跳过整个 rcS，防止厂家的固定 32/96 加载参数与新布局重叠。只挂载 proc/sysfs/devtmpfs/run 等所需运行文件系统，核对 /proc/cmdline、MemTotal，确认没有预先装载 ot_mmz。
5. 进入 /topeet_test/ko/load3516cv610，调用现有匹配加载脚本：./load3516cv610_20s_debug -i -sensor0 sc4336p -mmz_start 0x44000000 -mmz_size 64M。脚本确实提供这两个参数。核对模块加载和 /proc/umap/media-mem；失败时不启动采集。
6. 恢复本轮运行时 IP 192.168.0.222/24、网关 192.168.0.1、正确 UTC 时间和公开 CA。凭据继续通过无回显 read 数据行注入，不写启动项。
7. 先重复 C/Go 探针，再运行有时限、监测 RSS/系统余量的 MQTT/LiveKit 联调。临时 overcommit 测试仍遵循已有授权，测试结束恢复 0。不执行原 S50_autorun 的额外外围测试。
8. 回退：由于未 saveenv 且未修改持久加载脚本，下次重新上电/重启会使用原 mem=32m、原 rcS 和原 32/96 布局。测试完毕按用户决定是否保留本次临时启动供手机验收；明确记录当前布局，绝不描述成已持久解决。

风险与待确认：会中断当前运行，临时启动环境需要手工加载驱动和网络；还未实际验证 64/64 启动或完整 WebRTC 峰值。没有完成固件恢复演练，不能承诺恢复验证已通过。此方案利用不保存启动环境的可回退路径；出现参数不符或启动异常时停止，保留串口日志。

依据：build/live-bringup-20261116/boot-plan-readonly.json、go-media-1-final.json；build/memory-verification-20261116/board-load3516cv610_20s_debug.sh。此文档准备完成不代表已获授权或已执行。
