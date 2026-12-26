// 独立音频 socket 只承载本地控制和带代际的标准 Opus，不改视频边界。
// 服务线程独占硬件状态；采集回调只做有界发送，不能取得平台凭据。
#define _POSIX_C_SOURCE 200809L
#include "cubee_audio.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

// cubee_audio_service 的连接关闭与硬件释放仅在服务线程发生。
// 输出互斥锁保护整帧；failed 通知服务线程回收，避免描述符复用竞态。
// 唯一服务线程处理输入和驱动调用。
// 采集线程不能关闭或复用客户端描述符。
// 输出锁覆盖完整头和载荷。
// 停止标志使用 C11 原子语义。
// 连接错误由服务线程统一回收。
// 输入缓冲固定一次堆分配。
// 没有按请求增加的线程或队列。
// 进程只拥有自己成功绑定的路径。
struct cubee_audio_service {
    // output 保护整条状态或媒体帧，不保护 SDK 对象的长期所有权。
    // 控制线程和采集回调都可能发送，但不能交错写入头部与载荷。
    pthread_mutex_t output;
    pthread_t thread;
    // stopping 收口整个服务，failed 只通知当前连接需要释放。
    // 回调只发布失败标记，不能关闭可能被新客户端复用的描述符。
    atomic_int stopping, failed;
    // listener 属于整个服务；client 只在唯一服务线程内更换。
    // 连接失效须先停止采音并等待回调退出，再允许下一连接接管。
    int listener, client;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    struct cubee_audio_device *device;
    // 最大输入在堆上固定一次分配，避免 musl 小线程栈叠加 Opus 解码栈。
    unsigned char packet[CUBEE_AUDIO_PACKET_MAX + 4];
    // 下标零保留查询，后三项分别是听音、对讲和 AAC 录音。
    // 三个方向可以独立停止，旧方向清理不能影响另一方向的新请求。
    // 代际与实际 enabled 分开保存，停止也必须推进代际防止迟到包。
    uint32_t generations[4];
    // enabled 只表示已经确认的方向资格。
    // 空闲端点因此不需要周期检查采集故障。
    // 失败清理期间保留保守的唤醒检查。
    int enabled[4];
};

