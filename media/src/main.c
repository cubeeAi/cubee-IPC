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
            if (poll(&wait, 1, (int)left) > 0 && (wait.revents & POLLOUT)) { continue; }
        }
        return -EPIPE;
    }
    return size ? -EPIPE : 0;
}
// cubee_frame_ready 同步接纳后端借用的完整 H.264 帧。
// 在锁内编码帧头并发送，头与载荷共用 80 毫秒预算。
// 失败时关闭当前连接，返回错误要求采集后端重新等待 IDR。
// 回调返回后不保留载荷指针。
static int cubee_frame_ready(const struct cubee_frame *frame, void *opaque)
{
    struct cubee_runtime *run = opaque;
    if (!frame || frame->kind != CUBEE_FRAME_H264 || frame->payload_size == 0 || frame->payload_size > CUBEE_FRAME_MAX_PAYLOAD) { return -EINVAL; }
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
        // 头部零初始化覆盖保留字段。
        // 各字段再按固定偏移填入。
        unsigned char header[CUBEE_FRAME_HEADER_SIZE] = {0};
        memcpy(header, "CIPC", 4); header[4]=CUBEE_FRAME_VERSION; header[5]=frame->kind;
        cubee_put16(header+6,frame->flags); cubee_put64(header+8,frame->timestamp_us);
        cubee_put32(header+16,frame->duration_us); cubee_put32(header+20,(uint32_t)frame->payload_size);
        cubee_put16(header+24,frame->width); cubee_put16(header+26,frame->height);
        // 头和载荷共享一份预算，防止分两次各等 80 毫秒。
        // 任一部分失败都会终止连接，接收端不会继续沿用半帧边界。
        int64_t deadline=cubee_now_ms()+80;
        result = cubee_send(run->client, header, sizeof(header), deadline);
        if (!result) { result = cubee_send(run->client, frame->payload, frame->payload_size, deadline); }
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
    struct cubee_media_options options;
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
    } else if (argc==3) { options.board_config_path=argv[1]; options.socket_path=argv[2]; socket_path=argv[2]; }
    else { fprintf(stderr,"usage: %s BOARD_CONFIG UNIX_SOCKET | --probe BOARD_CONFIG SECONDS\n",argv[0]); return 2; }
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
    // 启动失败仍须释放已打开的后端。
    rc=backend.start(backend.context,cubee_frame_ready,&run);
    if (rc) { fprintf(stderr,"media start failed (%d)\n",rc); goto cleanup; }
    // 音频共用已启动的视频系统，但空闲不启动采播。
    // 音频端点失败不影响视频；Go 会如实降级能力而非伪成功。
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
