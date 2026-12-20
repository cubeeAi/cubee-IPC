// 文件流和导出控制共用一个可靠数据通道，房间访问只在导出线程完成。
#ifndef CUBEE_EXPORT_INTERNAL_H
#define CUBEE_EXPORT_INTERNAL_H
#include "cubee_export.h"
#include "cubee_recording.h"
#include "cubee_room.h"
#include "json_fields.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

// MQTT schemaVersion、WebRTC schemaVersion 和设备能力值均保持原整数 1。
// 导出控制主题与回放、直播隔离，由独立的房间及消息类型限定允许操作。
// 阶段和消息名不进入本机持久日志。恢复必须使用 Core 签发的新会话。
// 文件大小在准备阶段才确定。清单和已保存记录先在固定内存预算内暂存。
#define CUBEE_EXPORT_TOPIC "cubee.ipc.recording.export.v1"
#define CUBEE_EXPORT_MAX_SEQ UINT64_C(9007199254740991)
// 文件窗口只按浏览器已写入的字节累加。最大额度是当前清单的总和。
enum { CUBEE_EXPORT_CHUNK = 12*1024, CUBEE_EXPORT_WINDOW = 128*1024,
       CUBEE_EXPORT_LIMIT = 1<<30, CUBEE_EXPORT_ITEMS = 200, CUBEE_EXPORT_CACHE = 512 };

// 时间戳文本直接参与清单摘要，严格规范化后同时保留微秒时间供录像层读取。
// saved 仅代表 浏览器 已关闭相同授权范围的文件，并核对原目录。
// 它可以使该项跳过读盘，不能让浏览器访问额外录像，也不改变 Core 的范围。
// 将线字段与已校验的内部结构分离，明确处理缺少版本字段而非把缺省当作版本 0。
// 范围边界统一解析成 UTC 时间，后续重新编码摘要仍采用固定三个毫秒位。
struct cubee_selection {
    char id[65], start[25], end[25];
    int64_t start_us, end_us;
    uint64_t revision, saved;
};

// 同一 reqId 的相同正文只重放 ACK。过期保护按单调时钟计算。
// 缓存使用原始字节判定重试，JSON 键顺序、有效期、payload 或时间变化均是另一份内容。
// 单一会话只有一个实际浏览器身份，SDK 入口验证之后可按该会话的 reqId 直接索引。
// ACK 拥有自己的身份和序号，不使用原请求编号冒充设备发送顺序。
// 保护时间记录在本地单调时钟上，协议时间只用于接单过期检查。
struct cubee_reply {
    char id[40], *request, *ack;
    int64_t completed;
};

// MQTT 控制线程只读写前三项原子状态和工作者退出后归还的错误。
// 其余状态由入房工作者独占，读文件子线程不操作网络。
struct cubee_export {
    // stop 只要求工作者尽快停止，不能当作已释放的证据。
    // 结束标志发布后由控制线程执行 join。
    atomic_bool stop, joined, ended;
    bool running, acknowledged;
    pthread_t thread;
    int error;
    // 控制命令身份和设备房间身份分别绑定。
    // 入房凭据仅保留到握手完成。
    char request[257], session[129], device[129], viewer[513], volume[9], digest[65];
    char room_name[140], identity[136], token[8193], url[2049];
    struct cubee_admission auth;
    int64_t active_us;
    struct cubee_storage_options storage;
    struct cubee_room *room;
    // 清单容量在接单后按实际授权数量分配。
    struct cubee_selection *items;
    unsigned limit, count, next, saved_count, percent;
    // items 的顺序与 Core 响应相同，分包边界没有业务含义。
    // window 在 start 成功前为零，也是区分准备与传输的状态门禁。
    uint64_t saved_bytes, window, input, output;
    // 当前文件的读取者和发送偏移均不可跨项复用。
    char stream[136];
    // 文件准备阶段只给工作线程写 open_rc、opened_size 和 reader。
    // 已打开标记通知房间线程执行 join，避免占用信令接收。
    pthread_t opener;
    bool opening;
    atomic_bool opened;
    int open_rc;
    uint64_t opened_size;
    struct cubee_export_reader *reader;
    // 每个文件流有独立块号和累计写入量。
    // written 不得大于 sent，否则终止导出。
    uint64_t size, sent, written, index;
    bool trailer, terminal, present;
    int64_t deadline;
    struct cubee_reply *replies;
    unsigned cached;
    // 只保留一个文件块、一个协议缓冲区和一条到达的控制消息。
    unsigned char data[CUBEE_EXPORT_CHUNK], packet[16384];
    struct cubee_user_data incoming;
};

// 单调时钟只用于本地超时；授权截止和控制信封以 UTC 为准。
int64_t cubee_export_time(clockid_t clock);
bool cubee_export_parse(const char *s, int64_t *us);
bool cubee_manifest(struct cubee_export *x);
int cubee_export_control(struct cubee_export *x, const uint8_t *data, size_t len);
int cubee_export_event(struct cubee_export *x, const char *reason, unsigned progress);
int cubee_export_step(struct cubee_export *x);
int cubee_export_advance(struct cubee_export *x);
int cubee_export_progress(struct cubee_export *x);
int cubee_export_fail(struct cubee_export *x, const char *reason);
int cubee_export_release(struct cubee_export *x);
// 三种文件包按协议顺序发送。控制消息使用独立的 UserPacket 封装。
int cubee_stream_header(struct cubee_export *x);
int cubee_stream_chunk(struct cubee_export *x, size_t length);
int cubee_stream_trailer(struct cubee_export *x);
#endif