// 小端工具逐字段编码，不直接拷贝结构体 ABI。
// cubee_audio_get32 不依赖 CPU 对齐或主机端序。
// 每个字节先提升为无符号再移位。
// 它只在上层已验证长度的缓冲中使用。
// 控制长度不通过 C 结构体大小推导。
static uint32_t cubee_audio_get32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
// cubee_audio_put32 固定输出四字节。
// 负错误码以相同位模式跨进程传递。
// 接收端按有符号三十二位解释。
static void cubee_audio_put32(unsigned char *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) {
        p[i] = (unsigned char)(v >> (8 * i));
    }
}
// cubee_audio_put64 用于本地微秒时间字段。
// 它不参与平台 Unix 秒编码。
// 全部保留字段由调用者零初始化。
static void cubee_audio_put64(unsigned char *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++) {
        p[i] = (unsigned char)(v >> (8 * i));
    }
}
// 单调时钟只用于本地等待预算，不作为 MQTT/控制的 Unix 时间。
// cubee_audio_ms 只度量等待预算。
// NTP 校时不会延长一次本地等待。
// 失败返回负值供调用路径收口。
// 网络恢复不刷新原截止时间。
static int64_t cubee_audio_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) {
        return -1;
    }
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
// 一次完整头和载荷共享截止时间；遇到半帧失败就终止该连接。
// cubee_audio_io 必须在唯一读取或输出串行锁下使用。
// 调用者指定整帧共用截止时间。
// 正数短读写只推进实际字节。
// 零返回视为连接终止。
// EINTR 重新检查停止标志。
// 不可恢复错误立即返回。
// EAGAIN 才进入有限 poll。
// 没有零进度忙等。
// 停止时不继续补发旧帧。
static int cubee_audio_io(struct cubee_audio_service *s, unsigned char *p, size_t size, int writing,
                          int64_t until)
{
    while (size && !atomic_load(&s->stopping)) {
        ssize_t count = writing ? send(s->client, p, size, MSG_DONTWAIT | MSG_NOSIGNAL)
                                : recv(s->client, p, size, MSG_DONTWAIT);
        if (count > 0) {
            p += count;
            size -= (size_t)count;
            continue;
        }
        if (!count) {
            return -EPIPE;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return -errno;
        }
        int64_t left = until - cubee_audio_ms();
        if (left <= 0) {
            return -ETIMEDOUT;
        }
        struct pollfd fd = {s->client, writing ? POLLOUT : POLLIN, 0};
        int rc = poll(&fd, 1, (int)left);
        if (rc < 0 && errno != EINTR) {
            return -errno;
        }
    }
    return size ? -ECANCELED : 0;
}
// cubee_audio_output 同步借用采集回调的数据，在八十毫秒内完成整帧。
// 回调不关闭描述符或停止硬件；任何错误交给服务线程统一回收。
// cubee_audio_output 只借用本轮生产载荷。
// 最多发送一个完整标准包加代际标签。
// 头部全部按固定偏移编码。
// 不使用 struct memcpy。
// 音频扩展没有视频尺寸或关键帧标志。
// 头和体共用八十毫秒预算。
// 发送失败标记连接失效。
// SDK 缓冲仍由生产者原路径释放。
// 回调不执行平台请求或磁盘写入。
static int cubee_audio_output(const struct cubee_frame *frame, void *user)
{
    struct cubee_audio_service *s = user;
    if (!frame || frame->payload_size > CUBEE_AUDIO_PACKET_MAX + 4) {
        return -EINVAL;
    }
    int rc = pthread_mutex_lock(&s->output);
    if (rc) {
        return -rc;
    }
    int result = -EPIPE;
    if (s->client >= 0 && !atomic_load(&s->failed)) {
        unsigned char h[CUBEE_FRAME_HEADER_SIZE] = {0};
        memcpy(h, "CIPC", 4);
        h[4] = CUBEE_FRAME_VERSION;
        h[5] = frame->kind;
        cubee_audio_put64(h + 8, frame->timestamp_us);
        cubee_audio_put32(h + 16, frame->duration_us);
        cubee_audio_put32(h + 20, (uint32_t)frame->payload_size);
        int64_t until = cubee_audio_ms() + 80;
        result = cubee_audio_io(s, h, sizeof(h), 1, until);
        if (!result) {
            result =
                cubee_audio_io(s, (unsigned char *)frame->payload, frame->payload_size, 1, until);
        }
        if (result) {
            atomic_store(&s->failed, 1);
        }
    }
    rc = pthread_mutex_unlock(&s->output);
    return result ? result : -rc;
}
// 状态回复包含请求身份、实际代际与能力；没有音频执行器时能力为零。
// 错误仅发送数值，不泄露音频内容或设备密钥。
// cubee_audio_status 的固定体长为十六字节。
// request 非零才是命令完成回复。
// 异步事件的 request 保持零。
// 事件必须携带原生产代际。
// 能力位不表示声学验收结果。
// AEC 由真实后端在采集启动时强制启用，能力查询本身不触碰硬件。
// 这里不能传播 Token 或原始媒体。
// 错误只发送稳定数值。
static int cubee_audio_status(struct cubee_audio_service *s, uint32_t request, uint32_t generation,
                              unsigned op, int enabled, unsigned event, int code)
{
    unsigned char p[CUBEE_AUDIO_STATUS_BYTES] = {0};
    cubee_audio_put32(p, request);
    cubee_audio_put32(p + 4, generation);
    p[8] = (unsigned char)op;
    p[9] = (unsigned char)enabled;
    // 低四位依次表示 listen、talk、full-duplex 和 recording。
    // 占位执行器没有 device，必须返回零能力，不能提供模拟采集结果。
    // 第 4 位独立表示支持硬件 AEC，不表示此时正在采音或播放。
    p[10] = s->device ? 31 : 0;
    p[11] = (unsigned char)event;
    cubee_audio_put32(p + 12, (uint32_t)code);
    struct cubee_frame f = {.kind = CUBEE_AUDIO_STATUS, .payload = p, .payload_size = sizeof(p)};
    return cubee_audio_output(&f, s);
}
// 先严格校验固定头与控制长度，再触发 SDK；未知扩展不静默成功。
// DOWN 载荷首四字节是代际，后续是一个完整 Opus 包。
// cubee_audio_message 是唯一的 socket 输入解析入口。
// 一条流消息不能与下一条混合。
// 长度验证早于载荷读取。
// 半头超时会结束连接。
// 控制与下行音频分别核对类型。
// 控制体必须恰好十二字节。
// 下行必须包含四字节代际和完整 Opus。
// 单包最大时长是一百二十毫秒。
// 未知保留位不是可忽略参数。
// 收到字节不等于硬件已准备。
static int cubee_audio_message(struct cubee_audio_service *s)
{
    unsigned char h[CUBEE_FRAME_HEADER_SIZE], *p = s->packet;
    int64_t until = cubee_audio_ms() + 200;
    int result = cubee_audio_io(s, h, sizeof(h), 0, until);
    if (result) {
        return result;
    }
    if (memcmp(h, "CIPC", 4) || h[4] != 1 || h[6] || h[7] || cubee_audio_get32(h + 24) ||
        cubee_audio_get32(h + 28)) {
        return -EINVAL;
    }
    // 长度上界固定，不从远端动态扩张。
    // 报头维度对音频必须为零。
    // 控制时间字段同样必须为零。
    // 拒绝后不继续沿用旧帧边界。
    // 不把任意 socket 块当成一帧。
    uint32_t size = cubee_audio_get32(h + 20), duration = cubee_audio_get32(h + 16);
    if (size > CUBEE_AUDIO_PACKET_MAX + 4 ||
        (h[5] != CUBEE_AUDIO_CONTROL && h[5] != CUBEE_AUDIO_DOWN)) {
        return -EINVAL;
    }
    if ((h[5] == CUBEE_AUDIO_CONTROL &&
         (size != 12 || duration || cubee_audio_get32(h + 8) || cubee_audio_get32(h + 12))) ||
        (h[5] == CUBEE_AUDIO_DOWN && (size < 5 || duration < 2500 || duration > 120000))) {
        return -EINVAL;
    }
    result = cubee_audio_io(s, p, size, 0, until);
    if (result) {
        return result;
    }
    // 控制执行只发生在这个服务线程。
    // 方向与布尔值在调用 SDK 前验证。
    // 能力发现不触碰设备。
    // 开启失败不能返回 enabled=true。
    // 停止失败保留真实错误码。
    // 代际记录供连接收口诊断。
    // 全局平台授权仍由 Go 层负责。
    if (h[5] == CUBEE_AUDIO_CONTROL) {
        uint32_t request = cubee_audio_get32(p), generation = cubee_audio_get32(p + 4);
        unsigned op = p[8];
        int enabled = p[9];
        if (!request || op > 3 || enabled > 1 || p[10] || p[11] ||
            (op == 0 && (enabled || generation))) {
            return -EINVAL;
        }
        if (op) {
            result = cubee_audio_device_set(s->device, op, enabled, generation);
            if(!result){s->enabled[op]=enabled;}
            if (generation > s->generations[op]) {
                s->generations[op] = generation;
            }
        }
        return cubee_audio_status(s, request, generation, op, enabled && !result, 0, result);
    }
    // 下行数据先剥除本地代际标签。
    // 传给解码器的只剩标准 Opus。
    // 旧代际由设备层静默丢弃。
    // 解码或 AO 失败只关闭本次对讲。
    // 不会改播另一房间轨道。
    // 首写事件只由实际 AO 成功返回。
    uint32_t generation = cubee_audio_get32(p);
    result = cubee_audio_device_play(s->device, generation, p + 4, size - 4, duration);
    if (result < 0) {
        // 解码和 AO 故障只关闭本代际对讲，不伤害同时进行的听音。
        (void)cubee_audio_device_set(s->device, CUBEE_AUDIO_TALK, 0, generation);
        return cubee_audio_status(s, 0, generation, CUBEE_AUDIO_TALK, 0, CUBEE_AUDIO_EVENT_ERROR,
                                  result);
    }
    if (result > 0) {
        return cubee_audio_status(s, 0, generation, CUBEE_AUDIO_TALK, 1, CUBEE_AUDIO_EVENT_PLAYING,
                                  0);
    }
    return 0;
}
// 每次连接结束先释放 AI/AO，再允许下一客户端建立新代际空间。
// 不保留旧 Opus、部分 PCM 或新观看不应继承的硬件意图。
// cubee_audio_disconnect 先等待采集线程退出。
// 回调结束后才关闭连接描述符。
// 描述符关闭不能与生产者发送并发复用。
// 成功销毁才清空设备引用。
// 清理失败禁止新连接继续接管。
// 本次代际空间在断开后结束。
// 部分 PCM 不跨连接保存。
static int cubee_audio_disconnect(struct cubee_audio_service *s)
{
    int result = cubee_audio_device_destroy(s->device);
    if (!result) {
        s->device = NULL;
    }
    int rc = pthread_mutex_lock(&s->output);
    if (!rc) {
        if (s->client >= 0 && close(s->client)) {
            perror("audio client close");
        }
        s->client = -1;
        (void)pthread_mutex_unlock(&s->output);
    }
    memset(s->generations, 0, sizeof(s->generations));
    memset(s->enabled,0,sizeof(s->enabled));
    return result;
}
// 固定服务线程负责控制与解码；采集线程由设备层按需创建并有界退出。
// 空闲阻塞等待，不采集、不录音，也不预先分配 SDK 音频通道。
// cubee_audio_run 是固定后台线程。
// 空闲阻塞等待，只有采播活跃时才定期检查故障。
// 没有控制请求就不取得 AI/AO。
// 连接活跃时合并检查采集故障。
// 故障事件带原代际发给 Go。
// EOF 与损坏消息进入相同清理路径。
// 新连接不继承上次硬件意图。
// 进程退出先收口唯一客户端。
static void *cubee_audio_run(void *user)
{
    struct cubee_audio_service *s = user;
    while (!atomic_load(&s->stopping)) {
        struct pollfd fd = {s->client >= 0 ? s->client : s->listener, POLLIN, 0};
        // 没有采播工作时阻塞等待控制；活跃时才检查采集原子故障。
        int timeout=s->client>=0 && (s->enabled[1]||s->enabled[2]||s->enabled[3])?100:-1;
        int rc = poll(&fd, 1, timeout);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (s->client >= 0) {
            uint32_t generation = 0;
            unsigned direction = CUBEE_AUDIO_MIC;
            int fault = cubee_audio_device_fault(s->device, &direction, &generation);
            if (fault && direction == CUBEE_AUDIO_RECORD) {
                // 采样时钟断裂已由设备层收回本代录音，听音和播放沿用各自的许可。
                s->enabled[CUBEE_AUDIO_RECORD] = 0;
                (void)cubee_audio_status(s, 0, generation, direction, 0, CUBEE_AUDIO_EVENT_ERROR, fault);
            } else if (fault) {
                s->enabled[CUBEE_AUDIO_MIC]=0;
                if (s->enabled[CUBEE_AUDIO_RECORD]) {
                    s->enabled[CUBEE_AUDIO_RECORD]=0;
                    (void)cubee_audio_status(s,0,s->generations[CUBEE_AUDIO_RECORD],CUBEE_AUDIO_RECORD,0,CUBEE_AUDIO_EVENT_ERROR,fault);
                }
                (void)cubee_audio_status(s, 0, generation, CUBEE_AUDIO_MIC, 0,
                                         CUBEE_AUDIO_EVENT_ERROR, fault);
            }
            if (atomic_load(&s->failed) ||
                (rc > 0 && (!(fd.revents & POLLIN) || cubee_audio_message(s)))) {
                if (cubee_audio_disconnect(s)) {
                    break;
                }
            }
        } else if (rc > 0 && (fd.revents & POLLIN)) {
            int client = accept(s->listener, NULL, NULL);
            if (client < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (fcntl(client, F_SETFD, FD_CLOEXEC) < 0) {
                close(client);
                continue;
            }
            int locked=pthread_mutex_lock(&s->output);
            if(locked){close(client);break;}
            s->client = client;
            (void)pthread_mutex_unlock(&s->output);
            atomic_store(&s->failed, 0);
            s->device = cubee_audio_device_create(cubee_audio_output, s);
        }
    }
    (void)cubee_audio_disconnect(s);
    return NULL;
}
// open 只绑定本地端点，已有路径不删除；成功后才取得 unlink 责任。
// 路径权限由创建时 umask 限定；父目录沿用主媒体私有运行目录。
// cubee_audio_service_open 要求绝对路径。
// 音频路径在现有视频路径后加后缀。
// 长度上限遵守 sockaddr_un。
// 已有路径绝不预先删除。
// bind 成功后才取得 unlink 责任。
// 创建权限从一开始就是私有。
// 监听和客户端均不继承到子进程。
// 启动失败逆序释放已取得资源。
// 函数只创建端点，不启动音频硬件。
int cubee_audio_service_open(const char *video_path, struct cubee_audio_service **output)
{
    if (!video_path || !output || video_path[0] != '/') {
        return -EINVAL;
    }
    *output = NULL;
    struct cubee_audio_service *s = calloc(1, sizeof(*s));
    if (!s) {
        return -ENOMEM;
    }
    s->client = -1;
    s->listener = -1;
    if (snprintf(s->path, sizeof(s->path), "%s.audio", video_path) >= (int)sizeof(s->path)) {
        free(s);
        return -ENAMETOOLONG;
    }
    // 原子状态在线程启动前初始化。
    // 描述符默认值不能误指向标准输入。
    // 监听错误不取得路径删除权限。
    // 线程创建后才向调用方发布实例。
    // 外部调用不能看到半初始化服务。
    atomic_init(&s->stopping, 0);
    atomic_init(&s->failed, 0);
    int rc = pthread_mutex_init(&s->output, NULL);
    if (rc) {
        free(s);
        return -rc;
    }
    s->listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s->listener < 0) {
        rc = -errno;
        goto fail;
    }
    if (fcntl(s->listener, F_SETFD, FD_CLOEXEC) < 0) {
        rc = -errno;
        goto fail;
    }
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    memcpy(address.sun_path, s->path, strlen(s->path) + 1);
    mode_t old = umask(0077);
    rc = bind(s->listener, (struct sockaddr *)&address, sizeof(address));
    umask(old);
    if (rc) {
        rc = -errno;
        goto fail;
    }
    if (listen(s->listener, 1)) {
        rc = -errno;
        goto owned_fail;
    }
    rc = pthread_create(&s->thread, NULL, cubee_audio_run, s);
    if (rc) {
        rc = -rc;
        goto owned_fail;
    }
    *output = s;
    return 0;
owned_fail:
    if (unlink(s->path)) {
        perror("audio unlink");
    }
fail:
    if (s->listener >= 0) {
        close(s->listener);
    }
    (void)pthread_mutex_destroy(&s->output);
    free(s);
    return rc;
}
// close 等待正在执行的有限 SDK 调用和采集回调，先音频后视频回收。
// 使用 shutdown 唤醒阻塞 poll，不跨线程关闭或复用描述符。
// cubee_audio_service_close 通过原子标志请求退出。
// 没有跨线程强制关闭当前描述符。
// 退出唤醒和 SDK 超时约束 join 等待。
// 线程回收后再关闭监听。
// 只删除本实例拥有的 socket。
// 最后销毁输出锁和堆上下文。
// 清理错误输出阶段诊断。
// 这里不会重启板卡。
void cubee_audio_service_close(struct cubee_audio_service *s)
{
    if (!s) {
        return;
    }
    atomic_store(&s->stopping, 1);
    // shutdown 只唤醒等待，不跨线程 close，描述符仍由所属线程回收。
    (void)shutdown(s->listener,SHUT_RDWR);
    if(!pthread_mutex_lock(&s->output)){
        if(s->client>=0){(void)shutdown(s->client,SHUT_RDWR);}
        (void)pthread_mutex_unlock(&s->output);
    }
    // 先唤醒再 join，空闲连接也能停止。
    // join 完成后不再有采集回调访问实例。
    // 清理顺序不依赖网络恢复。
    // 线程失败不能当成正常销毁完成。
    // 后续视频收口不会提前释放共享锁。
    // 最终资源状态通过错误诊断保留。
    // 不把 IPC 关闭当成声学静音证明。
    if (pthread_join(s->thread, NULL)) {
        fprintf(stderr, "audio service join failed\n");
        return;
    }
    // 服务线程已退出，可再尝试回收尚未释放的硬件；失败只记录，不假报成功。
    if (s->device && cubee_audio_device_destroy(s->device)) {
        fprintf(stderr, "audio hardware cleanup incomplete\n");
    }
    if (close(s->listener)) {
        perror("audio listener close");
    }
    if (unlink(s->path)) {
        perror("audio unlink");
    }
    if (pthread_mutex_destroy(&s->output)) {
        fprintf(stderr, "audio mutex destroy failed\n");
    }
    free(s);
}