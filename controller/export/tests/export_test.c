// 离线导出协议验证。仅在本测试可执行文件中替换网络和录像读取边界。
// 通过标准 protobuf 解码确认实际发送的流头、分块、流尾与定向接收者。
// 这组测试覆盖控制和文件流共同使用可靠通道的情况。
// 测试不签发任何平台凭据，不访问真实房间。
// 只有边界函数经过链接替换，准入和状态机仍运行生产实现。
#include "../export_internal.h"
#include "pb_decode.h"
#include "livekit_models.pb.h"
#include <assert.h>
#include <unistd.h>

// 摘要沿用既有跨语言回归向量，测试不会用待测函数自行构造期望结果。
// 已下载字节超过旧的单文件阈值，不能按较小字段截断。
#define DIGEST "eb590db095528e344af585a30d772b3abdb6a437db26878e1406e89d3f8ad17c"
// 首项由浏览器声明已保存，第二项须通过真实的流封装过程。
// 清单顺序和半开边界共同参与授权摘要。
static const char page[] = "{\"firstItem\":1,\"items\":["
    "{\"recordingId\":\"rec-a\",\"startAt\":\"2026-11-30T02:00:00.000Z\","
    "\"endAt\":\"2026-11-30T02:01:00.000Z\",\"availabilityRevision\":0,\"savedBytes\":134217729},"
    "{\"recordingId\":\"rec-b\",\"startAt\":\"2026-11-30T02:01:00.000Z\","
    "\"endAt\":\"2026-11-30T02:02:00.000Z\",\"availabilityRevision\":0}]}";

// 实际媒体不进入测试仓库。以恰好跨越一个窗口的合成内容触发流控。
static const size_t bytes = CUBEE_EXPORT_CHUNK+3;
static char ack[1025];
static unsigned packets, opened, closed;
static size_t sent;
struct cubee_export_reader { size_t used; };

// 只允许打开冻结列表中未完成的项。
// 此入口验证传递给录像层的剩余预算和时间范围。
int __wrap_cubee_recording_export(const struct cubee_storage_options *o, const struct cubee_export_scope *s,
                                   struct cubee_export_reader **reader, uint64_t *size)
{
    assert(o && !strcmp(s->id,"rec-b") && !strcmp(s->volume,"1122ABCD"));
    // 多项清单的剩余预算必须扣除恢复大小。
    // 第一项不应在导出工作者中触发任何索引读取。
    assert(s->end_us-s->start_us == 60000000 && s->max_bytes == CUBEE_EXPORT_LIMIT-134217729);
    ++opened;
    *size = bytes;
    // 子线程负责构造读取者，父线程回收时检查关闭次数。
    // 读取者在第一次读取前没有隐式偏移。
    *reader = calloc(1,sizeof(**reader));
    assert(*reader);
    return 0;
}

// 每次最多读取 512 字节，确保单块可以跨越多个短读。
ssize_t __wrap_cubee_export_read(struct cubee_export_reader *r, void *buf, size_t n)
{
    // 最后一次读可能不足测试块大小。
    // 调用者不能把这次短读直接理解为文件结束。
    if (n > 512) n = 512;
    assert(n && r->used+n <= bytes);
    memset(buf,0x26,n);
    r->used += n;
    return (ssize_t)n;
}

// 只有全部字节读完才允许进行末尾核验。
int __wrap_cubee_export_check(struct cubee_export_reader *r)
{
    return r->used == bytes ? 0 : -EIO;
}

// 同一导出生命周期下关闭次数必须与打开次数一致。
// 测试中在收到保存回执之前就应释放读取者。
int __wrap_cubee_export_close(struct cubee_export_reader *r)
{
    assert(r);
    free(r);
    ++closed;
    return 0;
}

// 测试只允许单一接收者，禁止发到其他设备或公共主题。
int __wrap_cubee_room_data(struct cubee_room *room, const char *viewer, const char *topic,
                            const uint8_t *body, size_t size)
{
    assert(!room && size <= 1024 && !strcmp(viewer,"viewer:1:session") && !strcmp(topic,CUBEE_EXPORT_TOPIC));
    // 保留完整 JSON 以便同一请求重投时逐字节比对。
    // 设备代码不能在重投时更新输出序号或时间。
    memcpy(ack,body,size);
    ack[size] = 0;
    return 0;
}

// 文件包共用一个递增的传输编号。
// 该编号不同于每个文件从零开始的块序号。
int __wrap_cubee_room_sequence(struct cubee_room *room, uint32_t *seq)
{
    assert(!room);
    *seq = packets+1;
    return 0;
}

