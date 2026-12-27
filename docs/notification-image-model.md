# 小瞳图文通知图片关联物模型设计

**状态**　小瞳（`RNHLKVOHWCHQ`）生产物模型已更新，关联 [cubee-IPC #6](https://github.com/cubeeAi/cubee-IPC/issues/6)。设备固件已接入实时告警和独立抓拍上传，详见[设备执行边界](interfaces.md#实时侦测告警)。平台侧分流、对象核验、通知投递及真实设备联调仍需另行确认。

## 关联方式

每次侦测最多关联一张通知图片。平台以可信租户、设备、`detectionId` 定位告警，以 `mediaType=notificationImage` 区分用途。一次侦测跨段仍用同一张图，同一段内两次侦测可以各有一张。录像通过 `recordingIndexed.params.detections[].detectionId` 回查，图片无需等待录像分配 ID 或结束。

沿用 [小瞳物模型](../configs/products/RNHLKVOHWCHQ.tsl.json) 的一项服务和两项事件。保留 `notificationMode` 的三个取值，保留 `recordingIndexed.thumbnailRef` 的封面语义。通知图片不写入封面字段，不创建新录像或可播区间。

## 物模型变更

| 定义 | 参数位置 | 字段 | 类型与约束 |
|---|---|---|---|
| `detectionTriggered` · alert | outputParams | 新增 `imageExpected` | bool，可选。true 表示通知图片已上传成功且设备已上报成功结果。false 或缺省只按文字处理 |
| `getMediaUploadUrl` · async | inputParams | `mediaType` | 必填，保留 `thumbnail`，新增 `notificationImage`（通知图片） |
| 同上 | inputParams | 新增 `detectionId`，调整 `recordingId` 说明 | string，1～64 字符，按用途二选一 |
| 同上 | outputParams | `mediaRef` | 保留原字段和结构，描述改为绑定可信设备、用途、相应业务 ID、文件类型和字节数 |
| `mediaUploadCompleted` · info | outputParams | `mediaType` | 必填，保留 `thumbnail` 和 `video`，新增 `notificationImage` |
| 同上 | outputParams | 新增 `detectionId`，将 `recordingId` 的全局必填改为条件必填 | string，1～64 字符，按用途二选一。更新 `mediaRef` 和事件说明以覆盖通知图片 |

图片上传申请使用首次命中时生成的 `detectionId`，申请时尚无 `detectionTriggered`。设备按本次上传的最终结果设置 `imageExpected`。该字段不授予上传或查看权限，不能代替对象核验。

### 按用途校验

| mediaType | 授权申请及结果中的身份 | 结果中的 ranges | 资源归属 |
|---|---|---|---|
| `thumbnail` | 必须有 recordingId，禁止 detectionId | 禁止 | 一条录像的封面 |
| `notificationImage` | 必须有 detectionId，禁止 recordingId | 禁止 | 一次侦测的通知图片 |
| `video` | 仅沿用结果事件，必须有 recordingId，禁止 detectionId | 成功必填 1～32 个，失败禁止 | 录像视频 |

上述互斥仅适用于上传申请和结果。`detectionTriggered` 仍必带 `detectionId`，且可同时携带已知的 `recordingId`。禁止用空字符串、null 或虚构的录像号代替缺失字段。

- TSL 的两个身份字段均设为可选，条件必填写入字段说明。[请求 Schema](../configs/products/getMediaUploadUrl.request.schema.json) 的 payload 已用 `oneOf` 区分两种图片用途，保留未知字段拒绝。服务端在申请与结果入口分别执行上表校验。同步维护枚举的 `enumItems` 与已有的 `values`。
- 两种图片申请都必填 `fileName`、`contentType`、`size`。通知图片首版限 JPEG，扩展名与 MIME 一致，大小为 1～5242880 字节，沿用现有授权上限。普通封面的文件类型保持原约定。响应仍为 `mediaRef`、`uploadUrl`、`method`、`headers`、`expiresAt`，不增加回显字段。
- 图片结果沿用 `status`。成功必须有 `mediaRef`（1～256 字符），禁止 `reason`。失败必须有 `reason`（1～256 字符的稳定原因码），禁止 `mediaRef`。签名 URL、请求头和图片字节均不得写入事件。

## 一次告警的报文

以下只展示业务对象。外层保留原 MQTT 事件信封和 req/resp 信封，事件时间戳为毫秒，申请的 `ts` 为秒。

**1. 抓拍后申请 `getMediaUploadUrl.payload`**　文件长度取实际 JPEG 字节数。

```json
{
  "mediaType": "notificationImage",
  "detectionId": "det-demo-1",
  "fileName": "notification.jpg",
  "contentType": "image/jpeg",
  "size": 28672
}
```

**2. 上报 `mediaUploadCompleted.params`**　实际 PUT 成功后回报授权中的资源标识。申请时预留的标识本身不能证明文件可用。

```json
{
  "mediaType": "notificationImage",
  "detectionId": "det-demo-1",
  "status": "success",
  "mediaRef": "media-demo-1"
}
```

**3. 发送 `detectionTriggered.params`**　收到上述结果的 MQTT PUBACK 后才发送告警，保留首次命中的时间与标识。成功示例如下，未分配录像号时省略 `recordingId`。

```json
{
  "detectionId": "det-demo-1",
  "channel": 0,
  "target": "person",
  "occurredAt": "2026-12-27T08:00:00.123Z",
  "imageExpected": true
}
```

**失败降级**　抓拍失败、授权被拒、上传中断或重试耗尽时，第二步上报失败结果，第三步使用同一侦测身份并将 `imageExpected` 设为 false，只发一条文字告警。若连结果都无法编码，直接保留文字告警。

```json
{
  "mediaType": "notificationImage",
  "detectionId": "det-demo-1",
  "status": "failure",
  "reason": "PRIVACY_POLICY_CHANGED"
}
```

## 模式、时序与隐私

- `off` 不产生新告警或通知图片任务，重新开启不补发。`textOnly` 发送文字告警，`imageExpected=false`。`rich` 仅在 PUT 返回 2xx 并已上报成功结果后置 true。离线、无上传白名单或图片槽已满时不安排任务，直接生成文字告警，不上报图片结果。三个模式都不改变普通封面策略。
- 抓拍取本次确认命中附近、经过隐私遮挡的真实画面，不挪用其他时刻的封面。上传前重新核对摄像头许可、当前通知模式、隐私策略版本和上传授权。许可收回、退出 rich 或遮挡规则变化时取消尚未上传的旧图，已承诺的任务回报失败。重新开启不重传旧图。
- 同一告警只发一次 `alert`，图片结果始终为 `info`。同一申请重传保持 `reqId`、时间和内容，地址过期后换新 `reqId`，保留 `detectionId`。有限重试结束后只报一次最终结果。告警与结果各有独立 `messageId`，各自重传时保留原时间、身份及完整报文。
- 平台按可信租户、设备、用途和侦测 ID 核对授权及对象，验证文件存在、类型和长度后才允许展示。结果先到时仅在有界期限内暂存，关联到同一条 `imageExpected=true` 的告警后才可见。孤立结果不创建告警。图片不可用或等待超时保留文字，后续有效图片仅更新原记录，不产生第二次提醒。
- 每次侦测最多绑定一张已验证图片。重复成功幂等，旧授权的迟到结果不能覆盖新图，失败不能清除已验证图片。已撤销、删除或过期的资源不能因重投恢复。读取时检查当前用户权限，通知内容和事件历史不暴露上传凭据。

## 兼容与验收

[现有授权入口](https://github.com/cubeeAi/AiBot/blob/master/cubee-core-parent/cubee-core-device/src/main/java/com/cubee/core/device/application/DeviceRequestService.java) 走录像缩略图服务，[结果处理](https://github.com/cubeeAi/AiBot/blob/master/cubee-core-parent/cubee-core-device/src/main/java/com/cubee/core/device/application/recording/RecordingProjectionService.java) 进入录像解析。后台需先按用途分流通知图片，再执行各自的身份校验，避免通知结果写入录像表。仅更新 TSL 无法启用此链路。

启用固件的通知图片功能前，接收端须兼容旧报文与新分支。旧设备缺少 `imageExpected` 时保持文字行为。0.3.66 先发告警，true 仅代表已安排任务，须兼容结果晚到。0.3.67 起先发结果，PUBACK 仅确认 MQTT 投递，不能代替对象核验。新设备遇到不支持新用途的后台时保留文字告警，禁止改用 `thumbnail` 代传。回退时先停用通知图片发送，保留对在途结果的兼容。

| 场景 | 预期 |
|---|---|
| 无录像号、同段两次命中、一次命中跨两段 | 可先关联通知图、两次各有独立图片、跨段只关联一次 |
| 同时存在录像封面和通知图 | 各自更新，任一方失败不影响另一方 |
| 等待授权或 PUT 进行中 | 不发送该侦测的告警，其他文字告警仍可发送 |
| PUT 成功或失败 | 先报成功或失败结果，收到 PUBACK 后只发一条对应的图文或文字告警 |
| 结果先到、事件重投、过期重申、失败迟到 | 一条告警，最多一张有效图片，不重复提醒 |
| 缺少身份、双身份、跨设备或跨用途引用、文件不符 | 拒绝关联，禁止展示 |
| 关闭通知、仅文字、隐私变化、抓拍失败、网络超时 | 按模式停止或降级，录像索引保持原有行为 |
