# Hi3516CV610 V1.2 NAND SDK 与恢复资料索引

核对日期：2026-11-16。以 [板卡基线](board-baseline.md) 为实机依据，以用户厂家资料为 SDK/镜像来源。本轮只读检查原包并选择性解压、交叉链接；没有运行厂商脚本、探针或板卡命令。

## SDK 来源与解压范围

厂家资料根目录为 D:\BaiduNetdiskDownload\iTOP-Hi3516CV610开发板，WSL 对应 /mnt/d/BaiduNetdiskDownload/iTOP-Hi3516CV610开发板。

- 原包位于基础资料/03_iTOP-Hi3516CV610开发板Linux源码/V1.2版本开发板/Hi3516CV610_SDK_V1.0.2.0_20261030.tar.gz。
- 原包大小 1,239,002,037 字节；本地计算 SHA-256：3f8ae60bbccff31da8e37d117b5fca688a84c4f2d20b038f4c625d7338a6c709。该值用于识别本机原包，不是厂家签名验证。
- 已扫描原包 123,675 个目录/文件/链接条目，选择性解压 486 项，文件内容合计 22,353,379 字节。
- 解压根目录 R 为 sdk/hi3516cv610-v1.2-20261030/Hi3516CV610_SDK_V1.0.2.0；下表的 S 指 R/smp/a7_linux/source。
- 已解压 MPP 发布头文件/库/驱动、相关加载脚本、SC4336P 源码、VENC/UVC 公共样例、配置和 securec 声明；没有解压整个内核/U-Boot、重复工具链或整套 SDK。
- 厂家 readme 记载 Hi3516CV610R001C01SPC020；本轮进一步以 MPP 用户库/驱动中的版本字符串核对。PCB 丝印和完整发行说明 PDF 仍待核对。

## 配套证据与实际入口

| 项目 | 实际位置或结果 |
| --- | --- |
| MPP 公开头文件 | S/out/include/，使用 ot_* 类型和 ss_mpi_* API |
| SYS/VENC 头文件 | S/out/include/ss_mpi_sys.h、ss_mpi_venc.h、ot_common_venc.h |
| 用户库 | S/out/lib/libss_mpi.so、libss_mpi_sysmem.so、libsecurec.so；另有同版静态库 |
| Sensor | S/mpp/cbb/isp/user/sensor/hi3516cv610/smart_sc4336p/；S/out/lib/libsns_sc4336p.a / .so |
| VENC 样例 | S/mpp/sample/venc/、venc_rtsp/、common/sample_comm_venc.c |
| UVC 样例 | S/mpp/sample/uvc_app/；R/busybox/overlay/topeet_test/start_uvc.sh、configuvc.sh |
| 加载脚本 | S/out/ko/load3516cv610/；开机样例为 R/busybox/overlay/etc/init.d/S50_autorun |
| 头文件/构建配置 | S/out/include/autoconf.h、S/cfg.mak、S/mpp/sample/Makefile.param |
| Sensor 缺省 | 样例 SENSOR0/1_TYPE 为 SC4336P_MIPI_4M_30FPS_10BIT；属于源码配置，不能当作本次实测模式 |

libss_mpi.so 与 ot_sys.ko 的字符串均为 HI3516CV610_MPP_V1.0.2.0 B051 Release，构建时间 Apr 16 2025, 12:06:53，与板卡基线一致。ot_sys.ko / ot_venc.ko 的 vermagic 为 5.10.221 SMP mod_unload ARMv7 thumb2 p2v8；模块声明 license=Proprietary。

libss_mpi.so 的 ELF 为 ARM32 little-endian / EABI5，含 ARMv7、Thumb-2、VFPv4 / NEON 属性及 soft-float 调用 ABI 标记，与已安装厂家编译器默认 softfp 路线相符。版本、构建时间和架构对应仍不能代替实机用户库逐文件核对、驱动符号兼容和运行验证。没有替换实板驱动或用户库。

## 交叉链接结果

使用既有厂家 GCC 10.3.0，包含同版公开头文件，对 SYS 版本函数以及 VENC get_fd / query_status / get_stream / release_stream / request_idr 做了符号链接检查。

首次只链接 libss_mpi 失败，缺少 sysmem 和 securec 符号；按同版样例依赖补齐 libss_mpi_sysmem、libsecurec 后通过，并启用 --no-allow-shlib-undefined。ARM 探针依赖 libss_mpi.so、libss_mpi_sysmem.so、libsecurec.so、libc.so，保存在 build/verification-20261116/mpp-link-probe-armv7，未执行。

这不是媒体后端实现；应用的 hi3516 后端仍返回 -ENOSYS。探针是忽略目录中的构建检查输入，未把厂商代码或库复制进自有源码。

## H.264 接入切口

