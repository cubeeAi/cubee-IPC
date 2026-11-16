# 2026-11-16 固定 Linux 64 MiB / MMZ 64 MiB

用户在真实手机直播通过后明确要求“把临时方案固定下来”。已修改并保存 U-Boot 环境，以及板端配套的厂家加载配置；随后执行 U-Boot reset，从 NAND 重新读取环境并正常 /sbin/init 启动，实测生效。没有改分区、刷写内核或根文件系统镜像。

| 区域 | 首尾物理地址 | 配置 |
| --- | --- | --- |
| Linux | 0x40000000–0x43ffffff | bootargs mem=64m |
| MMZ | 0x44000000–0x47ffffff | mmz_start=0x44000000，mmz_size=64M |

原 bootcmd 保持 nand read 0x41000000 0x100000 0x400000; bootm 0x41000000。根文件系统、mtdparts、console 等原参数保持；没有保留临时 init=/bin/sh。saveenv 确实写入 env 区，日志显示 Erasing/Writing to NAND OK；不能再描述成“仅 RAM 临时参数”。

板端变更：

- /etc/init.d/S50_autorun：先检查 mem=64m，再以明确的 64/64 参数调用 MPP；原有其他启动动作未重写。
- /topeet_test/ko/load3516cv610/load3516cv610_20s_debug：默认 MMZ 起点/大小及说明同步为 0x44000000/64M，避免手工默认加载回到重叠的 32/96。
- 原件位于 /root/cubee-memory-backup-20261116/，没有放入会扫描执行 S* 的 init 目录。保留 S50_autorun、load3516cv610_20s_debug 和只读保存的 env.mtd1（524288 字节）。该环境逻辑备份不是整片 NAND/OOB/坏块恢复演练。

| 文件 | 原 SHA-256 | 当前 SHA-256 |
| --- | --- | --- |
| S50_autorun | a22d44076c593ce599674d96a813e99f01c60f0264b7efff4539f358199a0103 | d69a10a9c98ccba67af3b0f975c5a1bc5d648cf6625fbb0a0dd3eb262319f3de |
| load3516cv610_20s_debug | 2aa61350e2f8629a058be771b6a7bd71583a4a675986c4531dbe2ca15160c582 | 2b3208d8075053e4ac69eba250ca2ec44de3599742e299baf306694787a49aa4 |

源码中的板级补丁为 boards/hi3516cv610-sc4336p/*64m.patch；scripts/prepare-memory-layout.py 只接受这两个原件的精确摘要，产生补丁、文件和 manifest，不自行部署或 saveenv。厂商下载 SDK 未修改。生成包、原件和证据在忽略目录 build/live-bringup-20261116/。

重启结果：MemTotal=58236 KiB；驱动加载后 MemAvailable=39536 KiB 快照；/proc/umap/media-mem 确认 MMZ 为 0x44000000–0x47ffffff、65536 KiB。原 overcommit=0 下最终 Go/C 探针退出 0，30 AU/3 关键帧，RSS 峰值 9992 KiB、系统可用最低 34884 KiB；随后真实 TLS/getConfig 和手机播放也通过。没有固化 overcommit=1。

回退方案（未执行）：先停止应用，在 U-Boot 将 bootargs 的 mem 恢复 32m 后 saveenv/reset。当前 S50 防护会拒绝在 32m 下装载 64/64 MPP；通过串口恢复备份的两个原始脚本，再正常重启，恢复原 32/96。不能只改其中一处；不要直接 dd 环境备份到 NAND 替代经过核对的 U-Boot 环境操作。

应用自启动、现有厂家静态网络地址及系统校时不在本次内存固定修改中。本轮运行时 IP/时间已恢复；当前开发进程保持在线，断电后自动上线仍需后续部署。

关键证据：persistent-layout-original-backup.json、persistent-memory-scripts-installed.json、persistent-bootargs-saved.json、persistent-normal-reset-boot.json、persistent-layout-readback-and-probe.json、persistent-media-3-final.json。原先临时启动方案保留为历史过程。
