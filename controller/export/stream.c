// LiveKit ESP32 的 nanopb 绑定裁剪了 MIME、文件名和 attributes。
// 使用官方模型的字段号和 nanopb 编码原语补全标准 DataStream 协议。
// 不把文件内容塞进私有 JSON，也不经过 MQTT 传输录像。
#include "export_internal.h"
#include "livekit_models.pb.h"
#include "pb_encode.h"

// 对应 livekit_models.proto 中被轻量绑定裁掉的字段。
// Header.attributes 是一个重复的 map entry，键和值为字段 1、2。
enum { CUBEE_MIME = 4, CUBEE_ATTRIBUTES = 8, CUBEE_FILENAME = 1, CUBEE_PREFIX = 1024 };

// 官方模型中的序号、时间和长度都采用非负 varint。
// 不能按主机字节序直接拷贝整数。
static bool cubee_uint(pb_ostream_t *out, uint32_t field, uint64_t n)
{
    return pb_encode_tag(out,PB_WT_VARINT,field) && pb_encode_varint(out,n);
}

// 消息、字符串和原始块都使用长度定界，二进制 MP4 可以包含任意零字节。
static bool cubee_bytes(pb_ostream_t *out, uint32_t field, const void *data, size_t n)
{
    return pb_encode_tag(out,PB_WT_STRING,field) && pb_encode_string(out,data,n);
}

// 文件名与流身份已在上层做过长度限制。
// 编码长度不含末尾零字节。
static bool cubee_string(pb_ostream_t *out, uint32_t field, const char *text)
{
    return cubee_bytes(out,field,text,strlen(text));
}

// 属性内容仅由已验证的 session、device、item 和 recordingId 提供。
// 最长值不超过 128 字节，编码空间不足时整包丢弃并报告错误。
static bool cubee_attribute(pb_ostream_t *out, const char *key, const char *value)
{
    // 单个属性需要独立的内嵌消息长度。
    // 先写到短缓冲中，再作为字段 8 追加到流头。
    uint8_t entry[192];
    pb_ostream_t sub = pb_ostream_from_buffer(entry,sizeof(entry));
    return cubee_string(&sub,1,key) && cubee_string(&sub,2,value) &&
           cubee_bytes(out,CUBEE_ATTRIBUTES,entry,sub.bytes_written);
}

// 文件流的可靠 sequence 与 UserPacket 共用发布端计数器。
// 发布前取得当前值，成功发送后由 WebRTC 层统一推进。
static int cubee_packet(struct cubee_export *x, uint32_t field, size_t body)
{
    // 端侧控制的 ACK、进度与文件不经 MQTT 或 Core 转发。
    // 文件头、块和 Trailer 都使用同一个可靠发送序列。
    uint32_t seq;
    int rc = cubee_room_sequence(x->room,&seq);
    if (rc) return rc;
    // 定向身份最多占用 512 字节。
    // 剩余空间足够编码消息头、序号和负载长度。
    pb_ostream_t out = pb_ostream_from_buffer(x->packet,CUBEE_PREFIX);
    if (!cubee_string(&out,LIVEKIT_PB_DATA_PACKET_DESTINATION_IDENTITIES_TAG,x->viewer) ||
        !cubee_uint(&out,LIVEKIT_PB_DATA_PACKET_SEQUENCE_TAG,seq) ||
        !pb_encode_tag(&out,PB_WT_STRING,field) || !pb_encode_varint(&out,body)) return -EMSGSIZE;
    // 复用单份缓冲区，移动时源和目的可能重叠。
    memmove(x->packet+out.bytes_written,x->packet+CUBEE_PREFIX,body);
    return cubee_room_packet(x->room,x->packet,out.bytes_written+body);
}

