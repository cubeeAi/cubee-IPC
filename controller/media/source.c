// 媒体端副路写入预算为 80ms，ICE 收集期间必须持续取走完整 AU。
// 单生产者和单消费者共享固定环，网络处理不会阻塞媒体读取线程。
#define _POSIX_C_SOURCE 200809L
#include "cubee_source.h"
#include "cubee_video.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// 两个待发位置和一个正在组装的 AU。保存入队时间，独立于采集时钟。
// 队列即使拥塞也总有一个位置可以吸收下一帧，避免向硬件反压。
struct cubee_slot {
    // 帧视图只在同一槽内有效。
    // 载荷地址指向本结构中的 bytes。
    struct cubee_frame frame;
    // 本机入队时刻只用于检测滞留。
    // 与采集端单调时钟无须同步。
    struct timespec queued;
    uint8_t bytes[CUBEE_VIDEO_LIMIT];
};

// 只有取流线程推进 write，房间工作者推进 read。
// 原子索引的发布和读取同时保护普通字段以及槽位中的压缩数据。
struct cubee_source {
    // 只持有副路连接。
    // 协商失败不会停止主录像进程。
    int fd;
    // 成功启动后由创建者等待一次退出。
    // 用 started 区分线程尚未创建的路径。
    pthread_t reader;
    bool started;
    // stop 撤销读取，active 控制预热期丢帧。
    // request 合并尚未消费的恢复提示。
    atomic_bool stop, active, request;
    // 观看工作者写入目标，取流线程只在发生切换时更新硬编预算。
    atomic_bool tcp_relay;
    // 两个索引按槽数取模。
    // 读写位置相等时队列为空。
    atomic_uint read, write;
    // 只由生产者报告首个取流错误。
    // 前台在处理信令之前复核。
    atomic_int error;
    // 以下规格在创建线程前确定，不能在同一连接内切档。
    uint16_t width, height;
    uint32_t duration;
    uint8_t kind;
    // 首帧交给协商的同时，后续帧进入独立的槽位。
    // 首帧的 PTS 在启动线程前初始化。
    // 随后只在生产者内访问。
    uint64_t pts;
    struct cubee_slot slots[3];
};

// cubee_pull 给帧头和完整载荷总计两秒，超时后上层销毁此连接。
// 采集时间单调性覆盖协商期间主动丢弃的帧，防止旧流混入新房间。
static int cubee_pull(struct cubee_source *s, struct cubee_slot *slot)
{
    // 每帧独立计算期限。
    // 短读不延长任何一次等待。
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline)) return -errno;
    deadline.tv_sec += 2;
    struct cubee_frame *f = &slot->frame;
    // 先检查载荷容量，再允许对端填充槽位。
    int rc = cubee_read_video(s->fd, &deadline, slot->bytes, sizeof(slot->bytes), f);
    if (rc) return rc;
    // 首帧和后续帧使用同一规格。
    // 切档必须重新建立连接。
    if (f->width != s->width || f->height != s->height || f->kind != s->kind ||
        f->duration_us != s->duration || f->timestamp_us <= s->pts) return -EPROTO;
    s->pts = f->timestamp_us;
    return 0;
}

