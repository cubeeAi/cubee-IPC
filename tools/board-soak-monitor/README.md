# 板端只读挂测

BusyBox ash 脚本每 60 秒读取指定 Go 进程 RSS/HWM、CPU 累计 tick、系统可用内存、MMZ 使用量与 OOM 计数。验证可执行文件和进程启动时间，避免 PID 复用后采集其他进程；不停止、重启或恢复应用。没有网络访问，不读取环境变量、平台载荷或媒体。

用法：sh run.sh PID_FILE EXPECTED_EXECUTABLE NEW_OUTPUT_DIRECTORY。输出目录必须为新建的 /run 子目录；samples.csv 0600，最多 1440 个样本，写在 tmpfs，不刷 NAND。CSV 不属于产品 TSL。CPU 记录为累计内核 tick，未经目标时钟频率和采样差值换算不能直接当作百分比。没有强制物理内存隔离或自动恢复功能。

应用身份失配或退出时记录 alive=0 并结束监测；应用继续运行时脚本没有倒计时。此开发挂测与正式应用自启动/长期日志方案分别处理。
