// 设备控制与视频码流使用不同的本地端点。
// 音频、属性和视频仍属于同一个媒体进程。
// 监听路径由已配置视频路径派生，不能由请求任意指定。
// bind 期间收紧权限，已有路径冲突不会被自动删除。
// 只有当前实例成功 bind 的路径才归本实例清理。
// 服务线程数量固定为一，不按连接创建后台任务。
// 连接只处理一条请求，异常半包不会污染下一连接。
// 协议魔数和操作范围必须在 SDK 调用之前验证。
// 输入长度最多三十二字节，不能触发无界读取。
// 响应内存固定为五百一十二 KiB。
// 传输使用显式小端整数，不复制本机结构体布局。
// 短读和短写共用绝对单调截止时间。
// 墙钟校准不会延长网络字节传输的等待。
// 没有后端函数时返回 ENOSYS，不能静默成功。
// SDK 错误响应不携带未初始化输出。
// 客户端提前断开只结束本次请求，不伪造执行完成。
// SDK 自身另有限时取帧，不在这里向硬件回调等待。
// 关闭先设置停止标记，再等待线程归还所有借用。
// 线程退出之后才允许外层销毁视频系统。
// socket 和输出缓存都只释放一次。
// 有界本地请求/响应服务；不在采集回调执行属性或抓图。
// 每次连接只允许一条请求，处理后关闭，防止半包污染下一次边界。
// 模式请求与时间文本均为本地控制数据，视频内容仍只走原完整 AU 端点。
// 成功响应代表该次 SDK 操作完成，与 MQTT ACCEPTED/PUBACK 不是同一阶段。
// 应用必须保持 主控和媒体服务的操作编号配套，未知操作失败时不自动降级成仅时间。
// 网络发布、磁盘保存和业务重试都在服务线程之外，不延长 SDK 借用时间。
// 退出会等待本线程结束，之后后端才能解绑并销毁两个 OSD Region。
// 本服务从不接受外部 logo URL、字体路径或任意 Region 句柄。
// 每次连接最多执行一条请求，客户端不能用长连接串行堆积未确认模式切换。
// 控制流与视频帧分发没有共享的发送缓冲，慢客户端不会占住完整 AU。
// 输入字段只用于协议验证和模式执行，不派生文件路径或日志文件名。
// 本地请求失败后调用者自行判断是否回滚，不在这里无限重试 SDK。
// 控制线程不发布 MQTT，避免把硬件执行时长和网络确认时长互相叠加。
#define _POSIX_C_SOURCE 200809L
#include "cubee_device_control.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

// 启动快照通过独立 Unix socketpair 传递，父进程先写后 fork，永不等待外部连接。
// 精确核对数据包总长，拒绝短包、保留位和额外字节。解析失败时不打开摄像头。
// 后续更新走 .control，禁止在旧媒体进程上直接替换已经生效的隐私遮挡。
int cubee_device_initial_zones(int fd, struct cubee_zones *out)
{
    unsigned char packet[12+CUBEE_ZONE_LIMIT+1];
    ssize_t n = recv(fd,packet,sizeof(packet),MSG_DONTWAIT);
    if (n < 0) return -errno;
    if (n < 12 || memcmp(packet,"CCP1",4) || packet[4] != CUBEE_ZONE_OP ||
        packet[5] || packet[6] || packet[7] || packet[10] || packet[11] ||
        n-12 != packet[8]+256*packet[9]) return -EPROTO;
    return cubee_zones_decode(out,packet+12,(size_t)n-12);
}

// 服务只拥有自己 bind 的路径，绝不删除别的实例留下的对象。
struct cubee_device_service {
    // listener 仅由服务对象持有，close 在工作者 join 之后执行。
    // 接受的客户端描述符单独归本轮循环，不借给后台任务。
    int listener;
    // path 是 bind 成功后才取得的清理责任。
    // bind 失败时绝不能 unlink 同名端点，因为它可能属于另一个进程。
    char path[108];
    // thread 只创建一次，业务连接不会引起线程数量增长。
    // 后端必须在线程退出之后销毁，避免 SDK 状态悬空。
    pthread_t thread;
    // stopping 只表达退出意图，真正完成由 pthread_join 确认。
    // 当前请求的 SDK 借用尚未归还时，不能提前释放输出缓存。
    atomic_int stopping;
    // backend 是借用指针；所有权保留给媒体主程序。
    // 该借用覆盖整个服务线程寿命，不从远端请求替换函数表。
    struct cubee_media_backend *backend;
    // 响应缓存只有一份，抓图无法按请求数累积大块内存。
    unsigned char output[CUBEE_DEVICE_OUTPUT_MAX];
};