- 公开接口为 ss_mpi_venc_query_status、ss_mpi_venc_get_stream、ss_mpi_venc_release_stream、ss_mpi_venc_request_idr 和 ss_mpi_venc_get_fd。
- get_stream 第三个参数是 td_s32 milli_sec。样例某些位置传 TD_TRUE，实际数值为 1；不能把这个接口理解为旧 SDK 的阻塞布尔值。自有实时循环须使用有界等待并检查返回码。
- 样例将 venc_attr.is_by_frame 设为 TD_TRUE，查询 cur_packs 后分配 ot_venc_pack 数组，通过 stream.pack_cnt 取包；pack 包含 addr、len、offset、pts、is_frame_end、data_type 和 pack_info。
- 后续须检查 offset <= len、包数量、整数溢出和聚合长度，将本帧全部有效包聚合成完整 Annex B access unit，再经 CIPC 交给主控。单个 pack/NAL 不能直接代表一帧；关键帧须包含 SPS/PPS。
- 在 release_stream 前完成有界复制，释放后不借用 SDK 地址；取流成功后的错误路径同样须释放。PTS 单位、时钟及 timestamp_us 映射仍待对照 API 说明和实机核对。
- 厂家 RTSP 修改逐 pack 发送并跳过 SEI，不是本工程完整帧协议的现成实现。没有运行 RTSP/UVC 样例或占用采集通道。

S50_autorun 包含静态网络地址、模块加载、GPIO/寄存器操作与调试服务启动。本轮只读核对；其中声明的 192.168.1.222 不作为今日板卡连接地址。

## NAND 原始资料镜像

资料目录为基础资料/04_iTOP-Hi3516CV610开发板Linux镜像/V1.2版本开发板。

| 分区 | 起始偏移 | 容量 | 原文件 | 文件字节数 | SHA-256 |
| --- | --- | --- | --- | --- | --- |
| boot | 0x00000000 | 512 KiB | boot_image.bin | 231424 | 2f50d59f78089b1bdcd1df2eaf8db6028973b3791ae9186df85e1b1d41087828 |
| env | 0x00080000 | 512 KiB | nand_env.bin | 262144 | 89d3c543b3bfa6dab18f3cb75f22d9b80b17456328d82238df6fc414c2ba9066 |
| kernel | 0x00100000 | 4 MiB | uImage | 3467189 | 09d23bc32695d346789a081be87c3c4e3bc722d3ab40c494189bc74ede67e2a6 |
| rootfs | 0x00500000 | 32 MiB | rootfs_hi3516cv610_2k_128k_32M.ubifs | 13238272 | ea8e5a33426e2e5de13240e5cc686e9f02119a785344e35dc53c7279d2d3ae5a |

nand_burn_table.xml 的 SHA-256 为 fcfe01a411acb2b257242f5cca85a63a7282ce9d358325cafdcedad9e2838d89。四个文件均小于各自分区容量，偏移/容量与板卡基线吻合；这不是烧写或恢复验证。

实际格式核对：

- 名为 uImage 的文件以 0xd00dfeed 开头，实际是 FIT/FDT 容器，FDT version=17，声明总长度与文件大小一致；包含 fdt-1（15901 字节）和 linux_kernel（3449584 字节）。本轮解析未发现内嵌 hash 节点，不声称做过内嵌哈希或签名验证。最初按旧 uImage CRC 解析不适用，已纠正并保留该尝试记录。FIT 格式参考 [U-Boot 官方说明](https://docs.u-boot.org/en/latest/usage/fit/source_file_format.html)。
- .ubifs 文件实际以 UBI# 开头，是 UBI EC 头封装；厂家 mkubiimg.sh 也先 mkfs.ubifs，再调用 ubinize，最终把 UBI 容器命名为 .ubifs。不能把它直接当成未封装 UBIFS 数据。
- 这些是厂家分区镜像，不是当前板卡整片 NAND/OOB/坏块及设备个性化数据的备份。出厂四个分区覆盖前 37 MiB，实板其余空间的应用卷布局见[板卡基线](board-baseline.md)。

## 恢复资料与待补项

已定位以下原厂文档（开发资料/06_海思原厂文档/01.software 下），本轮只索引其路径，没有将手册流程视为已验证：

- board/Hi3516CV610╱Hi3516CV608 SDK 安装及升级使用说明.pdf。
- board/BSP/裸烧及非裸烧升级 使用手册.pdf。
- board/BSP/Hi35xxVxxx U-boot 移植应用开发指南.pdf。
- pc/HiPro-usb/量产烧写使用指南.pdf。

已定位 SDK 的 sdk.unpack、加载脚本和 busybox/mkubiimg.sh，但没有执行。实际恢复工具可执行文件、连接/进入恢复模式的方法、当前板卡备份和恢复演练仍待核对；尚不能称为“恢复链路已通”。本轮没有接受额外 EULA、修改 NAND 分区、内存布局或固件。

原始证据在 build/verification-20261116/：sdk-v1.2-outer-inventory.json、sdk-v1.2-extracted.json、sdk-v1.2-notices.json、mpp-lib-elf.log、驱动 modinfo 日志、mpp-link-probe*.log、nand-recovery-manifest.json。SDK 原包与解压内容保持忽略，不纳入源码交付。

## 后续补充：快速测试手册

用户提供的快速测试手册实际位于 `D:\Download\02_【北京迅为】itop-Hi3516CV610开发板快速测试手册v1.1.pdf`，22 页、3577240 字节，SHA-256 `3cc139b5ca33e853cd82a256807990d7ebf71373eef4bf3dc77ea9c2203566b9`。已阅读文本并渲染核对网口页；手册的有线网络/系统时钟步骤用于本轮联调，TF 章节要求 FAT32，与实卡 exFAT 不同。没有照执行手册中的 GPIO、寄存器写入、USB 模式切换、格式化或其他外围测试，也未运行 UVC 样例争用 MPP。该手册不替代 NAND 恢复工具与实际恢复路径的后续核对，实测见 [网口记录](board-network-verification-20261116.md)。
