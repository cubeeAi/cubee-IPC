// ESP32 SDK 的生成头裁剪了 TrackInfo.source，而设备对讲只允许麦克风。
// 从原始信令定位同一 SID 的来源，避免把屏幕共享音频误认为对讲。
#include "room_internal.h"
#include "pb_decode.h"
#include <string.h>

// TrackInfo 的 source 字段号来自锁定的 livekit_models.proto。
// 一个 SID 和一个 source 必须在同一条 TrackInfo 内出现。
static bool cubee_microphone(pb_istream_t *track,const char *sid)
{
    bool match=false,source=false;
    while (track->bytes_left) {
        pb_wire_type_t wire;
        uint32_t tag;
        bool eof;
        // 解析失败按不具备授权处理。
        // 不要搜索任意二进制片段来猜测 SID。
        if (!pb_decode_tag(track,&wire,&tag,&eof)) return false;
        if (tag==LIVEKIT_PB_TRACK_INFO_SID_TAG) {
            // SID 不接受截断或内嵌零字节。
            pb_istream_t value;
            uint8_t buf[64];
            // 子消息长度必须位于父级消息之内。
            // 协议库负责限制可读字节数。
            if (wire!=PB_WT_STRING || !pb_make_string_substream(track,&value)) return false;
            size_t size=value.bytes_left;
            // 比较完整的 UTF-8 字节序列。
            // 长度约束在复制之前执行。
            if (size!=strlen(sid) || size>=sizeof(buf) || !pb_read(&value,buf,size) ||
                !pb_close_string_substream(track,&value) || memcmp(buf,sid,size)) return false;
            match=true;
        } else if (tag==9) {
            // 缺失、重复和未知来源全部拒绝。
            uint32_t kind;
            if (source || wire!=PB_WT_VARINT || !pb_decode_varint32(track,&kind) ||
                kind!=LIVEKIT_PB_TRACK_SOURCE_MICROPHONE) return false;
            source=true;
        } else if (!pb_skip_field(track,wire)) return false;
    }
    return match && source;
}

// 指定路径只穿过三层长度前缀消息；不递归扫描任意扩展字段。
// 入口已按信令总大小限流，不会为轨道分配额外的大对象。
static bool cubee_track_fields(pb_istream_t *in,const uint32_t *path,const char *sid)
{
    // 叶子节点是单条 TrackInfo。
    // 只有在这个范围内才能将 SID 与来源关联。
    if (!*path) return cubee_microphone(in,sid);
    while (in->bytes_left) {
        pb_wire_type_t wire;
        uint32_t tag;
        bool eof;
        if (!pb_decode_tag(in,&wire,&tag,&eof)) return false;
        // 不同消息共用外层响应。
        // 跳过不匹配的字段，不解释其内部内容。
        if (tag!=*path) {
            if (!pb_skip_field(in,wire)) return false;
            continue;
        }
        // 某个参与者没有目标轨道时继续检查下一名参与者。
        pb_istream_t sub;
        if (wire!=PB_WT_STRING || !pb_make_string_substream(in,&sub)) return false;
        // 多条记录可能来自不同参与者。
        // 每条轨道必须独立通过来源验证。
        bool found=cubee_track_fields(&sub,path+1,sid);
        // 未命中时仍需跳过剩余字段。
        // 否则下一条外层记录会从错误位置开始。
        if (!pb_close_string_substream(in,&sub)) return false;
        if (found) return true;
    }
    return false;
}

// Join 与 ParticipantUpdate 均携带完整参与者消息，但外层标签不同。
bool cubee_mic_source(const uint8_t *buf,size_t size,bool joining,const char *sid)
{
    // 只在房间监听到参与者变化时调用。
    // 正常逐帧音频路径无需重新解码信令。
    uint32_t path[]={joining ? LIVEKIT_PB_SIGNAL_RESPONSE_JOIN_TAG : LIVEKIT_PB_SIGNAL_RESPONSE_UPDATE_TAG,
        joining ? LIVEKIT_PB_JOIN_RESPONSE_OTHER_PARTICIPANTS_TAG : LIVEKIT_PB_PARTICIPANT_UPDATE_PARTICIPANTS_TAG,
        LIVEKIT_PB_PARTICIPANT_INFO_TRACKS_TAG,0};
    // 输入仅在当前信令处理期间有效。
    // 函数不保留指向收包区的指针。
    pb_istream_t in=pb_istream_from_buffer(buf,size);
    return cubee_track_fields(&in,path,sid);
}