// 小端字段逐字节编解码，不发送有填充的本机结构体。
static uint32_t cubee_device_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
// cubee_device_put32 写入固定四字节小端结果，不依赖 ARM 原生对齐。
// 负错误码按同一三十二位位模式传输，Go 端再解释为有符号整数。
static void cubee_device_put32(unsigned char *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) {
        p[i] = (unsigned char)(v >> (8 * i));
    }
}

// 所有短读/短写共用同一个绝对单调截止时间。
static int64_t cubee_device_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) {
        return -1;
    }
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// 实际 SDK 调用有自己的超时；socket 等待不会刷新全请求期限。
static int cubee_device_io(int fd, unsigned char *p, size_t n, int writing, int64_t until)
{
    // 剩余长度只在成功读写后递减，EINTR 或 EAGAIN 不改变请求边界。
    // 输入与输出共享这套完整传输函数，零字节完成不代表对端成功执行。
    while (n) {
        // EINTR 与短传输都不能刷新截止时间，检查早于下一次系统调用。
        // 单调时钟不可读时明确失败，不能构造一个永远不会到期的等待。
        int64_t now = cubee_device_ms();
        if (now < 0) {
            return -EIO;
        }
        if (now >= until) {
            return -ETIMEDOUT;
        }
        ssize_t count =
            writing ? send(fd, p, n, MSG_DONTWAIT | MSG_NOSIGNAL) : recv(fd, p, n, MSG_DONTWAIT);
        // 内核成功字节数受 n 限制，更新指针不会越过本次调用的借用范围。
        // 后端还未取得输入指针，因此短读阶段不存在异步硬件借用。
        if (count > 0) {
            p += count;
            n -= (size_t)count;
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int64_t left = until - now;
            if (left <= 0) {
                return -ETIMEDOUT;
            }
            // poll 只等待当前连接的所需方向，不把视频 socket 或其他客户端加入。
            // 对端关闭或异常交给下一次系统调用确认，失败最终仍关闭本次请求。
            struct pollfd wait = {fd, writing ? POLLOUT : POLLIN, 0};
            int ready = poll(&wait, 1, (int)left);
            if (ready > 0 || (ready < 0 && errno == EINTR)) {
                continue;
            }
        }
        return -EPIPE;
    }
    return 0;
}

// 请求验证早于任何 SDK 操作；只接受已发布版本、操作和长度。
static void cubee_device_request(struct cubee_device_service *s, int fd)
{
    unsigned char header[12], input[CUBEE_ZONE_LIMIT], reply[8];
    // 收取头和体共用一秒预算，半包客户端不能分阶段延长占用。
    // SDK 执行和响应发送另设有界阶段，不把网络等待加入硬件借用期。
    int64_t input_start = cubee_device_ms();
    // 单调时钟失败必须停止，不用墙钟或无限期限代替。
    // OSD 秒级工作者会收到连接错误，不能误把请求排入队列当作已完成。
    if (input_start < 0) {
        return;
    }
    int64_t input_until = input_start + 1000;
    int result = cubee_device_io(fd, header, sizeof(header), 0, input_until);
    if (result) {
        return;
    }
    // CCP1 占前四字节，操作码位于字节四。
    // 三个保留字节必须为零，未知扩展不能被旧服务误读。
    // 字节八至十一是载荷长度，不是 C 结构体 sizeof。
    // 先检查长度再读取请求体，任何外部数字都不能决定栈数组大小。
    // 新 OSD 操作使用六号，旧 CLOCK/抓图/夜视/检测编号均保持兼容。
    // 操作是否合法与具体载荷是否正确分层检查，服务层不解析字体或日期。
    // 无效版本、保留位或长度立即关闭本连接，不尝试重新同步任意字节流。
    uint32_t n = cubee_device_u32(header + 8);
    if (memcmp(header, "CCP1", 4) || header[4] < 1 || header[4] > CUBEE_ZONE_OP || header[5] || header[6] ||
        header[7] || n > (header[4] == CUBEE_ZONE_OP ? sizeof(input) : CUBEE_DEVICE_INPUT_MAX)) {
        return;
    }
    // 只有区域命令放宽载荷。零长度旧命令仍可交给兼容后端处理。
    // 只有完整请求体收齐后才允许操作硬件，半包不能产生局部 Region 更新。
    // 这里继续使用头部阶段的绝对期限，不给每个字符重新增加一秒。
    if (n && cubee_device_io(fd, input, n, 0, input_until)) {
        return;
    }
    // written 在调用前清零，后端失败不得留下上一张图片的有效长度。
    // 固定 output 在服务对象中重用；发送完成前不会接纳下一次抓图。
    // 未配置 control 的占位后端明确返回 ENOSYS。
    // 抓图和 OSD 都在此独立线程执行，视频编码回调没有被借作工作线程。
    // OSD 本身成功不返回图像；抓图和检测继续使用已有有界输出区域。
    // 后端错误时本轮输出长度作废，避免泄露此前保留的 JPEG 或检测字节。
    // 本服务不保存模式意图，持久化及失败回滚归主控属性事务所有。
    size_t written = 0;
    result = s->backend->control ? s->backend->control(s->backend->context, header[4], input, n,
                                                       s->output, sizeof(s->output), &written)
                                 : -ENOSYS;
    if (written > sizeof(s->output)) {
        result = -EOVERFLOW;
    }
    if (result) {
        written = 0;
    }
    // 错误响应只发送状态，不发送上次结果或未经初始化的缓冲。
    // 成功响应的长度也需要和固定容量相符，后端越界不能扩展线协议。
    // reply 的两个整数分别为结果码与实际输出字节数。
    cubee_device_put32(reply, (uint32_t)result);
    cubee_device_put32(reply + 4, (uint32_t)written);
    int64_t until = cubee_device_ms() + 1000;
    if (cubee_device_io(fd, reply, sizeof(reply), 1, until)) {
        return;
    }
    if (written) {
        (void)cubee_device_io(fd, s->output, written, 1, until);
    }
}

