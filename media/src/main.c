// 本地媒体服务独占一个后端和一个 Unix 流客户端。
// 采集回调序列化帧头与完整载荷，控制循环接收无载荷 IDR 请求。
// 单帧发送最多等待 80 毫秒，失败即断开客户端而不积累延迟。
#define _POSIX_C_SOURCE 200809L
#include "cubee_playback_audio.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "cubee_media.h"
#include "cubee_audio.h"
#include "cubee_device_control.h"

// 信号处理器只写可安全访问的停止标志，不执行锁或资源回收。
static volatile sig_atomic_t cubee_stopping;
// cubee_runtime 在主循环与采集回调之间共享客户端和统计。
// mutex 覆盖客户端更换及整帧发送，避免帧头与载荷交错。
struct cubee_runtime {
    // mutex 保护 client 以及回调累计计数。
    pthread_mutex_t mutex;
    // client 为当前唯一连接，-1 表示没有消费者。
    int client;
    // probe 模式只统计真实采集，不建立 Unix 监听。
    int probe;
    // 统计只记录数量，退出前先停止采集线程再读取汇总。
    unsigned long frames, keys, bytes;
};
// cubee_signal 只请求主循环有序退出。
// 最终停止、关闭与 unlink 由正常上下文中的 cleanup 执行。
static void cubee_signal(int signal_number) { (void)signal_number; cubee_stopping = 1; }
// cubee_now_ms 读取单调毫秒，用于发送和诊断超时。
// 不受 NTP 校时或墙上时间变化影响，失败返回负值。
static int64_t cubee_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) { return -1; }
    return (int64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000;
}
// cubee_put16 显式写入 16 位小端整数。
// 调用者保证目标至少有两字节空间。
static void cubee_put16(unsigned char *p, uint16_t value) { p[0]=(unsigned char)value; p[1]=(unsigned char)(value>>8); }
// cubee_put32 显式写入 32 位小端整数。
// 逐字节编码避免对齐及主机字节序影响线协议。
static void cubee_put32(unsigned char *p, uint32_t value) { for (unsigned i=0;i<4;i++) { p[i]=(unsigned char)(value>>(i*8)); } }
// cubee_put64 显式写入 64 位小端采集时间。
// 不通过 memcpy 发送带填充的本机结构体。
static void cubee_put64(unsigned char *p, uint64_t value) { for (unsigned i=0;i<8;i++) { p[i]=(unsigned char)(value>>(i*8)); } }
// cubee_send 在同一绝对截止时间内处理完整发送和短写。
// 使用非阻塞 send 与 poll，不因消费者变慢无限等待。
// 处理 EINTR，禁止 SIGPIPE 终止进程，超时或断开显式返回错误。
static int cubee_send(int fd, const unsigned char *data, size_t size, int64_t deadline)
{
    // 停止信号打断剩余发送。
    // 未送完明确失败，不假报完整交付。
    while (size && !cubee_stopping) {
        ssize_t n = send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) { data += n; size -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) { continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // 所有重试都扣同一剩余期限。
            // EAGAIN 不能重置整帧等待预算。
            int64_t left = deadline-cubee_now_ms();
            if (left <= 0) { return -ETIMEDOUT; }
            struct pollfd wait = {fd, POLLOUT, 0};
            int ready = poll(&wait, 1, (int)left);
            if (ready > 0 && (wait.revents & POLLOUT)) { continue; }
            if (ready < 0 && errno == EINTR) { continue; }
            // 超时与主动断开分别诊断，避免把切档释放旧连接当成发送超时。
            if (ready == 0) { return -ETIMEDOUT; }
        }
        return -EPIPE;
    }
    return size ? -EPIPE : 0;
}
// 主路包含较大的 1440p IDR；给主控入房期间的短时调度阻塞留出写入窗口。
// 副路优先保持低延时。两个期限均覆盖完整帧，不随短写次数增长。
enum { CUBEE_PRIMARY_WRITE_MS = 500, CUBEE_LIVE_WRITE_MS = 80 };

