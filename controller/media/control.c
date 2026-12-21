// 设备命令在独立连接上执行，避免一条超时应答污染下一条命令。
#define _GNU_SOURCE
#include "capture_internal.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// 采集和墙钟时间使用相同单位，时钟来源由调用者明确选择。
// ARM 上秒部分先扩展到 64 位。
// 保留微秒精度即可覆盖采集时钟。
int64_t cubee_clock_us(clockid_t clock)
{
    struct timespec ts;
    if (clock_gettime(clock,&ts)) return -1;
    return (int64_t)ts.tv_sec*1000000 + ts.tv_nsec/1000;
}

// 条件变量统一使用 CLOCK_MONOTONIC，超时从操作开始计。
// 线程等待和视频读取都使用相同基准。
// 纳秒余数必须归一到一秒以内。
struct timespec cubee_after_ms(unsigned ms)
{
    // 写命令和读结果共享三秒。
    // 没有连接复用，也不会在超时后自动重放硬件动作。
    int64_t end = cubee_clock_us(CLOCK_MONOTONIC) + ms*1000LL;
    return (struct timespec){end/1000000,(end%1000000)*1000};
}

// 媒体端点由同一个基路径派生，不允许截短导致连接其他服务。
// 非阻塞连接遇到内核队列拥塞时交由启动阶段按总期限重试。
// 只使用文件系统中的 Unix socket。
// 描述符不能被转码或诊断子进程继承。
int cubee_local_connect(const char *path, const char *suffix)
{
    struct sockaddr_un addr = {.sun_family=AF_UNIX};
    // 路径过长时拒绝整个操作。
    // 不能把截断后的路径误当作设备端点。
    int n = snprintf(addr.sun_path,sizeof(addr.sun_path),"%s%s",path,suffix);
    if (n<1 || (size_t)n>=sizeof(addr.sun_path)) return -ENAMETOOLONG;
    int fd = socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd<0) return -errno;
    // 本地连接建立成功后仍保留非阻塞属性。
    // 实际读写只受本次操作的绝对期限控制。
    if (!connect(fd,(struct sockaddr *)&addr,sizeof(addr))) return fd;
    // 关闭失败连接前先保存原始错误。
    // 调用者依赖它判断是否仍在启动阶段。
    int rc = -errno;
    close(fd);
    return rc;
}

// 处理短读写、信号和对端提前关闭；绝对期限不会随每次读写延长。
// 即使对端进程突然退出，写端也不能因 SIGPIPE 终止整个主控。
// 读取使用者提供可写缓冲区。
// 发送期间只借用输入，不改变其内容。
int cubee_local_io(int fd, void *buffer, size_t bytes, bool send_data, int64_t deadline)
{
    uint8_t *p = buffer;
    // 只对尚未收发的剩余部分继续操作。
    // 零长度回复无需额外系统调用。
    while (bytes) {
        int64_t now = cubee_clock_us(CLOCK_MONOTONIC);
        if (now<0 || now>=deadline) return -ETIMEDOUT;
        // 等待毫秒数向上取整。
        // 短于一毫秒的尾部仍可完成一次就绪检查。
        struct pollfd pollfd = {fd,send_data ? POLLOUT : POLLIN,0};
        int rc = poll(&pollfd,1,(int)((deadline-now+999)/1000));
        if (rc<0 && errno==EINTR) continue;
        if (rc<=0) return rc ? -errno : -ETIMEDOUT;
        // 事件到达与实际收发之间仍可能出现短暂不可用。
        // 重新使用剩余总预算等待。
        ssize_t n = send_data ? send(fd,p,bytes,MSG_NOSIGNAL) : recv(fd,p,bytes,0);
        if (n<0 && (errno==EAGAIN || errno==EINTR)) continue;
        // 提前 EOF 说明完整请求或回复没有交付。
        // 不能用零字节补齐缺失内容。
        if (n<=0) return n ? -errno : -EPIPE;
        p += n;
        bytes -= (size_t)n;
    }
    return 0;
}

// CCP1 的检测结果最多包含 32 个目标，关闭检测和设置 OSD 不带返回体。
// 先检查协议上限和调用方容量，再读取数据。
// 旧操作仍限三十二字节，只有完整区域配置使用独立的载荷预算。
// 异常操作码在接触设备之前拒绝。
static int cubee_device_request(struct cubee_capture *c, unsigned op, const void *in, size_t len,
                          void *out, size_t capacity, size_t *written)
{
    if (!c || !op || op>CUBEE_ZONE_OP || len>(op==CUBEE_ZONE_OP ? CUBEE_ZONE_LIMIT : 32) || (len && !in) || (capacity && !out)) return -EINVAL;
    if (written) *written=0;
    if (!cubee_capture_running(c)) return -ENODEV;
    int fd = cubee_local_connect(c->cfg.socket_path,".control");
    if (fd<0) return fd;
    // 首部其余保留位通过零初始化清空。
    // 长度是输入参数字节数，不含首部。
    uint8_t packet[12+CUBEE_ZONE_LIMIT] = {'C','C','P','1',(uint8_t)op};
    cubee_put32(packet+8,(uint32_t)len);
    if (len) memcpy(packet+12,in,len);
    int64_t end = cubee_clock_us(CLOCK_MONOTONIC)+3000000;
    int rc = cubee_local_io(fd,packet,12+len,true,end);
    if (!rc) rc = cubee_local_io(fd,packet,8,false,end);
    // 设备错误码为带符号的小端整数。
    // 有错误时不得将剩余数据当作正常输出。
    if (!rc) rc = (int32_t)cubee_get32(packet);
    if (!rc) {
        // 通用上限由设备快照决定。
        // 检测、停止和显示控制的返回体具有更小的协议限制。
        size_t n = cubee_get32(packet+4);
        if (n>capacity || n>CUBEE_VIDEO_LIMIT || (op==4 && n>332) || (op>=5 && n))
            rc = -EMSGSIZE;
        else rc = cubee_local_io(fd,out,n,false,end);
        if (!rc && written) *written=n;
    }
    if (close(fd) && !rc) rc = -errno;
    return rc;
}