// 线程数量固定为一，退出按百毫秒轮询检查，不积累请求工作者。
static void *cubee_device_loop(void *opaque)
{
    // 控制服务对象在调用者生命周期内独占，不按每个 OSD 更新创建线程。
    // 所有请求以同一后端上下文执行，不能同时占用第二套 MPP Region。
    struct cubee_device_service *s = opaque;
    while (!atomic_load(&s->stopping)) {
        struct pollfd wait = {s->listener, POLLIN, 0};
        int ready = poll(&wait, 1, 100);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready < 0) {
            break;
        }
        if (ready > 0 && (wait.revents & POLLIN)) {
            int fd = accept(s->listener, NULL, NULL);
            if (fd < 0) {
                continue;
            }
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) == 0) {
                cubee_device_request(s, fd);
            }
            (void)close(fd);
        }
    }
    return NULL;
}

// 路径由已验证视频端点派生，权限从 bind 起即收紧。
int cubee_device_service_open(const char *path, struct cubee_media_backend *backend,
                              struct cubee_device_service **out)
{
    if (!path || path[0] != '/' || strlen(path) + 8 >= 108 || !backend || !out) {
        return -EINVAL;
    }
    struct cubee_device_service *s = calloc(1, sizeof(*s));
    if (!s) {
        return -ENOMEM;
    }
    s->listener = -1;
    s->backend = backend;
    memcpy(s->path, path, strlen(path));
    strcat(s->path, ".control");
    struct sockaddr_un address = {0};
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, s->path, strlen(s->path) + 1);
    s->listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s->listener < 0) {
        free(s);
        return -errno;
    }
    if (fcntl(s->listener, F_SETFD, FD_CLOEXEC)) {
        close(s->listener);
        free(s);
        return -errno;
    }
    // 监听端点继承父目录隔离，并在创建时直接限制为私有权限。
    // 不采用先公开 bind 再 chmod 的顺序，避免中间可连接窗口。
    // umask 在 bind 后立即恢复；后续文件创建仍遵循原进程策略。
    // listen 或线程创建失败时只清理本次已经 bind 成功的路径。
    mode_t old = umask(0077);
    int result = bind(s->listener, (struct sockaddr *)&address, sizeof(address));
    umask(old);
    if (result) {
        close(s->listener);
        free(s);
        return -errno;
    }
    // 检测、封面、时钟水印与属性刷新可能同时连接。单槽积压会让检测在
    // 非阻塞 connect 时取得 EAGAIN，进而错误地卸载模型并退避五秒。
    // 四个等待位置只保留本地连接。仍由一个线程串行操作硬件和复用输出区。
    if (listen(s->listener, 4)) {
        result = -errno;
        goto fail;
    }
    atomic_init(&s->stopping, 0);
    result = pthread_create(&s->thread, NULL, cubee_device_loop, s);
    if (result) {
        result = -result;
        goto fail;
    }
    *out = s;
    return 0;
fail:
    (void)close(s->listener);
    (void)unlink(s->path);
    free(s);
    return result;
}

// 先 join，再释放后端借用和缓存；视频系统由外层之后销毁。
void cubee_device_service_close(struct cubee_device_service *s)
{
    if (!s) {
        return;
    }
    atomic_store(&s->stopping, 1);
    (void)pthread_join(s->thread, NULL);
    (void)close(s->listener);
    (void)unlink(s->path);
    free(s);
}
