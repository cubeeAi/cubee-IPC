# 命令日志容量修复：2026-11-16

## 问题与修复

旧实现将已完成且 MQTT 已确认的命令永久计入 128 条上限，第 129 个新 reqId 从 record 返回 errControlState，传到控制主循环后退出。修复保持容量上限，按平台命令时间回收安全记录，并在没有回收空间时返回 BUSY；主控保持服务，不接纳未持久化的新动作。

- 保护 Pending、未确认 ACK 和尚未结束观看的成功 startLive。DONE 只表示媒体准备完成，不代表观看结束，不能据此回收。
- 已接单动作预留最终 ACK 的队列位置和字节；重复请求先发送积压的原回执，再重放缓存结果。
- schemaVersion=2 记录 issuedAt 和 retiredThrough。淘汰后，未知且早于/等于边界的命令只拒绝，不能再次执行；已缓存结果仍原字节重放。旧 v1 没有命令时间，保留其被淘汰的原 ID（最多 128 个），不从设备 ACK 时间推断平台命令时间。
- 新状态先检查字节预算、原子写入并同步成功，才替换内存状态并允许执行。真实文件系统写入失败仍为致命故障。
- 时间边界来自 cmd.ts，与设备墙钟校时无关；不改变 MQTT 结构和现有 BUSY/BAD_PAYLOAD 回执编码。上游未明确去重 TTL，本次不自定 TTL。缓存以外无法恢复原结果，保守拒绝；落在边界以前的未知延迟命令也被拒绝。128 个同秒记录全部受边界限制时，新身份可能 BUSY，后续时间的新请求仍可接纳。
- v2 不供旧程序直接读取；旧版本回退必须单独处理状态兼容，不删除状态绕过去重。ACK 原有 24 小时预算及过期故障处理没有改变。

源码：internal/device/live_state.go、live_service.go；回归：live_capacity_test.go 和原 live_state_test.go。接口细节见 [接口约定](interfaces.md)。本轮提交时仍为未发布候选；随后获准部署，按兼容修复升为 MAIN 0.1.1，只重启主控并完成实板/手机验证，见 [部署记录](command-journal-deployment-20261116.md)。未实现 OTA。

## 实际主机验证

WSL Ubuntu，固定 scripts/dev-env.sh（Go 1.27.4），2026-11-16 执行：

~~~sh
go test -race -count=1 -json ./cmd/... ./internal/...
go vet ./cmd/... ./internal/...
CGO_ENABLED=0 GOOS=linux GOARCH=arm GOARM=7 go build -trimpath -ldflags='-s -w' -o build/command-journal-20261116/cubee-ipc ./cmd/cubee-ipc
~~~

竞态回归退出码 0，共 50 个测试结果（含子用例）、5 个有测试的包通过；go vet 退出码 0。新增 8 个顶层回归覆盖：

| 场景 | 实际结果 |
| --- | --- |
| 累计 513 个新命令、进程重启模拟、继续新命令 | 结果记录保持 128 条以内，已有请求字节重放，已回收属性命令只拒绝、不重执行 |
| Pending、未确认 ACK、成功但观看未结束 | 三类记录受保护；恢复日志后关闭旧会话、补发最终失败，既有 DONE 不改写 |
| 128 条全部受保护 | 新命令 BUSY、日志不变、已有命令仍可重放；释放记录后继续新命令 |
| 离线最终结果额度 | 32 个接单占用 32 个 ACCEPTED 和 32 个最终结果额度；第 33 个新动作拒绝；全部 64 个结果经重载后按相位顺序发送 |
| 旧 v1 日志迁移 | 128 个旧 ID 在累计新命令后仍有退休记录；重载后重投不再次执行 |
| 同秒饱和、乱序旧命令和载荷冲突 | 安全拒绝、不退出；缓存内旧命令仍可重放；冲突 BAD_PAYLOAD |
| 文件字节额度 | 达到预留字节边界前拒绝，原状态未改变、已保存文件可重载；之后较小新命令继续成功 |
| 真实文件系统故障 | 不启动执行器、不发成功 ACK，仍返回持久化错误 |

ARMv7 构建退出码 0，ELF 32-bit ARM/EABI5、静态链接，21037216 字节，SHA-256=3d1c912c9708ad66504de81ac80b729f828e46caf57b459c6b95c8cb2726ab77。此摘要仅为候选可执行文件，不是升级包或系统镜像。

原始证据在忽略目录 build/command-journal-20261116/：host-race.log/json、host-vet.log/json、arm-build.log/json；不提交二进制或开发缓存。

## 最初提交时的板端状态（部署前）

该轮提交前只通过 COM8 做只读检查，没有部署修复、替换文件、重启应用或重启板卡。不能将主机验证计为新修复的实板回归。

- 2026-11-16 22:40（Asia/Shanghai）左右，主控 PID 4852、挂测 PID 4862 仍在运行；内核 bootId 仍为 fc449999-6473-4687-921d-abed19d97861。
- overcommit_memory=0、oom_kill=0。主控 RSS 19588 KiB、HWM 22232 KiB；最新 CSV 样本 Linux 可用 33960 KiB，空闲 MMZ 使用 392 KiB。
- 挂测 CSV 继续写入 /run/cubee-soak-main-0.1.0-20261116/samples.csv，日志保留 /run/cubee-main/main.log；日志包含 14:31:14 UTC 的观看释放记录。
- 该轮检查时板端仍是此前已部署的 MAIN 0.1.0，仍包含旧 128 条限制。此次提交只交付源码修复和主机/交叉验证；应用切换、实板累计命令与网络故障回归未执行。下一次切换需保留日志并安排应用窗口，无需为这项应用修复重启板卡。

串口只读原始记录：build/command-journal-20261116/board-soak-readonly.json。上述资源只是该时刻快照，不是新修复实测，也不是 24 小时连续视频结论。

后续部署已按用户授权完成：当前主控 MAIN 0.1.1 / PID 6813、监控 PID 6814，板卡未重启，原状态保留并迁移到 v2；本节为历史快照，不代表当前部署状态。完整结果见 [部署记录](command-journal-deployment-20261116.md)。