// 每个逻辑录像对应一个独立流。长度来自已核验的导出读取者。
// 不暴露录像目录结构、原始片段名或在卡上的临时路径。
int cubee_stream_header(struct cubee_export *x)
{
    pb_ostream_t out = pb_ostream_from_buffer(x->packet+CUBEE_PREFIX,sizeof(x->packet)-CUBEE_PREFIX);
    // Start 和 End 是原始录像的业务时间，不参与 RTP 或传输计时。
    // Revision 由录像索引校验。旧的 Core 列表无法保证这段录像仍能读取。
    // 装载记录中的逻辑 ID 不是本地路径，RTC 不负责解释文件名。
    const char *id = x->items[x->next-1].id;
    char item[12], name[72];
    uint8_t sub[96];
    // ByteHeader 是 Header 的 oneof 分支。
    // 接收端依据它区分普通文本和文件。
    pb_ostream_t byte = pb_ostream_from_buffer(sub,sizeof(sub));
    if (snprintf(item,sizeof(item),"%u",x->next) <= 0 ||
        snprintf(name,sizeof(name),"%s.mp4",id) <= 0 ||
        !cubee_string(&byte,CUBEE_FILENAME,name)) return -EINVAL;
    // 时间单位与 MQTT 业务回执不同。
    // 文件元数据时间按 LiveKit 协议传 UTC 毫秒。
    int64_t now = cubee_export_time(CLOCK_REALTIME);
    if (now <= 0) return -EIO;
    if (!cubee_string(&out,LIVEKIT_PB_DATA_STREAM_HEADER_STREAM_ID_TAG,x->stream) ||
        !cubee_uint(&out,LIVEKIT_PB_DATA_STREAM_HEADER_TIMESTAMP_TAG,(uint64_t)now/1000) ||
        !cubee_string(&out,LIVEKIT_PB_DATA_STREAM_HEADER_TOPIC_TAG,"recording.export.file") ||
        !cubee_string(&out,CUBEE_MIME,"video/mp4") ||
        !cubee_uint(&out,LIVEKIT_PB_DATA_STREAM_HEADER_TOTAL_LENGTH_TAG,x->size) ||
        !cubee_attribute(&out,"sessionId",x->session) || !cubee_attribute(&out,"deviceId",x->device) ||
        !cubee_attribute(&out,"item",item) || !cubee_attribute(&out,"recordingId",id) ||
        !cubee_bytes(&out,LIVEKIT_PB_DATA_STREAM_HEADER_BYTE_HEADER_TAG,sub,byte.bytes_written))
        return -EMSGSIZE;
    return cubee_packet(x,LIVEKIT_PB_DATA_PACKET_STREAM_HEADER_TAG,out.bytes_written);
}

// 文件块序号从零开始，与同一房间内的全局可靠消息序号独立。
int cubee_stream_chunk(struct cubee_export *x, size_t length)
{
    pb_ostream_t out = pb_ostream_from_buffer(x->packet+CUBEE_PREFIX,sizeof(x->packet)-CUBEE_PREFIX);
    // 单次最多读取一个分块，等到窗口允许才填充，文件不会整体进入内存。
    // 每份流从块序号 0 开始，与同会话其它文件的序号相互独立。
    if (length > sizeof(x->data) ||
        !cubee_string(&out,LIVEKIT_PB_DATA_STREAM_CHUNK_STREAM_ID_TAG,x->stream) ||
        !cubee_uint(&out,LIVEKIT_PB_DATA_STREAM_CHUNK_CHUNK_INDEX_TAG,x->index) ||
        !cubee_bytes(&out,LIVEKIT_PB_DATA_STREAM_CHUNK_CONTENT_TAG,x->data,length)) return -EMSGSIZE;
    return cubee_packet(x,LIVEKIT_PB_DATA_PACKET_STREAM_CHUNK_TAG,out.bytes_written);
}

// 只在全部字节发送并再次确认源文件身份后发正常流尾。
// 浏览器还必须单独回报 saved 才能把本项计为完成。
int cubee_stream_trailer(struct cubee_export *x)
{
    pb_ostream_t out = pb_ostream_from_buffer(x->packet+CUBEE_PREFIX,sizeof(x->packet)-CUBEE_PREFIX);
    if (!cubee_string(&out,LIVEKIT_PB_DATA_STREAM_TRAILER_STREAM_ID_TAG,x->stream)) return -EMSGSIZE;
    // 正常尾包只带 stream_id。
    // 异常由独立的失败事件说明，避免接收者误判为完整文件。
    return cubee_packet(x,LIVEKIT_PB_DATA_PACKET_STREAM_TRAILER_TAG,out.bytes_written);
}
