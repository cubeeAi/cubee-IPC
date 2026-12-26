// 仅验证房间名册中的对讲麦克风阶段，不建立 SFU 连接或发送网络信令。
// 测试载荷手写为最小 SignalResponse.update；生产解析仍使用真实 nanopb 和 source 检查。
// 断言均通过正式授权和音频交付共用的 cubee_track_present 观察。
// 这样既不复制生产状态机，也能覆盖初始静音、解除静音、再次静音和新 SID。
// 所有更新使用固定合成身份，测试不会读取实际参与者、凭据或媒体。
#include "cubee_room.h"
#include "livekit_models.pb.h"
#include <assert.h>
#include <errno.h>

// 直接使用生产名册判断，时间单位为单调毫秒。
int cubee_test_viewers(struct cubee_room *room,int64_t now);
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// 测试只验证纯内存状态，不加载网络实现，也不读取任何真实用户媒体。
// 所有消息都由固定测试身份和合成轨道 SID 构成。

// 只存在于启用 CUBEE_TEST_RECEIVER 的测试编译单元。
// 更新入口复用正式房间解析；查询入口复用正式授权与音频交付使用过的判定。
bool cubee_test_room_update(struct cubee_room *room, const uint8_t *buf, size_t size);
bool cubee_test_room_track_present(const struct cubee_room *room, const char *viewer, const char *sid);
struct cubee_room *cubee_test_room_new(const char *session);
void cubee_test_room_free(struct cubee_room *room);

// 手写 protobuf 只用固定栈缓冲，容量在每次写入前核对。
// 不依赖编码器是否包含已被 SDK 裁剪的 TrackInfo.source 字段。
struct cubee_output {
    // 当前写入位置和固定容量共同限制每次编码，避免越界或截断字段。
    uint8_t *buf;
    size_t used, capacity;
};

// 写入一个无符号 varint；测试消息的字段号与长度都很小。
static void cubee_varint(struct cubee_output *out, uint32_t value)
{
    do {
        assert(out->used < out->capacity);
        uint8_t byte = (uint8_t)(value & 0x7f);
        value >>= 7;
        if (value) byte |= 0x80;
        out->buf[out->used++] = byte;
    } while (value);
}

// 写入一个长度前缀字段，数据按原字节复制，禁止超出预分配的缓冲区。
static void cubee_bytes(struct cubee_output *out, uint32_t field,
                        const void *data, size_t length)
{
    assert(length <= UINT32_MAX);
    cubee_varint(out, field << 3 | 2);
    cubee_varint(out, (uint32_t)length);
    assert(length <= out->capacity - out->used);
    if (length) memcpy(out->buf + out->used, data, length);
    out->used += length;
}

// 写入一个无符号标量字段；布尔值在此显式编码成 0 或 1。
static void cubee_uint(struct cubee_output *out, uint32_t field, uint32_t value)
{
    cubee_varint(out, field << 3 | 0);
    cubee_varint(out, value);
}

// 按真实服务端消息层级包装一条参与者麦克风轨道更新。
// 静音标志与 source 都放进原始字节，生产名册会重新解码而不是读取测试变量。
static bool cubee_send_track(struct cubee_room *room, const char *track_sid,
                             bool muted, bool microphone, const char *mime)
{
    const char *viewer = "viewer:42:test";
    // 各层缓冲只容纳一条参与者更新，长度上限远大于实际编码长度。
    // 所有输出仅存在于本函数栈上，更新入口会在返回前完成复制和解析。
    uint8_t track[128], permission[16], participant[256], update[512], response[1024];
    struct cubee_output t = {track, 0, sizeof(track)};
    // TrackInfo: sid=1, type=2, muted=4, source=9, mime_type=11。
    // 测试根据场景选择音轨的声明，接收端需独立验证媒体类型与来源。
    cubee_bytes(&t, 1, track_sid, strlen(track_sid));
    cubee_uint(&t, 2, LIVEKIT_PB_TRACK_TYPE_AUDIO);
    cubee_uint(&t, 4, muted ? 1u : 0u);
    cubee_uint(&t, 9, microphone ? LIVEKIT_PB_TRACK_SOURCE_MICROPHONE
                                : LIVEKIT_PB_TRACK_SOURCE_CAMERA);
    cubee_bytes(&t, 11, mime, strlen(mime));
    // 生成描述把 ParticipantInfo.permission 标为 REQUIRED，即使名册不读取能力。
    // 按真实服务端消息提供 permitted 子消息，避免解码器因缺少字段而拒绝外层更新。
    struct cubee_output permission_writer = {permission, 0, sizeof(permission)};
    // 订阅、发布麦克风和发布数据三个权限字段都按真实参与者设置为允许。
    // 这里只满足解码器的字段存在性，生产名册仍只按会话身份和麦克风来源授权。
    cubee_uint(&permission_writer, 1, 1); // can_subscribe
    cubee_uint(&permission_writer, 2, 1); // can_publish
    cubee_uint(&permission_writer, 3, 1); // can_publish_data
    struct cubee_output p = {participant, 0, sizeof(participant)};
    // ParticipantInfo: sid=1, identity=2, state=3, tracks=4。
    cubee_bytes(&p, 1, "PA_voice_track_test", 19);
    cubee_bytes(&p, 2, viewer, strlen(viewer));
    cubee_uint(&p, 3, LIVEKIT_PB_PARTICIPANT_INFO_STATE_ACTIVE);
    cubee_bytes(&p, 4, track, t.used);
    cubee_bytes(&p, 11, permission, permission_writer.used);
    struct cubee_output u = {update, 0, sizeof(update)};
    // ParticipantUpdate.participants=1。
    cubee_bytes(&u, 1, participant, p.used);
    struct cubee_output r = {response, 0, sizeof(response)};
    // SignalResponse.update=5；与 cubee_mic_source 的 joining=false 路径一致。
    cubee_bytes(&r, 5, update, u.used);
    return cubee_test_room_update(room, response, r.used);
}