// cubee_send_frame 复用原有 CIPC 头，两个本地 socket 各有一个写入者。
// 调用方独占 socket 写方向，主路和副路各有独立的背压预算。
// 沿用 v1 头的偏移和字段类型，进程内结构体不能直接发送。
// 采集 timestamp_us 由媒体生产者提供，与 WebRTC 控制使用的墙钟独立。
static int cubee_send_frame(int fd, const struct cubee_frame *frame, int write_ms)
{
    // 零初始化保留字段，以便旧版主控 拒绝不兼容的线格式。
    unsigned char header[CUBEE_FRAME_HEADER_SIZE] = {0};
    memcpy(header, "CIPC", 4);
    header[4] = CUBEE_FRAME_VERSION;
    header[5] = frame->kind;
    cubee_put16(header + 6, frame->flags);
    cubee_put64(header + 8, frame->timestamp_us);
    cubee_put32(header + 16, frame->duration_us);
    cubee_put32(header + 20, (uint32_t)frame->payload_size);
    cubee_put16(header + 24, frame->width);
    cubee_put16(header + 26, frame->height);
    // 头和载荷使用同一个期限，半帧错误后调用方关闭连接。
    // 同一帧的两个 send 都扣短写预算，不能在慢客户端上多等一轮。
    int64_t deadline = cubee_now_ms() + write_ms;
    // 帧头和载荷全部写入才算此次本地交付成功。
    int result = cubee_send(fd, header, sizeof(header), deadline);
    return result ? result : cubee_send(fd, frame->payload, frame->payload_size, deadline);
}

// cubee_live_socket 的线程串行服务副路；旧连接释放完 VENC 才接受下一个档位。
// 线程从主服务借用已初始化的后端接口。
// stopping 在 main 和副路线程间同步，正常退出必须先 join。
// listener 开始提供服务后由 main 持有，接受后的连接归副路线程。
struct cubee_live_socket {
    struct cubee_media_backend *backend;
    atomic_bool stopping;
    pthread_t thread;
    struct sockaddr_un address;
    int listener;
};

// cubee_live_serve 首字节低位为档位，最高位选择 H.265。后续字节 0 请求 IDR。
// EOF、非法命令和慢读者仅关闭直播副路，不经过主录像 socket。
// 在有效档位出现前不申请任何 SDK 或 VB 资源。
// 1、2 为标准档 H.264 本连接的中继和原始预算，不能切换规格或编码。
// 收流连接的关闭结束本次编码所有权。
static void cubee_live_serve(struct cubee_live_socket *live, int fd)
{
    struct pollfd wait = {fd, POLLIN, 0};
    // 首字节是受隔离的本地选择，由主控将已授权设备命令映射成固定枚举。
    unsigned char mode;
    if (poll(&wait, 1, 200) <= 0 || recv(fd, &mode, 1, MSG_DONTWAIT) != 1) return;
    enum cubee_live_quality quality = mode & 0x7f;
    if (quality < CUBEE_LIVE_ECONOMY || quality > CUBEE_LIVE_UHD) return;
    enum cubee_frame_kind kind = (mode & 0x80) ? CUBEE_FRAME_H265 : CUBEE_FRAME_H264;
    // 仅真实后端提供此接口，失败时关闭连接由主控决定回滚。
    struct cubee_live_stream stream = {0};
    if (live->backend->open_live(live->backend->context, quality, kind, &stream)) return;
    // 副路 IDR 提示的节流独立于主录像 PLI，不共享同一消费队列。
    int64_t last_idr = 0;
    while (!atomic_load(&live->stopping)) {
        // 一次只消费有限字节，多条 PLI 合并为一次 SDK 请求。
        unsigned char input[16];
        // 读取本地取消或有限控制字节，任何包含非法命令的数据终止本路。
        // 主录像连接不会接收或解析这些字节。
        ssize_t n = recv(fd, input, sizeof(input), MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) break;
        if (n > 0) {
            // 先验证完整批次。只采用最后一次预算选择，避免重复设置硬编。
            unsigned char budget = 0;
            for (ssize_t i = 0; i < n; ++i) {
                if (!input[i]) continue;
                if (quality != CUBEE_LIVE_STANDARD || kind != CUBEE_FRAME_H264 ||
                    (input[i] != CUBEE_LIVE_TCP && input[i] != CUBEE_LIVE_NORMAL)) {
                    budget = 0xff;
                    break;
                }
                budget = input[i];
            }
            if (budget == 0xff) break;
            // 旧板无动态能力，保留原码率。SDK 参数错误由后端记录，继续交付有效视频。
            if (budget && stream.budget) (void)stream.budget(stream.context, budget);
            int64_t now = cubee_now_ms();
            // 软件队列拥塞和 RTCP 可能同时请求，合并到四次每秒以内。
            if (now >= 0 && now - last_idr >= 250) {
                (void)stream.keyframe(stream.context);
                last_idr = now;
            }
        }
        struct cubee_frame frame;
        // 取流返回一帧前已归还所有 SDK pack；发送只借用该路的自有 AU。
        // 单次超时后连接销毁而非继续累积迟到帧。
        int result = stream.next(stream.context, &frame);
        if (result < 0) {
            fprintf(stderr, "cubee live encoder read failed: quality=%u code=%d\n", (unsigned)quality, result);
            break;
        }
        if (result > 0) {
            int sent = cubee_send_frame(fd, &frame, CUBEE_LIVE_WRITE_MS);
            if (sent == -ETIMEDOUT)
                fprintf(stderr, "cubee live socket send timed out: quality=%u\n", (unsigned)quality);
            if (sent) break;
        }
    }
    // 归还所有属于当前本地连接的硬编资源后，线程才能接受新的档位。
    stream.close(stream.context);
}

