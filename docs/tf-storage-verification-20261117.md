# TF 专用录像卡准备与验证：2026-11-17

本轮依据用户明确回复“确认，按此方案格式化并验证”执行。目标仅为 TF 分区 /dev/mmcblk0p1；保留分区表，不操作 U 盘或 NAND，不重启板卡或切换主控。录像模式与循环覆盖仍属于 [录像器设计](recording-design-20261117.md)，本页只验收介质准备。

## 实际操作与结果

| 项目 | 结果 |
| --- | --- |
| 目标身份 | 真实块设备 179:1，节点 rdev 为 b3:1；核对当前卡 CID、非符号链接、只读标志为 0 |
| 分区边界 | 起始 32768，长度 244244480 个 512 字节扇区，格式化前后相同 |
| 操作前占用 | TF 未挂载；/mnt/mmcblk0p1 为真实空目录 |
| 格式化 | 已执行 /sbin/mkfs.vfat -n CUBEE_REC /dev/mmcblk0p1，返回 0；引导扇区为 FAT32，卷标为 CUBEE_REC |
| 运行时挂载 | /mnt/mmcblk0p1，vfat，rw/noatime/nosuid/nodev/noexec，fmask=0177、dmask=0077 |
| 录像目录 | /mnt/mmcblk0p1/cubee/recordings，仅 root 可访问 |
| 有限写入 | 从 /dev/urandom 写入 1048576 字节，文件大小核对一致，sync 成功 |
| 读回 | 卸载、重新挂载均返回 0；重新读取 SHA-256 与卸载前一致 |
| 测试清理 | 仅删除本次创建的 .io-check-20261117.bin，已确认录像目录为空 |
| 最终容量 | 总计 122062624 KiB，已用 48 KiB，可用 122062576 KiB（约 116.4 GiB） |

整盘首扇区（包含 MBR 分区表）的格式化前、格式化后和最终 SHA-256 均为 b669940f158a88ddae29555ad642603d9a84644818af904723059c43eb38f315。没有重新分区或写整盘启动扇区。

随机测试文件在同步、卸载和重新挂载前后的 SHA-256 均为 bdda492e1d7763378674eb687bef653774bce4d0c03b3942ee5632ea3b8cb77c。此结果只证明本次 1 MiB 有限写入与重新挂载读回，不代表全盘容量、持续写入性能、断电保持或介质寿命通过；dd 的短时速率不作为录像性能基线。

## 原运行状态

- bootId 仍为 b9c46349-2822-4c07-846d-a62cd9e64b36，主控 PID 仍为 7840。
- 挂测 PID 仍为 7891，start tick 仍为 2116310；最新样本继续出现且 alive=1。
- oom_kill 为 0。未替换主控或媒体 ELF，未启动独立 MPP 样例。
- U 盘 /dev/sda1 仍挂载在原位置；本轮介质写入只发生在已授权 TF 分区。

## 交付边界与接续

当前是运行时挂载，未新增持久自动挂载配置，未执行重启或冷启动验证。后续录像启动应验证实际挂载和设备身份，卡缺失时不得创建 NAND 录像目录。

独立 Go 存储预检已通过主机和 ARM 构建，本轮没有把该 Go 工具部署到板端；实际介质验证使用板上已有 BusyBox 工具。没有实现或上报新的 MQTT formatStorage DONE、storageInfo 或录像能力。录像器、按时间循环覆盖、模式切换、AAC 和回放仍需后续实现和验收。

## 原始证据

忽略目录 build/recording-20261117/ 保留 format-authorized-preflight.json、format-table-before.json、format-execution.json、format-mount-readback.json、format-final-state.json、format-monitor-preserved.json。verify-format-evidence.py 逐项检查提示符、返回码、边界、摘要、进程和容量，汇总为 format-results.json；所有断言已通过。