// cubee_capture 持续消费副路。协商期间丢弃过时帧，连接就绪后请求新的 IDR。
// 只有写满一个槽才推进索引，消费者不会看到半帧或借用已经复用的地址。
static void *cubee_capture(void *arg)
{
    struct cubee_source *s = arg;
    // 建立房间会错过一段参考帧。
    // 恢复前即使队列空闲也不交付增量帧。
    bool waiting = true;
    bool limited = false;
    int rc = 0;
    while (!atomic_load(&s->stop)) {
        // 合并网络丢包、队列溢出和首次就绪的提示。
        // 先消费 IDR，再取预算。若读到激活请求，必须同时看到激活前提交的预算。
        bool request = atomic_exchange(&s->request, false);
        bool relay = atomic_load(&s->tcp_relay);
        if (request || limited != relay) {
            // 切换预算本身也提示一次关键帧。普通 PLI 保留原来的零字节。
            uint8_t cmd = limited == relay ? 0 : relay ? CUBEE_LIVE_TCP : CUBEE_LIVE_NORMAL;
            limited = relay;
            // 对端关闭时返回错误，避免 SIGPIPE 终止整个设备进程。
            ssize_t n = send(s->fd, &cmd, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n != 1) {
                rc = n < 0 ? -errno : -EPIPE;
                break;
            }
        }
        // 当前写位置独占到读完为止。
        // 读取期间消费者可以继续释放旧槽。
        unsigned w = atomic_load(&s->write);
        struct cubee_slot *slot = &s->slots[w];
        rc = cubee_pull(s, slot);
        if (rc) break;
        // 预热只维持流动，不累积启动缓存。
        if (!atomic_load(&s->active)) continue;
        // 普通帧不能接在已丢失的参考链后面。
        if (waiting && slot->frame.flags != CUBEE_FRAME_FLAG_KEYFRAME) continue;
        // 读完才检查是否有空槽。
        // 即使已拿到 IDR，也不能覆盖消费者的当前帧。
        unsigned next = (w + 1) % 3;
        if (next == atomic_load(&s->read)) {
            // 不能覆盖消费者仍在发送的槽。在下一个恢复点之前抑制增量帧。
            waiting = true;
            atomic_store(&s->request, true);
            continue;
        }
        // 先记录完整帧到达时间。
        // 发布写索引后禁止改动槽内任何字段。
        if (clock_gettime(CLOCK_MONOTONIC, &slot->queued)) {
            rc = -errno;
            break;
        }
        waiting = false;
        atomic_store(&s->write, next);
    }
    // 错误由会话工作者统一收口，后台不直接关闭房间。
    atomic_store(&s->error, rc);
    return NULL;
}

// cubee_source_close 使用 shutdown 打断读帧，join 完成前保持 fd 和所有槽有效。
// 若线程尚未退出，不允许释放它仍可能访问的对象。
int cubee_source_close(struct cubee_source **live)
{
    if (!live || !*live) return 0;
    struct cubee_source *s = *live;
    // 清理失败仍需等待后台退出。
    // 否则释放环形缓冲会造成悬空引用。
    int rc = 0;
    if (s->started) {
        atomic_store(&s->stop, true);
        // shutdown 在唤醒读者的同时保留 fd 编号。
        // 实际关闭推迟到 join 之后。
        if (shutdown(s->fd, SHUT_RDWR) && errno != ENOTCONN) rc = -errno;
        int err = pthread_join(s->reader, NULL);
        if (err) return -err;
        s->started = false;
    }
    // 包括启动中途失败在内，只有创建者能关闭副路。
    if (s->fd >= 0 && close(s->fd)) rc = -errno;
    s->fd = -1;
    free(s);
    *live = NULL;
    return rc;
}

// cubee_source_open 只为当前本地授权档位建立一个私有副路连接。
// socket 使用非阻塞连接；服务端繁忙时显式失败，不能堆积待处理的开流命令。
int cubee_source_open(struct cubee_source **out, const struct cubee_frame **initial,
                     const char *path, enum cubee_live_quality quality, uint8_t kind,
                     uint32_t duration_us)
{
    // 下标为媒体端定义的档位号。
    // 零号保留，不能作为默认分辨率。
    static const uint16_t sizes[][2] = {{0,0},{640,360},{1280,720},{1920,1080},{2560,1440}};
    if (!out || *out || !initial || !path || *path != '/' || !duration_us ||
        quality < CUBEE_LIVE_ECONOMY || quality > CUBEE_LIVE_UHD ||
        (kind != CUBEE_FRAME_H264 && kind != CUBEE_FRAME_H265)) return -EINVAL;
    struct sockaddr_un addr = {.sun_family=AF_UNIX};
    // 沿用主端点目录。
    // 路径截断可能连接到错误进程，必须提前拒绝。
    int n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s.live", path);
    if (n < 0 || (size_t)n >= sizeof(addr.sun_path)) return -ENAMETOOLONG;
    struct cubee_source *s = calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    // 禁止子进程继承套接字。
    // 继承会推迟 VENC 回收。
    s->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int rc = 0;
    if (s->fd < 0 || connect(s->fd, (struct sockaddr *)&addr, sizeof(addr))) {
        rc = -errno;
        goto fail;
    }
    // 高位是 HEVC 选择位，低七位与 cubee_media.h 中枚举保持一致。
    uint8_t mode = (uint8_t)quality | (kind == CUBEE_FRAME_H265 ? 0x80 : 0);
    // 服务端限制首字节的等待时间。
    // 连接一旦建立就先提交档位。
    ssize_t sent = send(s->fd, &mode, 1, MSG_NOSIGNAL);
    if (sent != 1) {
        rc = sent < 0 ? -errno : -EPIPE;
        goto fail;
    }
    s->kind = kind;
    s->width = sizes[quality][0];
    s->height = sizes[quality][1];
    s->duration = duration_us;
    // 预热期间生产者只向零号槽读入，不更新写位置。
    // 末槽可临时借给调用者核对关键帧，无需再分配一个 512 KiB 的 AU。
    // 激活后所有槽位恢复为正常环形队列，借用同时结束。
    struct cubee_slot *first = &s->slots[2];
    // 先检查首帧关键标志。
    // 协商前还需从同一帧核实参数集。
    rc = cubee_pull(s, first);
    if (!rc && first->frame.flags != CUBEE_FRAME_FLAG_KEYFRAME) rc = -EPROTO;
    if (!rc) {
        // 原子状态的初始化只在首帧成功后发生。
        // 未启动的连接清理不访问这些字段。
        atomic_init(&s->read, 0);
        atomic_init(&s->write, 0);
        atomic_init(&s->active, false);
        atomic_init(&s->request, false);
        atomic_init(&s->tcp_relay, false);
        atomic_init(&s->stop, false);
        atomic_init(&s->error, 0);
        // pthread_create 直接返回错误号。
        // 不能使用 errno 判断线程是否建立。
        rc = -pthread_create(&s->reader, NULL, cubee_capture, s);
        s->started = !rc;
    }
    if (rc) goto fail;
    // 只有读取线程已经启动才移交首帧。
    *initial = &first->frame;
    *out = s;
    return 0;
fail:
    // 清理不完整时转交尚未回收的对象，允许调用方继续释放。
    if (cubee_source_close(&s) && s) *out = s;
    return rc;
}