// cubee_live_worker 使用短轮询检查退出，关闭连接前已释放本连接取得的 SDK 资源。
// 监听器是非阻塞的，poll 只用于有界等待，支持 main 取消。
// 每次只接受和服务一个客户端，内核排队不生成更多应用线程。
static void *cubee_live_worker(void *opaque)
{
    struct cubee_live_socket *live = opaque;
    while (!atomic_load(&live->stopping)) {
        struct pollfd wait = {live->listener, POLLIN, 0};
        if (poll(&wait, 1, 100) <= 0 || !(wait.revents & POLLIN)) continue;
        // 接受态不继承其他进程的 fd 标志，主动设置 close-on-exec。
        int fd = accept(live->listener, NULL, NULL);
        if (fd < 0) continue;
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) == 0) cubee_live_serve(live, fd);
        if (close(fd)) perror("live socket close");
    }
    return NULL;
}

// cubee_live_socket_open 只绑定本机 0600 路径；已有文件始终交由原所有者处理。
// 以原主路路径加 .live 后缀形成固定名字，主机与板上主控均可复用现有可读帧协议。
// 长度在复制/绑定前校验，禁止截断后接管别的 socket。
static int cubee_live_socket_open(struct cubee_live_socket *live, const char *main_path,
                                  struct cubee_media_backend *backend)
{
    live->address.sun_family = AF_UNIX;
    // 正好超出 Unix 地址长度也必须失败，因为还需终止符。
    int n = snprintf(live->address.sun_path, sizeof(live->address.sun_path), "%s.live", main_path);
    if (n < 0 || (size_t)n >= sizeof(live->address.sun_path)) return -ENAMETOOLONG;
    // 使用文件系统权限约束当前 Unix socket，并使其与主路监听器拥有不同描述符。
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    int result = fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (!result) result = fcntl(fd, F_SETFL, O_NONBLOCK);
    if (result) { result = -errno; close(fd); return result; }
    // 仅在绑定过程中临时收紧启动线程使用的 umask，随后恢复。
    mode_t old = umask(0077);
    result = bind(fd, (struct sockaddr *)&live->address, sizeof(live->address));
    // 记录 bind 紧接着得到的错误码，恢复 umask 后不读取可能被覆盖的 errno。
    int bind_error = errno;
    umask(old);
    // 绑定失败时从未拥有该路径，因此不删除可能属于其他实例的文件。
    if (result) { close(fd); return -bind_error; }
    // 监听器直到线程启动失败回滚或 main 的正常清理才关闭。
    live->listener = fd;
    // 后端指针只借用，不负责销毁系统级媒体资源。
    live->backend = backend;
    atomic_init(&live->stopping, 0);
    // 一条接收连接 + 有界监听队列足以在旧连接关闭后交接目标档位。
    result = listen(fd, 1) ? -errno : -pthread_create(&live->thread, NULL, cubee_live_worker, live);
    if (result) {
        close(fd);
        // 绑定成功才成立路径删除责任；线程启动失败没有线程参与此路清理。
        unlink(live->address.sun_path);
        live->listener = -1;
    }
    return result;
}

