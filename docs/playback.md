# 设备端录像回放

回放支持 TF 卡上的全时录像和事件录像。建会、起播及预热遵循 [AiBot #71](https://github.com/cubeeAi/AiBot/issues/71#issuecomment-7190154267)，回放命令见[增量 TSL](../configs/products/RNHLKVOHWCHQ.playback.partial.tsl.json)。

## 当前范围

设备代码支持本地 sd0、通道 0、已完成的 continuous 和 events 录像、1 倍速视频及经会话授权的历史音频。播放、暂停、暂停后拖动、恢复、停止、状态查询和心跳均已接入。事件录像按同一 recordingId 定位实际覆盖的物理段。倍速、云录像不宣称支持；不支持的请求明确失败。

回放与直播共用一路观看容量，录像写入保持独立。回放只读取历史文件，依据平台会话的作用域和有效期提供音视频。摄像头关闭时停止采集、直播和新录像，已授权的回放可以继续，也可以建立新回放。

## 回放画质

回放直接发布 TF 卡中保存的 H.264 或 H.265 视频。文件初始化段决定轨道编码和分辨率，样本时长与采集时间轴决定播放节拍。客户端根据索引的 `videoCodec` 检查终端解码能力。历史索引缺省按 H.264。画质选档适用于直播，回放沿用现有音频、拖动和窗口协议。

## 回放期间的实时检测

回放直接转发已编码的视频，不占用实时副路编码器，也不会主动暂停 AI 检测。即使录像文件是 1080p，播放它也不会触发 1080p **直播**的暂停策略。检测对象始终是摄像头当前采集的画面，回放不会对历史画面重新推理或生成重复事件。

实时检测仍要求摄像头许可、录像和检测策略有效，且介质及内存满足运行条件。摄像头关闭时，观看历史录像不会重新开启采集。直播切档行为见[画质控制](interfaces.md#直播画质控制)。

## 接入链路

1. Core 下发 `startPlayback`，`payload` 含 `sessionId`、`source=local`、`storageId=sd0`、`channel=0`，可附 `initialPlayback: {recordingId, positionAt}`。设备发布凭据位于 MQTT 信封顶层 `mediaConnection`。
2. 设备校验用途、房间、设备与观看者身份、存储作用域及两个有效期，回 `ACCEPTED` 后直接入房。控制处理器和设备房间就绪后回 `DONE`。同一启动 `reqId` 重投只重放业务回执。
3. 指定起播目标时，设备在入房期间读取录像并定位首个可解码帧。观察到本次观看者后，设备发布代次 1 的视频轨道，并通过 `playback.state` 报告实际起播位置和 Track SID 或读取失败。同一份起播目标随建会提交一次即可。
4. 省略 `initialPlayback` 时，设备观察到本次观看者后主动发送可靠的 `playback.state`，其中包含 `generation=0`、完整 `state` 和 `capabilities`。客户端可直接在本次房间发 `playback.open`，使用 `playback.state.get` 恢复状态。
5. 平台 `stopPlayback`、观看者离房、MQTT/RTC 断线、会话到期或设备退出均取消读取并退房。停止命令在资源释放后回 `DONE`。

data topic 为 cubee.ipc.playback.v1，完整 UTF-8 JSON 上限 4096 字节。视频使用录像原编码，历史音频使用独立的标准 Opus WebRTC 轨道；控制不传文件字节，语音 topic 的 1024 字节限制不变。

## C 端播放录像声音

1. 调用 `POST /api/devices/{deviceId}/playback/sessions`，请求体传 `{"source":"local","storageId":"sd0","channel":0,"audioAllowed":true}`。使用建会响应中的 `connection` 立即加入独立回放房间，同步监听建会命令的失败或超时。
2. 从设备主动状态或 `playback.state.get` 的回执取得能力。收到 `capabilities.audio=true` 和 `capabilities.audioAllowed=true` 后，在原有 `playback.open` 信封的 payload 增加 `"audioEnabled":true`。传实际 `recordingId`、UTC 毫秒 `positionAt` 和最新 `expectedGeneration`。省略音频选项时按静音打开。
3. 收到设备发来的 `type="ack"`、`payload.code="COMPLETED"`（`ackOf` 对应本次请求），或同步到最新 `playing` 状态后，用该代 `state.audioTrackSid` 匹配该设备发布的远端 `playback.audio`。订阅并开启本地输出，视频对应 `videoTrackSid`。轨道发布回调可能早于 ACK，保留当前 publication 并在状态改变时重新匹配。Web 在用户点击“播放声音”时调用 LiveKit 的 `room.startAudio()`，把已订阅音轨 attach 到未静音的音频元素。移动端使用 SDK 的远端音轨播放和系统媒体输出，无须申请麦克风权限。
4. 暂停、停止或切换代次时解除旧轨绑定；恢复或拖动后按新 SID 重新订阅。若只是暂时静音，可直接静音本地输出。原本以无声选项打开的录像要开启声音，需用当前代次和位置重新发送有声 `playback.open`。
5. `AUDIO_NOT_ALLOWED` 表示本次会话缺少历史听音授权，`NO_AUDIO_TRACK` 表示文件没有音轨，`UNSUPPORTED_AUDIO` 表示设备缺少回放解码能力。若用户选择继续看画面，用新的请求和最新代次以 `audioEnabled=false` 打开。

观看期间每 10 秒发一次新的 `playback.ping`（payload 为 `{}`）；30 秒没有新的有效请求，设备会结束会话。退出时调用 `POST /api/devices/{deviceId}/playback/sessions/{sessionId}/stop`。旧固件回报 `capabilities.audio=false` 时，继续以静音选项播放。

设备从录像按实际 AAC 时间戳取样，软件解码 16 kHz 单声道，再以 20 ms Opus 包和 48 kHz RTP 时钟发送。两条轨道共享回放时间轴。暂停、拖动和关闭都会释放旧代的解码状态。历史声音无需启动现场麦克风。

## 首帧与播放诊断

串口按顺序核对 `playback joined`、`playback viewer active`、`playback rx`、`playback publish tracks` 和 `phase=playing`。观看端同时核对实际分辨率、解码帧增长与音频收包。只有 `phase=idle` 时应先确认选片请求是否到达设备。

## 读取、定位与覆盖

使用 recordingIndexed 的 recordingId，不能用物理文件名代替。设备核对完成索引 schema 2 或 3 的独立业务身份，按实际分片范围定位。旧 schema 1 没有业务 ID，不伪造历史远程播放身份。

定位回到同一可播区间内不晚于目标的 IDR，分别返回 requestedAt 与实际 positionAt。窗口尾部按 endAt 限制展示时长，不把缺口中的请求悄悄挪到邻近片段。回放工作者与录像索引按相同规则判定连续性。相邻 GOP 不足一毫秒的取整尾差允许连续播放。达到一毫秒时，gapPolicy=skip 跳过并上报缺口，stop 在缺口前结束。

设备按逻辑录像 ID 和请求时间查找已完成的物理段。播放时重新核对介质和录像索引，文件被删除或覆盖后不能继续依靠旧定位读取。

全时和事件录像从配置的同一目录读取。设备示例使用 TF 卡上的 `cubee/recordings`。每段录像的正式 `.idx` 与对应的 MP4 一起保存，供设备按时间定位可播放的分片。新物理段记录落盘编码，`recordingIndexed.media[].videoCodec` 按来源上报。编码切换时为新录像使用新的 `recordingId`，历史冻结包沿用原字节和 `messageId`。

麦克风已允许时，初始化仍声明 AAC 轨。缺少可用 AAC 的视频 GOP 继续提交，索引通过 `videoOnly` 标记本分片没有新增音频样本。AAC 恢复后按实测时间戳续写，回放在音频跳变处重建解码器。读取含该标记的新录像须使用支持它的设备版本。

单个视频 AU 受 512 KiB 限制。暂停和停止时关闭读取器。恢复播放需要重新定位，不能长期锁住历史文件妨碍录像覆盖。

## 取消与资源边界

[播放工作者](../controller/playback/player.c)维护会话和播放时钟，[准备线程](../controller/playback/prepare.c)负责打开录像及读取首帧。退出时先回收读取器、音频和房间，再等待未完成的准备任务退出。

每个开始发送的新代次创建新视频 SID，暂停取消发布，恢复与拖动重新发布。客户端只能呈现最新代次状态绑定的 SID，不能以 ACK 到达顺序推断旧 RTP 已排空。

首次等待观看者最多 30 秒，选片准备预算为 5 秒。每个会话保留 62 个请求结果槽，完成满 60 秒后可复用。同一 `reqId` 的相同请求重发原回执，载荷冲突返回 `BAD_PAYLOAD`，旧序号返回 `STALE_SEQ`。

## 验证

运行 `make test-controller`，或在已有主机构建的基础上运行 `ctest --test-dir build/controller-host -R controller-playback --output-on-failure`。ARMv7 和本地 LiveKit 测试见[开发说明](development.md)。

MAIN 0.3.55 实板连续四次从主页进入回放，均收到 2560×1440 视频。回放窗口内的串口统计显示每 30 秒完成 90 次实时检测。详见[实板记录](c-controller.md#main-0355-实板验收)。
