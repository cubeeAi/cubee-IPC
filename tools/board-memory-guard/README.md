# 板卡应用内存监测工具

开发验证工具，通过 /proc 以 10 ms 间隔采样被测子进程的 VmRSS 和系统 MemAvailable；没有 cgroup 时也能使用。它不是内核强制的 RSS 限额，采样之间仍可能出现峰值；GOMEMLIMIT 同样是软限制，不能据此承诺系统绝不会 OOM。只用于已获授权的独立应用测试，不启动媒体、调整内存划分或停止其他服务。

## 构建与运行

在 WSL Bash 中：

```sh
source scripts/dev-env.sh
make build-memory-guard build-memory-guard-arm
```

主机输出 build/host/cubee-memory-guard，ARM 输出 build/armv7/cubee-memory-guard。命令格式：

```text
cubee-memory-guard SECONDS MAX_RSS_KIB MIN_AVAILABLE_KIB CHILD_LOG -- PROGRAM [ARGS]
```

调用方应先核对目标产物摘要、系统余量和输出路径。CHILD_LOG 必须不存在；工具以 0600 独占创建，子进程标准输出和错误只写该文件，父进程向标准输出打印采样和结果。密码通过受限环境变量提供，不能放入参数、日志或交互 shell 历史。

RSS 超预算、系统余量低于保留值、超时、监测错误或收到中止信号时，只结束本次子进程组。短命进程的采样可能漏过峰值，因此退出后还检查 wait4 的 ru_maxrss。RSS 仅含被测进程（包括它的线程），不聚合另行 fork 的子进程；当前被测 Go 诊断不另行派生进程。守护自身的开销包含在系统余量变化中，不能把它当作 Go RSS。

## 子进程限制与返回值

- 禁止 core dump；默认单文件（包括子进程日志和其创建的任意文件）最多 128 KiB，最多 32 个文件描述符，CPU 时间最多指定墙钟预算加 2 秒。
- 验证 256 KiB 控制日志时可单独构建 make build-memory-guard-arm MEMORY_GUARD_MAX_FILE_BYTES=524288；该选项仅设置本次子进程的 512 KiB 文件上限，不改变板端全局策略。允许的编译范围为 1 KiB～1 MiB，默认仍为 128 KiB；保留原监控器并单独部署此测试变体。
- 虚拟地址空间上限 1 GiB、数据段及相关可写映射上限 64 MiB。这是地址空间/数据限额，不能当作物理内存上限；Go ARM 会预留大块未提交地址，FIPS 的惰性 BSS 也不等于同等 RSS。
- 子进程的 oom_score_adj 设置为 1000，使它在发生 OOM 时优先成为候选。此设置不能防止 OOM；设置失败则拒绝执行目标程序。没有改变其他进程的 OOM 分值。
- 正常结束时保留子进程退出码；125 表示启动余量不足或内存预算超限，124 表示超时，126 表示监测/启动失败，2 表示无效调用，外部中止使用 128 加信号编号。单看退出码可能与子进程自有返回值重合，应结合 result.reason 和 child_status。

程序每秒最多报告一条采样，结束时记录采样 RSS 最大值、内核峰值 RSS、系统余量最小值、墙钟与子进程 CPU 时间。状态为 child_exit 且退出 0 只说明本次工作负载在预算内结束；不能替代长期运行、重连、媒体峰值或完整产品验收。

本轮主机负例验证及实板结果见仓库 docs 中当天的内存/MQTT 验证记录。源码使用标准 POSIX 接口，不链接 MPP，不需要任何 GPIO、分区或固件修改。

## 仅在授权后做临时内核策略对照

run-with-temporary-overcommit.sh 只有在用户明确授权后才能用于板卡。调用必须显式提供 --authorized-test；该标记仅防止误调用，不代表脚本能代替用户授权。它要求原值为 0，获取 /run/cubee-memory-test.lock 互斥锁，临时写 vm.overcommit_memory=1，运行同一个受监测子进程，退出或收到信号时恢复并回读 0。不会修改 /etc/sysctl、bootargs 或 Linux/MMZ 划分。退出恢复失败会报错并返回 126。

这个策略影响整机内存提交，不能作为普通应用默认启动方式；无论测试成功与否都要单独复核恢复结果。RSS 与余量采样仍然不是内核强制的物理内存隔离。没有授权时仅做源码/语法核对，不能执行该脚本。