// 解码生成的真实流包。SDK 裁剪字段在原始编码中另外核对。
int __wrap_cubee_room_packet(struct cubee_room *room, const uint8_t *data, size_t size)
{
    assert(!room && size <= 16384);
    // 收到的每个包都必须是完整 DataPacket。
    // 不能将原始文件字节切成不带目标身份的 SCTP 消息。
    livekit_pb_data_packet_t p = {0};
    pb_istream_t in = pb_istream_from_buffer(data,size);
    assert(pb_decode(&in,LIVEKIT_PB_DATA_PACKET_FIELDS,&p));
    assert(p.destination_identities_count == 1 && !strcmp(p.destination_identities[0],"viewer:1:session"));
    assert(p.sequence == ++packets);
    // 头部必须同时满足浏览器的标准文件主题和声明长度。
    // 裁剪的轻量协议解码器会忽略部分字段，因此还要验证原始字节。
    if (packets == 1) {
        assert(p.which_value == LIVEKIT_PB_DATA_PACKET_STREAM_HEADER_TAG);
        assert(!strcmp(p.value.stream_header->topic,"recording.export.file"));
        assert(p.value.stream_header->total_length == bytes && p.value.stream_header->has_total_length);
        // 媒体类型与下载名称不在轻量生成结构内。
        // 显式捕获它们在二次编码中丢失的回归。
        assert(memmem(data,size,"video/mp4",9) && memmem(data,size,"rec-b.mp4",9));
        assert(memmem(data,size,"recordingId",11) && memmem(data,size,"deviceId",8));
    } else if (packets <= 3) {
        assert(p.which_value == LIVEKIT_PB_DATA_PACKET_STREAM_CHUNK_TAG);
        assert(p.value.stream_chunk->chunk_index == packets-2);
        // 第一包填满初始额度。
        // 下一包只能使用新的授权额度，恰好覆盖尾部三个字节。
        pb_bytes_array_t *content = p.value.stream_chunk->content;
        assert(content && content->size == (packets == 2 ? CUBEE_EXPORT_CHUNK : 3));
        for (unsigned i = 0; i < content->size; ++i) assert(content->bytes[i] == 0x26);
        sent += content->size;
    } else {
        assert(packets == 4 && p.which_value == LIVEKIT_PB_DATA_PACKET_STREAM_TRAILER_TAG);
        assert(!strcmp(p.value.stream_trailer->stream_id,"session:2"));
    }
    // 释放 nanopb 解码时创建的动态字段。
    // 遗漏释放会在多块文件长期运行时持续积累。
    pb_release(LIVEKIT_PB_DATA_PACKET_FIELDS,&p);
    return 0;
}

// 通过正式的 MQTT 消息准入，只在 ACCEPTED 仍未确认的阶段使用内部协议入口。
// 测试不会尝试连接示例服务器。
static struct cubee_export *cubee_admit(struct cubee_journal *j)
{
    // 使用相对当前 UTC 的短时间授权，避免测试数据固定到特定日期。
    // 入口接受的是已签发信封的结构，真实鉴权仍由服务端执行。
    char text[1600], expiry[32];
    time_t t = time(NULL)+120;
    struct tm tm;
    assert(gmtime_r(&t,&tm) && strftime(expiry,sizeof(expiry),"%Y-%m-%dT%H:%M:%S.000Z",&tm) == 24);
    int n = snprintf(text,sizeof(text),"{\"schemaVersion\":1,\"reqId\":\"export-req\","
        "\"ts\":123,\"type\":\"startRecordingExport\",\"payload\":{\"sessionId\":\"session\","
        "\"storageId\":\"sd0\",\"volumeId\":\"1122ABCD\",\"itemCount\":2,\"manifestHash\":\"" DIGEST "\"},"
        "\"mediaConnection\":{\"sessionId\":\"session\",\"identity\":\"device:ipc\","
        "\"livekitUrl\":\"wss://unit.invalid\",\"room\":\"ipc/export/session\",\"token\":\"t.e.st\","
        "\"purpose\":\"recordingExport\",\"viewerIdentity\":\"viewer:1:session\","
        "\"expiresAt\":\"%s\",\"activeUntil\":\"%s\"}}",expiry,expiry);
    assert(n > 0 && (size_t)n < sizeof(text));
    // 非零包号表示正式下行。
    // 消息长度不含 C 结尾空字节，与 MQTT 的真实接收路径一致。
    struct cubee_message msg = {CUBEE_COMMAND,(uint8_t *)text,(size_t)n,1};
    struct cubee_storage_options o = {0};
    struct cubee_export *x = NULL;
    assert(!cubee_export_command(&x,j,&msg,"ipc",NULL,&o,false) && x);
    // 重复受理不能增加工作者数量。
    // 没有确认接单前调用 poll 不得建立真实网络连接。
    struct cubee_export *first = x;
    assert(!cubee_export_command(&x,j,&msg,"ipc",NULL,&o,false) && x == first);
    assert(!cubee_export_poll(&x,j) && x && !x->running);
    return x;
}