// cubee_live_socket_close 在主后端销毁前等待副路完成退订和硬件回收。
// 销毁共享 MPP 后端前先结束副路，防止软件仍在借用已销毁的 VPSS 组。
static void cubee_live_socket_close(struct cubee_live_socket *live)
{
    if (live->listener < 0) return;
    // 短 poll 和单 AU 有界期限让无帧或慢连接也能退出。
    atomic_store(&live->stopping, 1);
    // join 结束后 SDK 副路对象以及本连接的 AU 缓冲已归还。
    int rc = pthread_join(live->thread, NULL);
    if (rc) fprintf(stderr, "live socket join failed (%d)\n", rc);
    // 关闭后不再接受新的辅助路连接。
    if (close(live->listener)) perror("live listener close");
    // 只删除本进程成功取得的副路监听地址。
    if (unlink(live->address.sun_path)) perror("live socket unlink");
}

// cubee_frame_ready 同步接纳后端借用的完整 H.264 帧。
// 在锁内编码帧头并发送，头与载荷共用 80 毫秒预算。
// 失败时关闭当前连接，返回错误要求采集后端重新等待 IDR。
// 回调返回后不保留载荷指针。
static int cubee_frame_ready(const struct cubee_frame *frame, void *opaque)
{
    struct cubee_runtime *run = opaque;
    if (!frame || (frame->kind != CUBEE_FRAME_H264 && frame->kind != CUBEE_FRAME_H265) ||
        frame->payload_size == 0 || frame->payload_size > CUBEE_FRAME_MAX_PAYLOAD) { return -EINVAL; }
    int rc = pthread_mutex_lock(&run->mutex);
    if (rc) { return -rc; }
    // 计数表示真实采集回调到达。
    // 没有消费者时仍可验证采集活动。
    run->frames++; run->bytes += frame->payload_size;
    if (frame->flags & CUBEE_FRAME_FLAG_KEYFRAME) { run->keys++; }
    int result = 0;
    // 诊断模式不发送媒体到外部连接。
    // 服务模式只向当前唯一客户端交付。
    if (!run->probe && run->client >= 0) {
        // 复用统一编码帧头，但主路写锁及顺序依旧由 run 管理。
        result = cubee_send_frame(run->client, frame, CUBEE_PRIMARY_WRITE_MS);
        if (result == -ETIMEDOUT) fprintf(stderr, "cubee primary socket send timed out\n");
        if (result) { if (close(run->client) != 0) { perror("media client close"); } run->client=-1; }
    }
    rc=pthread_mutex_unlock(&run->mutex);
    return result ? result : -rc;
}
// cubee_control 非阻塞检查唯一客户端的关键帧请求。
// 先窥视完整 32 字节头，半个头不作为一条控制消息。
// 只接受其余字段全零的请求，非法消息关闭连接。
static int cubee_control(struct cubee_runtime *run, struct cubee_media_backend *backend)
{
    unsigned char header[CUBEE_FRAME_HEADER_SIZE];
    int result = 0;
    int rc=pthread_mutex_lock(&run->mutex);
    if (rc) { return -rc; }
    if (run->client >= 0) {
        // 窥视不消费半头，保留下一轮补齐机会。
        // 本控制协议固定为无载荷 32 字节。
        ssize_t size=recv(run->client,header,sizeof(header),MSG_DONTWAIT | MSG_PEEK);
        if (size == (ssize_t)sizeof(header)) {
            size=recv(run->client,header,sizeof(header),MSG_DONTWAIT);
            // 严格比对整个控制头，同时校验魔数、版本、类型和零保留字段。
            unsigned char expected[CUBEE_FRAME_HEADER_SIZE] = {'C','I','P','C',CUBEE_FRAME_VERSION,CUBEE_FRAME_REQUEST_KEYFRAME};
            if (size != (ssize_t)sizeof(header) || memcmp(header,expected,sizeof(header))) { result=-EINVAL; }
            else { result=backend->request_keyframe(backend->context); }
        } else if (size == 0 || (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { result=-EPIPE; }
        if (result) { if (close(run->client) != 0) { perror("media control close"); } run->client=-1; }
    }
    rc=pthread_mutex_unlock(&run->mutex);
    return result ? result : -rc;
}
// main 选择真实采集诊断或 Unix 媒体服务模式。
// 诊断限 1 到 30 秒，服务端仅监听绝对路径 Unix socket。
// 所有成功取得的资源都经过统一 cleanup，退出时打印计数。
// 没有真实帧和关键帧的诊断不能报告通过。
int main(int argc, char **argv)
{
    struct cubee_audio_service *audio=NULL;
    struct cubee_device_service *device=NULL;
    struct cubee_media_backend backend={0};
    struct cubee_runtime run={0};
    // listener 无效值区分尚未启动与有效的 fd 0。
    struct cubee_live_socket live = {.listener = -1};
    struct cubee_media_options options={0}; // 兼容未配置区域的普通启动和独占诊断。
    struct cubee_zones zones; // 栈上快照借给本次后端打开过程，后端自行复制。
    struct sigaction action;
    int listener=-1, result=1, socket_owned=0;
    const char *socket_path=NULL;
    unsigned long seconds=0;
    // 只读管道中的录像，无须创建监听器或启动任何硬件通道。
    if (argc == 2 && strcmp(argv[1], "--playback-audio") == 0) {
#ifdef CUBEE_PLAYBACK_AUDIO
        return cubee_playback_audio_run();
#else
        return 2;
#endif
    }
    if (argc==4 && !strcmp(argv[1],"--probe")) {
        char *end;
        errno=0; seconds=strtoul(argv[3],&end,10);
        if (errno || *end || !seconds || seconds>30) { return 2; }
        run.probe=1;
        options.board_config_path=argv[2]; options.socket_path="/run/cubee-unused-camera-probe.sock";
    } else if (argc==3 || (argc==4 && !strcmp(argv[3],"--zones"))) {
        // 旧服务不接受第四个参数。配置缺失时直接退出，不能退回无遮挡输出。
        if (argc==4) {
            // 父进程在启动前放入完整数据包，此时尚未建立任何媒体端点。
            // 此路径只读取一次，后续的侦测更新改走控制通道。
            int status=cubee_device_initial_zones(STDIN_FILENO,&zones);
            if (close(STDIN_FILENO) || status) return 2; // 拒绝缺失、截断及未知版本。
            options.zones=&zones; // 只传递已完整验证的快照。
        }
        options.board_config_path=argv[1]; options.socket_path=argv[2]; socket_path=argv[2];
    }
    else { fprintf(stderr,"usage: %s BOARD_CONFIG UNIX_SOCKET [--zones] | --probe BOARD_CONFIG SECONDS\n",argv[0]); return 2; }
    // 未接入消费者时不能把默认零当有效描述符。
    run.client=-1;
    memset(&action,0,sizeof(action)); action.sa_handler=cubee_signal;
    if (sigemptyset(&action.sa_mask) || sigaction(SIGTERM,&action,NULL) || sigaction(SIGINT,&action,NULL)) { perror("media signals"); return 1; }
    int rc=pthread_mutex_init(&run.mutex,NULL);
    if (rc) { return 1; }
    // 先取得真实后端，失败走统一资源收口。
    rc=cubee_media_backend_open(&options,&backend);
    if (rc) { fprintf(stderr,"media backend open failed (%d)\n",rc); goto cleanup; }
    if (!run.probe) {
        struct sockaddr_un address={0};
        if (!socket_path || socket_path[0]!='/' || strlen(socket_path)>=sizeof(address.sun_path)) { goto cleanup; }
        address.sun_family=AF_UNIX; memcpy(address.sun_path,socket_path,strlen(socket_path)+1);
        listener=socket(AF_UNIX,SOCK_STREAM,0);
        if (listener<0 || fcntl(listener,F_SETFD,FD_CLOEXEC)<0) { perror("media socket"); goto cleanup; }
        // socket 创建时收紧权限，仅供当前本机所有者使用。
        // 已有路径绝不预先删除，bind 失败由调用方处理冲突。
        mode_t old=umask(0077);
        rc=bind(listener,(struct sockaddr *)&address,sizeof(address));
        umask(old);
        if (rc) { perror("media bind (existing paths are not removed)"); goto cleanup; }
        // 仅成功 bind 后才拥有删除路径的责任。
        socket_owned=1;
        if (listen(listener,1)) { perror("media listen"); goto cleanup; }
    }
    // 副路服务独立启动，失败时主录像和设备属性仍可使用。
    if (!run.probe && backend.open_live && cubee_live_socket_open(&live, socket_path, &backend))
        fprintf(stderr, "cubee live endpoint unavailable\n");
    // 启动失败仍须释放已打开的后端。
    rc=backend.start(backend.context,cubee_frame_ready,&run);
    if (rc) { fprintf(stderr,"media start failed (%d)\n",rc); goto cleanup; }
    // 音频共用已启动的视频系统，但空闲不启动采播。
    // 音频端点失败不影响视频；主控会如实降级能力而非伪成功。
    if (!run.probe && cubee_audio_service_open(socket_path,&audio)) {
        fprintf(stderr,"audio endpoint unavailable; video continues\n");
    }
    // 属性端点失败不伪造可执行能力，视频仍保持独立。
    if (!run.probe && cubee_device_service_open(socket_path,&backend,&device)) {
        fprintf(stderr,"device control endpoint unavailable\n");
    }
    // 诊断时长使用单调时钟。
    int64_t started=cubee_now_ms();
    if (started<0) { goto cleanup; }
    // 主循环按有限 poll 周期检查退出。
    // 诊断时使用单调时钟计算持续时间。
    while (!cubee_stopping && (!run.probe || cubee_now_ms()-started<(int64_t)seconds*1000)) {
        struct pollfd wait={listener,POLLIN,0};
        rc=poll(&wait,listener>=0 ? 1 : 0,50);
        if (rc<0 && errno!=EINTR) { perror("media poll"); goto cleanup; }
        if (rc>0 && (wait.revents & POLLIN)) {
            // 接入描述符设 CLOEXEC，避免被其他执行器继承。
            int client=accept(listener,NULL,NULL);
            if (client<0) { if (errno==EINTR) { continue; } perror("media accept"); goto cleanup; }
            if (fcntl(client,F_SETFD,FD_CLOEXEC)<0) { close(client); goto cleanup; }
            if (pthread_mutex_lock(&run.mutex)) { close(client); goto cleanup; }
            // 已有客户端占用容量时关闭新连接。
            // 新消费者接入后立即请求 IDR，使其从可恢复帧起播。
            if (run.client>=0) { close(client); }
            else { run.client=client; (void)backend.request_keyframe(backend.context); }
            if (pthread_mutex_unlock(&run.mutex)) { goto cleanup; }
        }
        if (!run.probe) { (void)cubee_control(&run,&backend); }
    }
    result=0;
// 停止后端生产并等待回调退出后，再关闭连接和监听。
// 仅 unlink 本进程成功绑定的路径，不删除其他实例的 socket。
// 后端销毁完成后才销毁互斥锁。
cleanup:
    // 音频线程与 AI/AO 先完全回收，随后才能销毁 SYS/VB。
    cubee_device_service_close(device);
    // 属性端点退出后释放副路及其 OSD，最后才允许主路后端清理 SYS/VB。
    cubee_live_socket_close(&live);
    cubee_audio_service_close(audio);
    if (backend.context && backend.stop) { backend.stop(backend.context); }
    if (run.client>=0 && close(run.client)) { result=1; }
    // 即使没有客户端也要关闭监听器。
    if (listener>=0 && close(listener)) { result=1; }
    // 仅删除本实例拥有的 socket 路径。
    if (socket_owned && unlink(socket_path)) { result=1; }
    if (backend.context && backend.destroy) { backend.destroy(backend.context); }
    if (pthread_mutex_destroy(&run.mutex)) { result=1; }
    fprintf(stderr,"cubee media summary frames=%lu keyframes=%lu bytes=%lu\n",run.frames,run.keys,run.bytes);
    // 诊断必须实际收到视频与关键帧。
    // 仅后端打开成功不足以通过。
    if (run.probe && (!run.frames || !run.keys)) { result=1; }
    // 返回保留的实际运行结果。
    return result;
}