// 只用参与者更新撤销观看，不发送 stopLive，模拟浏览器退出时丢失停止请求。
static void cubee_leave(struct cubee_room *room,const char *sid)
{
    uint8_t person[128],update[160],response[192];
    struct cubee_output p={person,0,sizeof(person)},u={update,0,sizeof(update)},r={response,0,sizeof(response)};
    cubee_bytes(&p,1,sid,strlen(sid));
    cubee_bytes(&p,2,"viewer:42:test",14);
    cubee_uint(&p,3,LIVEKIT_PB_PARTICIPANT_INFO_STATE_DISCONNECTED);
    cubee_bytes(&p,11,"",0);
    cubee_bytes(&u,1,person,p.used);
    cubee_bytes(&r,5,update,u.used);
    assert(cubee_test_room_update(room,response,r.used));
}

// 用空房间验证从预发布静音到解除静音、再次静音停止以及换新发布的完整阶段转换。
// 状态转换只依赖名册快照，测试不需要启动 PeerConnection、平台或真实麦克风。
int main(void)
{
    // 产品结构只在实现单元可见，测试通过专用生命周期入口取得空房间。
    struct cubee_room *room = cubee_test_room_new("test");
    assert(room);
    const char *viewer = "viewer:42:test";
    const char *first = "TR_voice_first";
    // 客户端按合同先静音发布再请求开启；预发布轨道必须已经可用于 talk 校验。
    assert(cubee_send_track(room, first, true, true, "audio/opus"));
    assert(cubee_test_room_track_present(room, viewer, first));
    // 收到解除静音后轨道继续可用于播放；稍后再次静音才是真正的停止信号。
    // 进入实际播放后轨道仍必须保留原有身份，不能因为阶段变化被清出房间。
    assert(cubee_send_track(room, first, false, true, "audio/opus"));
    assert(cubee_test_room_track_present(room, viewer, first));
    // 这条 muted 更新发生在收到过 unmuted 之后，必须从可交付集合中移除。
    assert(cubee_send_track(room, first, true, true, "audio/opus"));
    assert(!cubee_test_room_track_present(room, viewer, first));
    // 连续重复的 muted 快照必须保持停止态，不能重新误判为初始静音预发布。
    // 若只在单次快照中比较 muted，这一轮就会被错误地重新授权。
    assert(cubee_send_track(room, first, true, true, "audio/opus"));
    assert(!cubee_test_room_track_present(room, viewer, first));
    // 发布者重新解除静音时允许该观测恢复；业务层仍由退役 SID 禁止复用旧授权。
    // 测试只确认房间观察正确，SID 去重由正式语音工作者的 used 表独立负责。
    assert(cubee_send_track(room, first, false, true, "audio/opus"));
    assert(cubee_test_room_track_present(room, viewer, first));
    // 更换发布 SID 后，全新的静音轨道仍应通过初始预发布路径进入握手。
    // 旧 SID 的阶段不能污染新 SID 的初始静音判定。
    const char *second = "TR_voice_second";
    assert(cubee_send_track(room, second, true, true, "audio/red"));
    assert(cubee_test_room_track_present(room, viewer, second));
    // 非麦克风来源不能因静音状态变化而获得对讲授权，空快照必须撤销旧轨道。
    // 这条视频来源的音频即使解除静音也不具备对讲资格，旧麦克风记录须同时消失。
    assert(cubee_send_track(room, second, false, false, "audio/red"));
    assert(!cubee_test_room_track_present(room, viewer, second));
    // MIME 大小写不改变 Opus 类型，其他音频编码不进入现有接收路径。
    assert(cubee_send_track(room, second, true, true, "audio/OPUS"));
    assert(cubee_test_room_track_present(room, viewer, second));
    assert(cubee_send_track(room, second, false, true, "audio/PCMU"));
    assert(!cubee_test_room_track_present(room, viewer, second));
    // 迟到的旧 SID 不得让仍在观看的连接失效。
    cubee_leave(room,"PA_previous");
    assert(!cubee_test_viewers(room,1000));
    assert(!cubee_test_viewers(room,20000));
    // 短暂离开后重入，原期限不得继续生效。重复离场也不能推迟回收。
    cubee_leave(room,"PA_voice_track_test");
    assert(!cubee_test_viewers(room,21000));
    assert(!cubee_test_viewers(room,23999));
    assert(cubee_send_track(room,first,false,true,"audio/opus"));
    assert(!cubee_test_viewers(room,25000));
    cubee_leave(room,"PA_voice_track_test");
    assert(!cubee_test_viewers(room,26000));
    cubee_leave(room,"PA_voice_track_test");
    assert(cubee_test_viewers(room,29000)==-ENOTCONN);
    cubee_test_room_free(room);
    // 观看端未能入房时也必须释放，首次等待不套用离场的短期限。
    room=cubee_test_room_new("test");
    assert(room && !cubee_test_viewers(room,1000));
    assert(!cubee_test_viewers(room,15999));
    assert(cubee_test_viewers(room,16000)==-ENOTCONN);
    // 测试房间未建立连接，释放路径只回收本单元分配的空结构。
    cubee_test_room_free(room);
    return 0;
}