// CCP1 的检测和停止必须串行，防止停止之后仍有较早排队的采样重新装载模型。
// 其它操作不会占用检测锁，继续使用独立的连接与超时。
enum { CUBEE_SAMPLE_DETECTOR = 4, CUBEE_STOP_DETECTOR = 5 };

int cubee_capture_control(struct cubee_capture *c, unsigned op, const void *in, size_t len,
                          void *out, size_t capacity, size_t *written)
{
    if (!c || (op!=CUBEE_SAMPLE_DETECTOR && op!=CUBEE_STOP_DETECTOR))
        return cubee_device_request(c,op,in,len,out,capacity,written);
    if (written) *written=0;
    // 检测线程连续取帧，不能让它在刚归还上一帧后再次抢在预留操作之前。
    // 停止命令仍须经过互斥锁，保证录像线程能够完成自己的清理。
    bool sample=op==CUBEE_SAMPLE_DETECTOR;
    if (sample && atomic_load(&c->detection_held)) return -EBUSY;
    pthread_mutex_lock(&c->detection_lock);
    // 在等待锁的过程中，观看者也可能已经要求预留。进锁后再确认一次。
    int rc=sample && atomic_load(&c->detection_held) ? -EBUSY :
           cubee_device_request(c,op,in,len,out,capacity,written);
    pthread_mutex_unlock(&c->detection_lock);
    return rc;
}

// 隐私变更要求所有引用已归还，防止旧编码器发送已排队的画面。
// 仅有直播引用时，侦测修改通过串行控制端点生效，不影响直播取流。
// 未启动时保存内存快照，由第一份租约在公开视频端点前验证硬件。
int cubee_capture_zones(struct cubee_capture *c, const struct cubee_zones *z)
{
    uint8_t data[CUBEE_ZONE_LIMIT];
    size_t size = cubee_zones_encode(z,data);
    if (!c || !size) return -EINVAL;
    pthread_mutex_lock(&c->operation);
    int rc = 0;
    if (c->owners && (c->owners!=CUBEE_VIEWER || !cubee_privacy_equal(&c->zones,z))) rc = -EBUSY;
    else if (c->owners) rc = cubee_device_request(c,CUBEE_ZONE_OP,data,size,NULL,0,NULL);
    if (!rc) c->zones = *z;
    pthread_mutex_unlock(&c->operation);
    return rc;
}

// 观看槽独占此状态，换副路档位不必反复装卸模型。
// 必须确认停止后才能启动额外编码器。失败保留原设置，交给切档流程回退。
int cubee_capture_hold_detection(struct cubee_capture *c, bool hold)
{
    if (!c) return -EINVAL;
    // 只有当前观看线程可变更预留。无须暂停的档位不应等待采样或推理结束。
    // 恢复时仅放行后续采样，模型是否需要重新装载仍由录像策略决定。
    bool previous=atomic_exchange(&c->detection_held,hold);
    if (!hold || previous) return 0;
    // 先阻止新采样，再等待已在硬件内执行的那一次完成。
    // 停止失败必须还原采样资格，不能把预留失败当成用户关闭了检测。
    pthread_mutex_lock(&c->detection_lock);
    int rc=cubee_device_request(c,CUBEE_STOP_DETECTOR,NULL,0,NULL,0,NULL);
    if (rc) atomic_store(&c->detection_held,false);
    pthread_mutex_unlock(&c->detection_lock);
    return rc;
}

// 截图首八字节为采集 PTS，禁止将其作为图像上传。
// 成功后转移缓冲区所有权；错误不暴露任何部分读取的数据。
// 单次分配完全由本地预算决定。
// 不会按对端宣称的图像大小直接分配。
int cubee_capture_snapshot(struct cubee_capture *c, uint64_t *pts, uint8_t **jpeg, size_t *size)
{
    if (!pts || !jpeg || !size) return -EINVAL;
    uint8_t *data = malloc(CUBEE_VIDEO_LIMIT);
    if (!data) return -ENOMEM;
    size_t n;
    int rc = cubee_capture_control(c,2,NULL,0,data,CUBEE_VIDEO_LIMIT,&n);
    // 先保证时间戳和 JPEG 两端标记都有足够空间。
    // 这里不进行图像解码。
    if (!rc && (n<12 || data[8]!=0xff || data[9]!=0xd8 || data[n-2]!=0xff ||
                data[n-1]!=0xd9 || !(cubee_get32(data)|cubee_get32(data+4)))) rc=-EPROTO;
    if (rc) {
        free(data);
        return rc;
    }
    *pts = cubee_get32(data) | (uint64_t)cubee_get32(data+4)<<32;
    // 复用同一分配以限制内存峰值。
    // 前后区域重叠时需要使用 memmove。
    memmove(data,data+8,n-8);
    *size = n-8;
    *jpeg = data;
    return 0;
}
