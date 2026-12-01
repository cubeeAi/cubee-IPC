# IPC 录像导出 WebRTC 协议

**评审稿** · 2026-11-30 · 适用于 Core、Web C 和 IPC 固件

录像导出按一次建会、一次 MQTT 启动和房间内端侧协商执行。Web C 提交选片与已保存记录，设备复核 TF 卡上的录像并按序发送文件。进度按 Web C 确认的写入事实计算，所有文件确认保存后设备上报 `100%`。控制采用《WebRTC 实时控制协议》第 2.2、3、4 节的身份、信封及回执规则，独立房间和 Topic 的写法参照 IPC 录像回放。 [AiBot #73](https://github.com/cubeeAi/AiBot/issues/73) · [WebRTC 实时控制协议](https://github.com/cubeeAi/AiBot/blob/b947bd4b6b13d87dc7ba55e5aefada4ef87b1800/doc/接入/设备/WebRTC实时控制协议.md) · [IPC 录像回放接入](https://github.com/cubeeAi/AiBot/blob/b947bd4b6b13d87dc7ba55e5aefada4ef87b1800/doc/接入/设备/IPC录像回放接入.md)

## 先看一轮导出

用户要继续保存两段录像。`rec-a` 已在上个会话写盘，这次带上它的保存记录。设备只发送尚未保存的 `rec-b`。

```text
Core  → IPC     MQTT startRecordingExport
IPC   → Core    ACCEPTED，设备入房后回 DONE

Web C → IPC     prepare       提交 rec-a、rec-b，标记 rec-a 已保存
IPC   → Web C   ack           接收本页，nextItem = 3
Web C → IPC     start         提交整份清单，给出接收窗口
IPC   → Web C   ack           清单确认，savedCount = 1

IPC   → Web C   Byte Stream   发送 rec-b.mp4
Web C → IPC     credit        已写入 65536 字节
IPC   → Web C   progress      99%
Web C → IPC     saved         rec-b.mp4 已关闭，保存记录已写入
IPC   → Web C   ack           确认 rec-b 保存
IPC   → Web C   progress      100%
```

完整报文见[选片握手](#33-选片握手示例)、[MP4 与保存确认](#41-mp4-与保存确认示例)和[失败与取消](#52-失败与取消示例)。

## 1. 通路和建会

| 通路 | 职责 |
| --- | --- |
| Web C → Core | 用户选择目录保存或普通下载后申请导出会话。目录保存先授权本地目录。Core 核对回放、下载权限和当前连接的能力、卡槽，按现有目录规则冻结选片并建专用房 |
| Core → IPC | `startRecordingExport` 经 `cubee/{deviceId}/cmd` 以 QoS 1 下发。每个会话一条逻辑命令，MQTT 重投沿用原 `reqId`、时间和载荷 |
| Web C ↔ IPC | `cubee.ipc.recording.export.v1` 可靠控制包和标准 ACK，按会话身份双向定向发送 |
| IPC → Web C | `recording.export.file` 上的标准 LiveKit Byte Stream，每段独立 MP4，定向给本会话的 Web C |

Core 在同一次建会响应返回 `sessionId`、`activeUntil`、浏览器 `connection`、启动命令的 `reqId`、`storageId`、`volumeId`、`manifestHash` 和有序的精简清单。Web C 对同一次 HTTP 建会重试复用幂等键，Core 复用原会话和原启动命令。建会与启动投递受理后，两端可并行入房。

MQTT 命令沿用 `schemaVersion=1` 和顶层 `mediaConnection`。设备接单后以原 `reqId` 回 `ACCEPTED`，入房和导出控制接收器就绪后回 `DONE`。启动拒绝或入房失败走原命令失败回执。建会响应已返回时，Web C 按原 `reqId` 消费现有终端命令状态通知。对接时 Core 将该启动命令绑定到发起账号，沿用 `/topic/device/{deviceId}/command-status`。通知漏收由启动等待超时收口。MQTT `DONE` 的完成边界止于设备控制就绪。 [MQTT 命令与业务回执](https://github.com/cubeeAi/AiBot/blob/b947bd4b6b13d87dc7ba55e5aefada4ef87b1800/doc/接入/设备/MQTT通讯文档.md#5-命令与业务回执) · [WebSocket 实时推送](https://github.com/cubeeAi/AiBot/blob/b947bd4b6b13d87dc7ba55e5aefada4ef87b1800/doc/接入/设备/WebSocket实时推送.md)

示例为设备侧启动命令。Web C 的入房凭据使用相同的连接结构，`identity` 为下发的 `viewerIdentity`。

```json
{
  "schemaVersion": 1,
  "type": "startRecordingExport",
  "reqId": "mqtt-export-001",
  "ts": 1796004300,
  "payload": {
    "sessionId": "ex_demo_001",
    "storageId": "sd0",
    "volumeId": "1122ABCD",
    "itemCount": 2,
    "manifestHash": "eb590db095528e344af585a30d772b3abdb6a437db26878e1406e89d3f8ad17c"
  },
  "mediaConnection": {
    "sessionId": "ex_demo_001",
    "purpose": "recordingExport",
    "room": "ipc/export/ex_demo_001",
    "livekitUrl": "wss://livekit.example.invalid",
    "token": "<设备入房凭据>",
    "identity": "device:ipc-example",
    "viewerIdentity": "viewer:123456789012345678:ex_demo_001",
    "expiresAt": "2026-11-30T02:08:00.000Z",
    "activeUntil": "2026-11-30T02:35:00.000Z"
  }
}
```

Core 下发房间、设备身份 `device:{deviceId}` 和观看者身份 `viewer:{userId}:{sessionId}`。`userId` 按字符串处理。两端使用凭据中的房间和身份，校验 LiveKit 实际对端身份精确匹配 `viewerIdentity` 或 `device:{deviceId}`。房间权限允许双方发布数据，禁止音视频轨道发布和订阅。`expiresAt` 是入房凭据到期时间，`activeUntil` 是会话最晚结束时间，均使用 UTC ISO 8601 毫秒字符串。Core 在到期或撤权时关闭房间，两端也按 `activeUntil` 收口。

## 2. 控制信封和回执

SDK 发布 Topic 与正文 `topic` 固定为 `cubee.ipc.recording.export.v1`，正文为 UTF-8 JSON，**完整控制包和 ACK 各最多 1024 字节**。LiveKit 的发布目标只填当前对端身份。

| 字段 | 合同 |
| --- | --- |
| `schemaVersion / topic / type` | 必填，`schemaVersion` 为整数 `1`，`type` 在第 3 节定义 |
| `reqId` | 每包必填，1～39 个 UTF-8 字节。每个请求、事实和 ACK 各自编号，与 MQTT 命令 ID 独立 |
| `ackOf` | 仅 ACK 必填，精确指向被确认请求的 `reqId` |
| `sessionId / deviceId` | 必填，匹配本次导出会话及 Core 授权设备 |
| `source / target` | 必填，Web C → IPC 为 `viewer / device`，IPC → Web C 为 `device / viewer`，与实际身份同时匹配 |
| `seq` | 必填，正安全整数，同一发送方在本会话内对新请求、ACK 和事实统一递增 |
| `ts / expiresAt` | `ts` 必填，Unix 秒数，可含小数。`expiresAt` 只在请求上必填，使用相同单位，限制接单而非执行完成时间 |
| `payload` | 必填 JSON 对象。ACK 包含布尔 `ok` 和字符串 `code`，可选 `message`。业务字段按消息类型校验 |

接收方先核对字节数和 JSON 结构，再核对 SDK Topic、正文版本、真实发送者、会话、设备及目标。无法可信关联的包丢弃。可安全关联的非法请求返回失败 ACK，未知类型返回 `UNSUPPORTED_TYPE`，未知可选字段忽略。新请求的有效期使用已同步墙钟，接单后的等待使用单调时钟。消息必须在本次会话有效期内处理。

按 `sessionId + 实际发送者 identity + reqId` 查幂等缓存后，才检查新请求的序号、过期时间及参数。相同请求原包重发时回缓存结果，`reqId`、`seq`、时间、有效期和正文保持原样。同一 ID 改包返回 `BAD_PAYLOAD`，未命中缓存且序号过旧返回 `STALE_SEQ`。设备缓存最新阶段及最终 ACK，最终结果在活跃会话中至少保留 60 秒，缓存上限 512 个请求和 1 MiB，满额返回 `BUSY`。缓存淘汰后旧序号仍无执行资格。需要终止当前会话的 `cancel` 保留独立接纳位置。

异步请求可先回 `ACCEPTED`，完成后以新的 ACK `reqId` 和同一个 `ackOf` 回 `COMPLETED`。可同步完成时直接回 `COMPLETED`，失败使用 `ok=false` 与明确错误码。Web C 按 `ackOf` 结算等待中的请求，旧序号的缓存 ACK 仍可结算对应请求。事实消息按发送者序号应用，无独立 ACK，旧事实不能回退当前状态。

## 3. 消息类型

| `type` | 方向 | `payload` 与完成语义 |
| --- | --- | --- |
| `recording.export.prepare` | viewer → device | `firstItem` 和 `items`。设备缓存本页后回 `COMPLETED`，ACK 附下一页起始序号 `nextItem` |
| `recording.export.start` | viewer → device | `windowBytes`。全清单验证并冻结发送顺序后回 `COMPLETED`，ACK 附 `manifestHash`、`itemCount`、`savedCount`、`windowBytes`。设备随后主动发送 |
| `recording.export.credit` | viewer → device | 写入事实，必填 `item`、`streamId`、`written`，以当前文件累计完成 `write()` 的字节数补领额度 |
| `recording.export.saved` | viewer → device | 必填 `item`、`streamId`、`bytes`。设备确认本段保存回报后回 `COMPLETED`，ACK 原样关联 `item`、`streamId`，随后发送下一段或报告完成 |
| `recording.export.cancel` | viewer → device | `reason` 为 `user_cancel`、`save_failed` 或 `timeout`。设备停止发送并释放该会话的文件资源后回 `COMPLETED` |
| `recording.export.progress` | device → viewer | 进度事实，`progressPercent` 为整数 1～100，`100` 表示全部已保存 |
| `recording.export.failed` | device → viewer | 后台失败事实，必填 `code`。能定位到条目时附 `item`，已生成流 ID 时再附 `streamId`。Web C 收到即结束进度并显示错误 |

`item`、`firstItem` 和 `nextItem` 使用从 1 开始的 JSON 整数序号。`nextItem` 可等于 `itemCount+1`。每个会话只接受一份清单及一次启动，原包重投复用 ACK。

### 3.1 选片分包和提交

1. Web C 入房前注册控制与 Byte Stream 接收器，发现自己的授权设备参与者后发送 `prepare`。每页为连续的一个或多个条目，按完整报文的 1024 字节预算分包。每页使用独立 `reqId` 和 `seq`。收到带匹配 `ackOf` 和 `nextItem` 的 `COMPLETED` 后发送下一页。
2. `items` 每项包含 `recordingId`、`startAt`、`endAt`、`availabilityRevision`。Web C 按 Core 的有序清单原样提交。本地复核为已保存的项才附 `savedBytes`。设备校验起始序号、字段、数量、保存字节预算及录像 ID 唯一性，最多缓存 200 项。分包重复或冲突适用第 2 节幂等规则。完成的页仍须通过最终授权比对。
3. Web C 收齐页回执后发送 `start`。设备核对会话、条目数、摘要、保存记录和窗口，全部一致才冻结。`start` 的 `COMPLETED` 确认整份清单，`savedCount` 等于有效 `savedBytes` 项数。设备先通过同一可靠通道提交该 ACK，再提交首个流头。Web C 同步登记匹配的 ACK 后接受文件流。

| 字段 | 范围 |
| --- | --- |
| `recordingId / storageId` | 1～64 / 1～32 字节，ASCII `[A-Za-z0-9_-]`。录像 ID 仍执行型号的本地业务校验 |
| `volumeId` | 固定 8 位大写十六进制 FAT 卷序列，与会话卡槽绑定 |
| `startAt / endAt` | 固定三位毫秒的 UTC ISO 8601 字符串，`[startAt,endAt)`，严格递增 |
| `availabilityRevision` | 非负安全整数，最大 `9007199254740991` |
| `savedBytes` | 可选，表示对应目录文件已关闭和记录，1～1073741824 字节，并计入清单总预算 |
| `itemCount / windowBytes` | 条目 1～200，按小时选择沿用 Core 的 50 小时上限。窗口 12288～131072 字节，默认 131072 |

### 3.2 Core 授权摘要

Core 从冻结的有序清单计算 `manifestHash`，在可信 MQTT 命令和 HTTP 响应中下发。设备在 `start` 接单时重算并比对，成功前只缓存参数。摘要为 `["cubee.ipc.recording.export.v1",storageId,volumeId,items]` 的 UTF-8 SHA-256，小写十六进制。内层每项依次为 `[recordingId,startAt,endAt,availabilityRevision]`。JSON 紧凑编码，无空白、BOM 和结尾换行。字符串采用上述 ASCII 范围，版本用无前导零的十进制整数，保留清单顺序。已保存记录和会话 ID 独立于摘要。

以下输入对应摘要 `eb590db095528e344af585a30d772b3abdb6a437db26878e1406e89d3f8ad17c`。

```text
["cubee.ipc.recording.export.v1","sd0","1122ABCD",[["rec-a","2026-11-30T02:00:00.000Z","2026-11-30T02:01:00.000Z",0],["rec-b","2026-11-30T02:01:00.000Z","2026-11-30T02:02:00.000Z",0]]]
```

### 3.3 选片握手示例

同一会话的清单有两项。Web C 已复核 `rec-a` 的本地文件，因此仅该条目携带 `savedBytes`。

**Web C → IPC · `recording.export.prepare`**

从清单第 1 项开始提交一页，按 Core 冻结的顺序放入两个条目。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.prepare",
  "reqId": "ex-prepare-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "viewer",
  "target": "device",
  "seq": 1,
  "ts": 1796004301,
  "expiresAt": 1796004306,
  "payload": {
    "firstItem": 1,
    "items": [
      {
        "recordingId": "rec-a",
        "startAt": "2026-11-30T02:00:00.000Z",
        "endAt": "2026-11-30T02:01:00.000Z",
        "availabilityRevision": 0,
        "savedBytes": 98304
      },
      {
        "recordingId": "rec-b",
        "startAt": "2026-11-30T02:01:00.000Z",
        "endAt": "2026-11-30T02:02:00.000Z",
        "availabilityRevision": 0
      }
    ]
  }
}
```

**IPC → Web C · 本页 ACK**

`ackOf` 对应 `ex-prepare-001`。`nextItem=3` 表示两项均已接收，Web C 可以提交 `start`。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "ack",
  "reqId": "ex-ack-001",
  "ackOf": "ex-prepare-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 1,
  "ts": 1796004301.1,
  "payload": {
    "ok": true,
    "code": "COMPLETED",
    "nextItem": 3
  }
}
```

**Web C → IPC · `recording.export.start`**

窗口为 131072 字节。设备收到后核对整份清单及保存记录。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.start",
  "reqId": "ex-start-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "viewer",
  "target": "device",
  "seq": 2,
  "ts": 1796004302,
  "expiresAt": 1796004307,
  "payload": {
    "windowBytes": 131072
  }
}
```

**IPC → Web C · 清单 ACK**

`ackOf` 对应 `ex-start-001`。设备确认 2 项，其中 1 项已保存，接下来发送 `rec-b`。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "ack",
  "reqId": "ex-ack-002",
  "ackOf": "ex-start-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 2,
  "ts": 1796004302.1,
  "payload": {
    "ok": true,
    "code": "COMPLETED",
    "manifestHash": "eb590db095528e344af585a30d772b3abdb6a437db26878e1406e89d3f8ad17c",
    "itemCount": 2,
    "savedCount": 1,
    "windowBytes": 131072
  }
}
```

## 4. 文件传输和保存确认

1. 设备同时只运行一个导出发送任务，执行器每次最多打开一段录像。开流前复核当前卷、正式索引、范围版本和实际文件，计算精确大小。整个清单累计最多 1 GiB，包含已保存文件。单个逻辑录像可使用清单全部剩余字节，将兼容编码和轨道配置的多个物理文件合为一份 MP4，按正式索引计算实际输出长度，包含物理文件标称 512 MiB 之外已合法提交的末尾 GOP。设备保留最多 16384 条 GOP 索引摘要并逐 GOP 读取，超出字节预算或索引计划上限返回 `TOO_LARGE`。当前固件只能证明 `availabilityRevision=0` 时，其他版本按来源不可用处理。发送中遇到换卡、覆盖、删除或读失败时终止并报告结果。
2. LiveKit Byte Stream 的 `id` 为 `{sessionId}:{item}`，即控制消息里的 `streamId`。流头给出 `video/mp4`、安全文件名和精确 `totalSize`，`sessionId`、`deviceId`、`item`、`recordingId` 作为字符串属性。Web C 校验真实发送者、流 ID、清单顺序、属性、MIME、字节大小和剩余预算，随后逐块写入目标。普通下载在 128 MiB 以内使用内存，超过阈值时以 2 MiB 分块写入 IndexedDB，完整接收后由同源 Service Worker 逐块交给浏览器原生下载。设备尾部复核成功后发送正常流结束标记。 [LiveKit Byte Streams](https://docs.livekit.io/transport/data/byte-streams/)
3. 每段从 `sent=0,written=0` 开始。设备分块至多 12288 字节，保持 `sent ≤ min(totalSize, written + windowBytes)`。Web C 等待每次 `write()` 成功后累加 `written`，新写入达到窗口一半或写满整段时发送一次 `credit`。设备只采纳当前流的递增值，重复或旧回授无新增额度，超出已发送字节为 `BAD_PAYLOAD`。
4. Web C 收到正常结束并校验字节数正好等于 `totalSize` 后关闭可写句柄。目录模式在 `close()` 成功且本地保存记录写入成功后发送 `saved`。普通下载由用户确认文件已下载后发送同一报文。保存记录失败按本地保存故障收口并保留已关闭文件。已有的文件不覆盖。设备收到与当前流及声明字节匹配的 `saved` 后确认本段，重投回同一结果。 [File System Standard](https://www.w3.org/TR/file-system/)
5. 设备按录像项等权算进度。设总项数为 `N`，已确认保存数（含跳过项）为 `S`，当前段已确认写入比例为 `F=written/totalSize`，无当前段时 `F=0`。有实际写入或保存事实时，报告 `clamp(floor(100×(S+F)/N),1,99)`，只在整数变化时发送。每段确认保存后递增 `S` 并清零当前段比例。仅全部项均确认保存后发送 `100`。清单全部已保存时，`start` 的 `COMPLETED` 后直接发送 `100`。Web C 以设备发送的有效进度更新界面，首包前显示准备中，收到 `100` 时核对本地清单也已保存齐全。

### 4.1 MP4 与保存确认示例

接续上面的握手，当前文件是 `rec-b.mp4`，大小 65536 字节。

**IPC → Web C · Byte Stream 流头**

`id` 与控制包的 `streamId` 一致。设备通过这个流发送 MP4 字节。

```json
{
  "topic": "recording.export.file",
  "destinationIdentities": [
    "viewer:123456789012345678:ex_demo_001"
  ],
  "id": "ex_demo_001:2",
  "name": "rec-b.mp4",
  "mimeType": "video/mp4",
  "totalSize": 65536,
  "attributes": {
    "sessionId": "ex_demo_001",
    "deviceId": "ipc-example",
    "item": "2",
    "recordingId": "rec-b"
  }
}
```

**Web C → IPC · `recording.export.credit`**

本段累计写入 65536 字节后，浏览器回授累计写入量。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.credit",
  "reqId": "ex-credit-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "viewer",
  "target": "device",
  "seq": 3,
  "ts": 1796004303,
  "payload": {
    "item": 2,
    "streamId": "ex_demo_001:2",
    "written": 65536
  }
}
```

**IPC → Web C · `recording.export.progress`**

文件已写满，等待浏览器关闭文件和保存记录，因此进度为 99%。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.progress",
  "reqId": "ex-progress-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 3,
  "ts": 1796004303.1,
  "payload": {
    "progressPercent": 99
  }
}
```

**Web C → IPC · `recording.export.saved`**

浏览器收到完整流、成功关闭文件并记录保存结果后，提交 `saved`。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.saved",
  "reqId": "ex-saved-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "viewer",
  "target": "device",
  "seq": 4,
  "ts": 1796004304,
  "expiresAt": 1796004309,
  "payload": {
    "item": 2,
    "streamId": "ex_demo_001:2",
    "bytes": 65536
  }
}
```

**IPC → Web C · 保存 ACK**

`ackOf` 对应 `ex-saved-001`。`item` 和 `streamId` 仍指向第二段。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "ack",
  "reqId": "ex-ack-003",
  "ackOf": "ex-saved-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 4,
  "ts": 1796004304.1,
  "payload": {
    "ok": true,
    "code": "COMPLETED",
    "item": 2,
    "streamId": "ex_demo_001:2"
  }
}
```

**IPC → Web C · 完成进度**

两段录像均已确认保存，设备上报 100%。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.progress",
  "reqId": "ex-progress-002",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 5,
  "ts": 1796004304.2,
  "payload": {
    "progressPercent": 100
  }
}
```

## 5. 失败、取消与恢复

设备会话依次处于等待选片、发送、等待保存与终态。每段保存确认后回到发送阶段。清单已全部保存时从等待选片直接进入成功终态。只有当前会话的执行器可以更新状态。

### 5.1 结果码与等待

| `code` | 处理 |
| --- | --- |
| `ACCEPTED / COMPLETED` | 已接单 / 达到该请求的完成边界 |
| `BAD_PAYLOAD / UNSUPPORTED_TYPE / STALE_SEQ` | 参数、状态或摘要不符 / 类型无实现 / 新请求的序号已过旧 |
| `SESSION_MISMATCH / EXPIRED / BUSY` | 合法来源的会话不符 / 超过请求有效期 / 导出任务或有界缓存占用 |
| `SOURCE_UNAVAILABLE / TOO_LARGE` | 当前卷、文件或授权范围无法核实 / 文件超出清单剩余字节或可持有的 GOP 索引数 |
| `MEDIA_ERROR / TIMEOUT / INTERNAL_ERROR` | 读盘、封装或发送错误 / 设备实际等待超时 / 内部处理失败 |

请求失败用 `ack`、`ok=false` 和上述错误码。清单接受后发生的设备后台失败用 `recording.export.failed`，设备停止处理后续录像。Web C 本地写入、关闭句柄或记录失败时立即显示本地保存错误，并尽力发 `cancel(reason=save_failed)`。用户取消时先中止本地接收，再发 `cancel(reason=user_cancel)`。收到取消完成 ACK、对端离房或耗尽等待预算后释放本地连接。设备按先达到的终态收口，取消重投复用原 ACK。明确失败和取消都保留有效已保存文件，迟到 ACK 和进度不能改写终态。

- 设备入房后等待有效启动请求最多 60 秒。Web C 等待设备入房与协商合计最多 60 秒，自本端入房起算。单个控制请求总预算 5 秒，单次 SDK 发布和首次 ACK 等待各最多 750 ms，未取得有效 ACK 时最多原包重发一次。收到 `ACCEPTED` 后等待最终 ACK，所有等待受会话 `activeUntil` 限制。
- 设备在发送阶段等待新增流控额度最多 18 秒，开流准备最多 30 秒。正常发完流并释放源文件后，设备等待 `saved` 最多 65 秒，涵盖 Web C 消化最后一批写入、完成本地保存或用户确认，以及 5 秒控制回执预算。Web C 当前的无进展窗口为 30 秒，在收到 `start` ACK、收到流头、成功写入一块或收到保存 ACK 时重置，包含普通下载的收尾与人工确认。两个计时都受会话 `activeUntil` 约束，重复消息不延长等待。
- 设备退出前先释放文件资源，发送终态后至多保留房间 15 秒用于交付和重放缓存回执。对端离房或到达会话截止时间时提前退出。SDK 数据回调只校验并投递有界工作，文件读取、取消和资源释放由独立任务处理。 [LiveKit Data Packets](https://docs.livekit.io/transport/data/packets/)

### 5.2 失败与取消示例

下面三个分支各自独立，沿用示例会话和请求 ID。

**IPC → Web C · `start` 校验失败**

设备发现清单与授权不符，回复 `ok=false`，通过 `ackOf` 指向 `ex-start-001`。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "ack",
  "reqId": "ex-ack-bad",
  "ackOf": "ex-start-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 2,
  "ts": 1796004302.1,
  "payload": {
    "ok": false,
    "code": "BAD_PAYLOAD"
  }
}
```

