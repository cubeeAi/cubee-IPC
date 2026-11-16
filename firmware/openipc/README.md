# OpenIPC 集成入口

OpenIPC 系统底座计划以 hi3516cv6xx_lite 为集成入口。这里尚未拉取上游源码、固定提交、创建 Buildroot 包或打包固件；本地 make build-* 仅针对应用骨架。

本板当前运行厂家 Linux 5.10.221 与 MPP V1.0.2.0 B051，实测 Flash 为 128 MiB SPI NAND，根文件系统使用 UBI / UBIFS，详见 [板卡基线](../../docs/board-baseline.md)。上述 OpenIPC 目标在本板上的 NAND、分区、ECC、启动和恢复配置尚未验证，需要单独核对后再构建适配镜像。

后续集成步骤：

1. 确认完整板型、SDK、现有 Flash 分区和串口恢复条件。
2. 固定 OpenIPC/firmware、OpenIPC/linux、OpenIPC/openhisilicon 的实际兼容提交，记录工具链和第三方声明。
3. 创建本板专属配置和应用包，保持上游通用配置不变；明确是否包含 Majestic，避免两个进程占用同一媒体通道。
4. 为 C 服务补齐 SDK 静态/动态库。上游 CV6xx 默认镜像不保证保留自有程序需要的 MPP 用户库，不能把任意厂商 .ko 或 .so 直接复制进去。
5. 根据实际镜像布局核算空间、TF 挂载和应用启动/恢复方式，再考虑启动脚本。

上游查询与构建命令在固定源码目录中使用：

```sh
make list
make BOARD=hi3516cv6xx_lite TARGET=/absolute/path/to/output-cv610
make BOARD=hi3516cv6xx_lite TARGET=/absolute/path/to/output-cv610 size-report
```

这些命令没有在本工程执行。上游构建可能下载依赖；镜像构建与刷写是两个独立动作。

来源：[firmware](https://github.com/OpenIPC/firmware)、[openhisilicon](https://github.com/OpenIPC/openhisilicon)。