// 请求有效期固定五秒，信用报文不带过期时间。
static void cubee_request(struct cubee_export *x, const char *kind, unsigned seq, const char *payload)
{
    // 请求和回执均受相同的整包预算约束。
    // 测试通过正式解码入口构建并验证控制时效。
    char data[1024], expiry[80] = {0};
    time_t now = time(NULL);
    // 信用属于单向事实，若错误带上 expiresAt 就会被忽略。
    // 模型浏览器和设备独立维护序列号。
    if (strcmp(kind,"credit")) assert(snprintf(expiry,sizeof(expiry),",\"expiresAt\":%lld",(long long)now+5)>0);
    int n = snprintf(data,sizeof(data),"{\"schemaVersion\":1,\"topic\":\"" CUBEE_EXPORT_TOPIC "\","
        "\"type\":\"recording.export.%s\",\"reqId\":\"id-%u\",\"sessionId\":\"session\","
        "\"deviceId\":\"ipc\",\"source\":\"viewer\",\"target\":\"device\",\"seq\":%u,"
        "\"ts\":%lld%s,\"payload\":%s}",kind,seq,seq,(long long)now,expiry,payload);
    assert(n > 0 && (size_t)n < sizeof(data));
    // 控制响应由定向输出边界捕获。
    // 输入缓冲离开调用后不再有效，重放必须来自缓存。
    assert(!cubee_export_control(x,(uint8_t *)data,(size_t)n));
}

// 清单摘要沿用原有测试向量。改动任一录像身份都不能通过。
int main(void)
{
    // 所有命令记录均写入测试私有目录。
    // 结束时还会模拟该目录在断线时消失的情况。
    char tmp[] = "/tmp/cubee-export-XXXXXX", path[128];
    assert(mkdtemp(tmp) && snprintf(path,sizeof(path),"%s/state",tmp)>0);
    struct cubee_journal *j = NULL;
    assert(!cubee_journal_open(&j,path));
    struct cubee_export *x = cubee_admit(j);
    cubee_request(x,"prepare",1,page);
    assert(strstr(ack,"\"nextItem\":3") && cubee_manifest(x));
    // 仅篡改修订号而保持 ID 和范围不变。
    // 若实现漏掉修订号，该清单将错误地通过校验。
    x->items[1].revision++;
    assert(!cubee_manifest(x));
    x->items[1].revision--;
    char old[1025];
    strcpy(old,ack);
    // 缓存回放使用最初接收的正文，不重新生成时间。
    // 相同身份的重投不重复增加准备好的录像数量。
    char *request = x->replies[0].request;
    assert(!cubee_export_control(x,(uint8_t *)request,strlen(request)) && !strcmp(old,ack));
    cubee_request(x,"start",2,"{\"windowBytes\":12288}");
    // 等待时间有限，避免准备线程异常时测试永久挂起。
    // 真实核验线程只会发布一次读取者和总大小。
    for (int i = 0; i < 1000 && x->opening; ++i) {
        assert(!cubee_export_step(x));
        nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    }
    // 先验证跳过了第一项，再检查流控。
    // 标题不能被计入 MP4 的已发送字节。
    assert(opened == 1 && packets == 1);
    assert(!cubee_export_step(x) && sent == CUBEE_EXPORT_CHUNK);
    assert(!cubee_export_step(x) && packets == 2);
    // 等待信用期间不能多发送一个字节。
    // 回授的三个字节足够释放一个尾块。
    // 必须立即恢复发送，但不能产生超出文件长度的新块。
    cubee_request(x,"credit",3,"{\"item\":2,\"streamId\":\"session:2\",\"written\":3}");
    assert(!cubee_export_step(x) && sent == bytes);
    assert(!cubee_export_step(x) && packets == 4 && closed == 1);
    // 保存阶段使用独立时限，不应继承较短的流控时限。
    // 收到 saved 之前的进度上限是 99%。
    assert(x->deadline > cubee_export_time(CLOCK_MONOTONIC)+60000000);
    cubee_request(x,"saved",4,"{\"item\":2,\"streamId\":\"session:2\",\"bytes\":12291}");
    // 只有平台选择的两项均已保存才达到终态。
    // 兼容恢复项与本次实际发送项混合计算。
    assert(x->terminal && strstr(ack,"\"progressPercent\":100"));
    // 移除测试日志目录，模拟断线清理时事务不可写。
    // 必须报告错误，同时释放房间资源和槽位，不能无限轮询。
    assert(!unlink(path) && !rmdir(tmp));
    // 取消和收尾在主控线程串行执行。
    // 断开业务连接时允许丢弃结果，不能在日志故障后留下活动的房间。
    cubee_export_cancel(x);
    assert(cubee_export_poll(&x,j) < 0 && !x);
    cubee_journal_close(&j);
    return 0;
}