**IPC → Web C · `recording.export.failed`**

清单已确认后，设备发现第二段已不可读，直接报告 `SOURCE_UNAVAILABLE`。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.failed",
  "reqId": "ex-failed-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 3,
  "ts": 1796004303,
  "payload": {
    "code": "SOURCE_UNAVAILABLE",
    "item": 2
  }
}
```

**Web C → IPC · `recording.export.cancel`**

用户取消时，浏览器停止接收并提交取消请求。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "recording.export.cancel",
  "reqId": "ex-cancel-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "viewer",
  "target": "device",
  "seq": 4,
  "ts": 1796004304,
  "expiresAt": 1796004309,
  "payload": {
    "reason": "user_cancel"
  }
}
```

**IPC → Web C · 取消 ACK**

设备停止发送并释放文件资源后，回复 `COMPLETED`。

```json
{
  "schemaVersion": 1,
  "topic": "cubee.ipc.recording.export.v1",
  "type": "ack",
  "reqId": "ex-ack-cancel",
  "ackOf": "ex-cancel-001",
  "sessionId": "ex_demo_001",
  "deviceId": "ipc-example",
  "source": "device",
  "target": "viewer",
  "seq": 4,
  "ts": 1796004304.1,
  "payload": {
    "ok": true,
    "code": "COMPLETED"
  }
}
```