// 只有标准档 H.264 副路支持动态调整。其它规格的协议和码率不变。
void cubee_source_tcp_relay(struct cubee_source *s, bool relay)
{
    if (s->width == 1280 && s->height == 720 && s->kind == CUBEE_FRAME_H264 &&
        atomic_load(&s->tcp_relay) != relay)
        atomic_store(&s->tcp_relay, relay);
}

// cubee_source_activate 结束预热并请求新的解码参考。
// 先检查取流线程的错误，防止把已经断开的副路切入发布状态。
int cubee_source_activate(struct cubee_source *s)
{
    // 同一工作者从早期预览过渡到房间双发时重新请求 IDR，不另启读取者。
    if (!s) return -EINVAL;
    int rc = atomic_load(&s->error);
    if (rc) return rc;
    atomic_store(&s->request,true);
    atomic_store(&s->active,true);
    return 0;
}

// cubee_source_next 在控制帧之后借用一个完整 AU，不在调用线程中等待编码器。
// 上次借出的槽必须已经归还，否则数据将被重复消费。
int cubee_source_next(struct cubee_source *s, bool idr, const struct cubee_frame **frame)
{
    if (!s || !frame || !atomic_load(&s->active)) return -EINVAL;
    *frame = NULL;
    int rc = atomic_load(&s->error);
    if (rc) return rc;
    if (idr) atomic_store(&s->request,true);
    unsigned pos = atomic_load(&s->read);
    // 队列空只代表暂时没有新帧。
    // 断流由读线程的两秒期限判定。
    if (pos == atomic_load(&s->write)) return 0;
    struct cubee_slot *slot = &s->slots[pos];
    struct timespec now;
    // 单调时钟不受 NTP 校时影响。
    // 计算跨秒借位时先扩宽到有符号纳秒。
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -errno;
    int64_t age = (now.tv_sec - slot->queued.tv_sec) * 1000000000LL + now.tv_nsec - slot->queued.tv_nsec;
    // 超龄说明消费线程曾长时间未来取帧（例如同步音频启停），不是副路断流。
    // 断流由读线程写入 s->error，不能把短暂控制阻塞当成源故障并终止观看。
    // 丢弃整段陈旧积压并请求新关键帧，下一次调度直接消费新鲜画面。
    if (age > 250000000) {
        fprintf(stderr,"live source dropped stale backlog\n");
        atomic_store(&s->request,true);
        atomic_store(&s->read,atomic_load(&s->write));
        return 0;
    }
    *frame = &slot->frame;
    return 0;
}

// cubee_source_release 确认上一帧已提交或已放弃，生产者此后才可复用它。
// 仅由单一消费者调用，不能将借用跨越回收边界。
void cubee_source_release(struct cubee_source *s)
{
    unsigned pos = atomic_load(&s->read);
    atomic_store(&s->read,(pos+1)%3);
}
