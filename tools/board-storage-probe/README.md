# TF 录像存储只读预检

此工具只读取目标块设备的一扇区类型提示、/proc/self/mountinfo 和目录容量，不挂载、不修复、不格式化、不创建目录、不连接服务。实现位于 [controller/storage](../../controller/storage/cli.c)；主机与 ARM 产物分开构建。

在 WSL 中先 source scripts/dev-env.sh，再运行 make build-storage-probe 或 make build-storage-probe-arm。放入板端 /run 的诊断产物须先核验摘要；该工具不替换生产主控或启动媒体。

```sh
cubee-storage-probe --device /dev/mmcblk0p1 \
    --mount /mnt/mmcblk0p1 --root /mnt/mmcblk0p1/cubee/recordings
```

返回码 0：本次只读快照通过；1：设备、挂载、目录不可用或读取失败；2：参数错误。未挂载、挂错设备、只读挂载、bind 子树、录像路径上的嵌套挂载和软链接均拒绝。缺失目录保持缺失，避免把 NAND 根分区路径误认为录像介质。

ready=true 只表示读取时的路径、身份和容量检查通过，不证明写入成功或介质健康。后续录像写入者仍需固定目录描述符，设置空间和队列上限，并处理拔卡、卡满、写入错误与异常断电。实际录像能力需要另外验收。

历史记录中 2026-11-17 的 TF 卡为 exFAT，尚未挂载，当前内核未注册 exFAT；卡内数据保留和文件系统方案确认后再安排写入验证。