### 5.3 完整断线

任一端断线、进入重连、离房或失去会话授权时，停止本次导出。Web C 等待当前本地写入任务收口，按 `close()` 的真实结果记录成功，清理能确认由本次创建且未完成的文件。保存记录绑定设备、卡槽、卷、清单摘要、项序号和授权目录，并保存本地文件名及长度。

恢复使用同一建会入口重新授权，使用新 `sessionId` 和新 MQTT `reqId`。Web C 复核目录身份和实际文件长度，仅对仍然有效的项提交 `savedBytes`。冻结摘要变化时提示选片变化，由用户按新清单发起。摘要相同则设备跳过已保存项，从第一未保存段的字节 0 开始，后续按清单处理。`saved` 或 `100` 未到达的情况也通过新会话的本地记录恢复。

## 6. 切换与验收

`recordingExportVersion` 继续上报整数 `1`，`schemaVersion` 同为 `1`。开发阶段直接替换旧逐段导出实现。Core、Web C 和固件配套采用此合同，废弃逐段 `/next`、`/receipt`、旧恢复入口及对应逐段命令和任务持久化。开发板已安装 MAIN `0.3.51`（`buildId=files-d3454c06062be8ba`），已核对运行程序并确认平台 `getConfig` 成功。录像导出端到端联调待完成。

- [ ] 保存 100 段只建会一次、发送一条逻辑 MQTT 启动命令。逐段传输和结算均在房间内完成。
- [ ] 完整报文不超过 1024 字节。无法通过伪造来源、变更选片或跨会话重投扩大授权范围。相同 ID 的原请求重投复用 ACK，改变内容返回 `BAD_PAYLOAD`。
- [ ] 两端并行入房。命令拒绝、MQTT 启动超时、准备失败、换卷、慢盘、保存失败和取消均有明确收口。所有文件关闭并确认前进度停在 99 或以下。
- [ ] 实板导出一条超过 128 MiB 的录像，确认普通下载与目录写入使用相同的精确长度，普通下载在 Web C 规定的空闲窗口内完成手动确认。超出清单剩余字节的文件返回 `TOO_LARGE`。
- [ ] 文件仍在写入、已关闭但保存确认未送达、`100` 未送达时分别断线。重新建会后跳过已保存且可核实文件，未完成文件从头发送。
