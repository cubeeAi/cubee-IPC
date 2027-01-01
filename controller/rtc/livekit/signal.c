// 使用固定版本 libcurl 的 WebSocket API，证书校验和 TLS 由 mbedTLS 处理。
// 仅在单一信令工作者调用，媒体回调不共享 CURL 句柄或阻塞在网络写入。
#define _POSIX_C_SOURCE 200809L
#include "cubee_signal.h"
#include "cubee_rtc.h"
#include "peer.h"

#include <curl/curl.h>
#include <mbedtls/sha256.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mbedtls/platform_util.h>

// cubee_rtc_init 为信令和媒体建立共享的进程级环境。
// 只有初始化成功后才能创建房间。
int cubee_rtc_init(void)
{
    // curl 的全局初始化必须在 WebRTC 启动网络线程前完成。
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return -EIO;
    // WebRTC 核心初始化可能创建进程级资源。
    // 只有成功后调用方才能创建发布连接。
    if (!cubee_peer_init()) return 0;
    // 此阶段还没有可关闭的房间。
    // 回滚已成功初始化的传输库即可。
    curl_global_cleanup();
    return -EIO;
}

// cubee_rtc_shutdown 必须晚于最后一个连接的资源释放。
int cubee_rtc_shutdown(void)
{
    // 关闭时按初始化相反的顺序释放。
    // 即使传输核心报告异常，也不能保留全局 HTTP 状态。
    int rc = cubee_peer_shutdown();
    curl_global_cleanup();
    return rc;
}

// 一个会话只持有一条已升级的连接，信令消息独占调用方传入的有界缓冲。
struct cubee_signal {
    // 从握手开始到最后一次收发都使用同一个 easy 句柄。
    // 不得由多个线程同时操作。
    CURL *easy;
    // 仅借用 libcurl 的套接字用于 poll。
    // 最终关闭由 easy 句柄负责。
    curl_socket_t fd;
    // 授权头列表由调用方分配。
    // CURLOPT_HTTPHEADER 在连接期间不会接管它。
    struct curl_slist *headers;
    // 直播工作者每次只等几毫秒。跨调度周期的残帧单独保存，
    // 避免信令分片阻塞视频或被同一工作者的心跳发送覆盖。
    size_t used;
    int64_t fragment_due;
    uint8_t partial[CUBEE_SIGNAL_LIMIT];
};

// cubee_signal_close 先关闭借用请求头的连接，再回收含短期凭据的字符串。
void cubee_signal_close(struct cubee_signal **s)
{
    if (!s || !*s) return;
    struct cubee_signal *p = *s;
    // 清理次序与借用关系相反。
    // 先结束可能引用授权头的网络请求。
    curl_easy_cleanup(p->easy);
    if (p->headers) {
        // 列表中只有本次授权字段。
        // 释放前清除令牌所在的数据区。
        mbedtls_platform_zeroize(p->headers->data, strlen(p->headers->data));
        curl_slist_free_all(p->headers);
    }
    mbedtls_platform_zeroize(p->partial, sizeof(p->partial));
    free(p);
    *s = NULL;
}

// cubee_rtc_validate 在占用摄像头前和实际握手时复用同一套边界检查。
// 不进行网络 I/O，不能用它代替 LiveKit 的签名验证。
int cubee_rtc_validate(const char *url, const char *token, time_t expires, const char *ca)
{
    // 保留平台合同内的地址和令牌上限。
    // 检查截断前缀会遗漏超长输入，因此多看一个字节。
    if (!url || !token || !*token || strnlen(url, 2049) > 2048 ||
        strnlen(token, 8193) > 8192 || strncmp(url, "wss://", 6) || !url[6] ||
        url[6] == '/' || strpbrk(url + 6, "@?#\\") || (ca && !*ca)) return -EINVAL;
    // URL 中不得出现原始空白或控制符，Authorization 同样禁止换行。
    for (const char *p = url; *p; ++p)
        if ((unsigned char)*p <= 32 || (unsigned char)*p == 127) return -EINVAL;
    // 仅接受紧凑 JWS 所需字符。
    // 任何控制字符或 HTTP 头分隔符都不能进入请求。
    if (token[strspn(token, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")])
        return -EINVAL;
    // 入房与下发之间可能存在排队时间。
    // 不能直接沿用命令接收时的期限判断。
    time_t now = time(NULL);
    if (now == (time_t)-1 || now >= expires) return -EACCES;
    return 0;
}

// cubee_signal_open 使用与官方 C 客户端相同的发布端优先模式。
// 地址只允许受信任的平台路径，禁止通过 URL 注入额外参数或身份。
static int cubee_connect(struct cubee_signal **out, const char *url, const char *token,
                      time_t expires, const char *ca, bool early)
{
    if (!out || *out) return -EINVAL;
    int checked = cubee_rtc_validate(url, token, expires, ca);
    if (checked) return checked;
    struct cubee_signal *s = calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    int rc = -ENOMEM;
    // easy 句柄仅属于当前短期会话。
    // 初始化失败时不共享其他连接。
    s->easy = curl_easy_init();
    if (!s->easy) goto fail;
    if (early) {
        // 协商能力只放在 TLS 请求头，旧服务端会忽略，设备授权信封保持兼容。
        s->headers=curl_slist_append(NULL,"X-Cubee-Direct: 2");
        if (!s->headers) goto fail;
    } else {
        // 凭据只通过请求头传递，不能出现在访问路径或错误日志。
        // 字节数包含固定前缀及末尾 NUL。
        // 前面的令牌检查已限制最大分配。
        size_t len = strlen(token) + sizeof("Authorization: Bearer ");
        char *auth = malloc(len);
        if (!auth) goto fail;
        // 只有完整生成的授权头可以交给 curl。
        // 列表会独立复制传入的字符串。
        if (snprintf(auth, len, "Authorization: Bearer %s", token) == (int)len - 1)
            s->headers = curl_slist_append(NULL, auth);
        // 复制后立即擦除临时区。
        // 即使列表创建失败也不能跳过此步骤。
        mbedtls_platform_zeroize(auth, len);
        free(auth);
        if (!s->headers) goto fail;
    }
    // 协议版本 1 请求发布端优先，不授予接收其他参与者媒体的权限。
    char endpoint[2200];
    // 保留平台提供的路径前缀。
    // 只补充缺失的分隔符，禁止产生额外的查询字段。
    int n = snprintf(endpoint, sizeof(endpoint), "%s%s%s",
                     url, url[strlen(url)-1] == '/' ? "" : "/",
                     early ? "ws/ipc-direct" : "rtc?protocol=1&auto_subscribe=false");
    rc = -EINVAL;
    // 任何地址截断都拒绝握手。
    // 不能对被改变的路径发送平台凭据。
    if (n < 0 || (size_t)n >= sizeof(endpoint)) goto fail;
    // 限定 WSS 协议和十秒握手预算，拒绝跨域跳转、未验证证书和主机名不匹配。
    // 使用 connect-only 模式后，本对象负责所有后续读写的超时。
    // 每一项选项配置都必须成功。
    // 不能带着默认的空闲期限继续连接。
    if (curl_easy_setopt(s->easy, CURLOPT_URL, endpoint) ||
        curl_easy_setopt(s->easy, CURLOPT_PROTOCOLS_STR, "wss") ||
        curl_easy_setopt(s->easy, CURLOPT_FOLLOWLOCATION, 0L) ||
        curl_easy_setopt(s->easy, CURLOPT_SSL_VERIFYPEER, 1L) ||
        curl_easy_setopt(s->easy, CURLOPT_SSL_VERIFYHOST, 2L) ||
        curl_easy_setopt(s->easy, CURLOPT_CAINFO, ca ? ca : CUBEE_CA_BUNDLE) ||
        // 未设置独立 CA 时使用设备镜像提供的路径。
        // 不得回退为关闭验证。
        curl_easy_setopt(s->easy, CURLOPT_NOSIGNAL, 1L) ||
        curl_easy_setopt(s->easy, CURLOPT_TIMEOUT_MS, early ? 2500L : 10000L) ||
        curl_easy_setopt(s->easy, CURLOPT_HTTPHEADER, s->headers) ||
        curl_easy_setopt(s->easy, CURLOPT_CONNECT_ONLY, 2L)) goto fail;
    // perform 只负责握手和升级。
    // 后续二进制帧由调用方显式读取。
    CURLcode result = curl_easy_perform(s->easy);
    // 只向上层返回稳定错误码。
    // 第三方错误上下文可能包含请求路径。
    rc = result == CURLE_OPERATION_TIMEDOUT ? -ETIMEDOUT :
         result == CURLE_PEER_FAILED_VERIFICATION ? -EACCES : -ECONNREFUSED;
    // 成功升级后必须有可供 poll 使用的活动套接字。
    // 不能在旧连接上重试半条消息。
    if (result || curl_easy_getinfo(s->easy, CURLINFO_ACTIVESOCKET, &s->fd) ||
        s->fd == CURL_SOCKET_BAD) goto fail;
    // 用 libcurl 同一时钟区分解析、TCP、TLS 和升级，不记录请求或地址。
    curl_off_t dns=0,tcp=0,tls=0,total=0;
    if (!curl_easy_getinfo(s->easy,CURLINFO_NAMELOOKUP_TIME_T,&dns) &&
        !curl_easy_getinfo(s->easy,CURLINFO_CONNECT_TIME_T,&tcp) &&
        !curl_easy_getinfo(s->easy,CURLINFO_APPCONNECT_TIME_T,&tls) &&
        !curl_easy_getinfo(s->easy,CURLINFO_TOTAL_TIME_T,&total) &&
        total>=tls && tls>=tcp && tcp>=dns)
        fprintf(stderr,"%s wss dns_ms=%lld tcp_ms=%lld tls_ms=%lld upgrade_ms=%lld\n",
                early ? "direct":"rtc",(long long)(dns/1000),(long long)((tcp-dns)/1000),
                (long long)((tls-tcp)/1000),(long long)((total-tls)/1000));
    *out = s;
    return 0;
fail:
    // 包括证书失败在内都要释放握手时建立的状态。
    cubee_signal_close(&s);
    return rc;
}

// cubee_millis 使用单调时钟计量传输预算，避免系统校时改变等待时长。
static int64_t cubee_millis(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    // 在计算毫秒前扩宽秒数。
    // 防止 ARM 上较窄的算术类型提前溢出。
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// cubee_ready 仅在 libcurl 明确返回 AGAIN 时等待套接字。
// TLS 内部可能仍有明文缓冲，不能在每轮读取之前强制 poll。
static int cubee_ready(struct cubee_signal *s, short events, int64_t until)
{
    struct pollfd fd = {.fd=s->fd, .events=events};
    for (;;) {
        // 重试只使用原来的绝对截止时间。
        // 信号打断不重新分配等待预算。
        int64_t now = cubee_millis();
        if (now < 0) return -EIO;
        if (now >= until) return -ETIMEDOUT;
        int rc = poll(&fd, 1, (int)(until - now));
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) return -errno;
        if (!rc) return -ETIMEDOUT;
        // 就绪与挂断可能同时出现。
        // 优先让接收方消费仍在缓冲区里的完整消息。
        return fd.revents & events ? 0 : -EPIPE;
    }
}

// cubee_signal_send 一次只写一个 protobuf 包，短写时按已消耗的字节推进。
// 不能把已经提交的部分重新作为另一条消息发送。
int cubee_signal_send(struct cubee_signal *s, const uint8_t *buf, size_t size)
{
    if (!s || !buf || !size || size > CUBEE_SIGNAL_LIMIT) return -EINVAL;
    // 写入期限从首次调用起计。
    // 内部写缓冲堵塞时也不得无限重试。
    int64_t start = cubee_millis();
    if (start < 0) return -EIO;
    while (size) {
        size_t n = 0;
        // 上层一次提供完整信令帧。
        // 由库处理掩码和传输分段。
        CURLcode result = curl_ws_send(s->easy, buf, size, &n, 0, CURLWS_BINARY);
        if (result == CURLE_AGAIN) {
            int rc = cubee_ready(s, POLLOUT, start + 750);
            if (rc) return rc;
            continue;
        }
        // 失败后不能复用该连接。
        // 零进展也不得形成忙循环。
        if (result || !n || n > size) return -EPIPE;
        size -= n;
        buf += n;
        // 已完成的短写不保证下一段仍然可写。
        // 在下一次尝试前复核期限。
        if (size && cubee_millis() >= start + 750) return -ETIMEDOUT;
    }
    return 0;
}

// cubee_signal_read 逐块拼装一条消息，所有帧共用一个总预算。
// 单次调度超时可以保留片段。总组包期限一旦耗尽，必须结束本次连接。
int cubee_signal_read(struct cubee_signal *s, uint8_t *buf, size_t *size, int timeout_ms)
{
    if (!s || !buf || !size || timeout_ms < 1 || timeout_ms > 10000) return -EINVAL;
    // 调用者只在整条消息完成后看到实际长度。
    // 失败时不会得到可用的半包。
    *size = 0;
    int64_t start = cubee_millis();
    if (start < 0) return -EIO;
    // 组包区独立于调用者的短期输出指针，即使跨轮读取仍可恢复。
    size_t used = s->used;
    for (;;) {
        // 元数据由库借出。
        // 下一次收发之前必须处理完毕。
        const struct curl_ws_frame *meta = NULL;
        size_t n = 0;
        int64_t now = cubee_millis();
        if (now < 0) return -EIO;
        if (s->fragment_due && now >= s->fragment_due) return -EPIPE;
        if (now >= start + timeout_ms) return -ETIMEDOUT;
        // 只向库提供剩余空间。
        // 消息头中的长度不能改变调用方已分配的容量。
        CURLcode result = curl_ws_recv(s->easy, s->partial + used, CUBEE_SIGNAL_LIMIT - used, &n, &meta);
        if (result == CURLE_AGAIN) {
            int64_t end = start + timeout_ms;
            if (s->fragment_due && end > s->fragment_due) end = s->fragment_due;
            int rc = cubee_ready(s, POLLIN, end);
            // 到达组包总期限时，即使还剩调度时间也禁止尝试重新同步。
            if (rc == -ETIMEDOUT && end == s->fragment_due) return -EPIPE;
            if (rc) return rc;
            continue;
        }
        if (result || !meta || (meta->flags & CURLWS_CLOSE)) return -EPIPE;
        // 自动应答由 libcurl 完成。控制帧不参与 protobuf 消息拼装。
        if (meta->flags & (CURLWS_PING | CURLWS_PONG)) continue;
        if (!(meta->flags & CURLWS_BINARY)) return -EPROTO;
        used += n;
        // 使用剩余空间做比较。
        // 避免把对端的六十四位长度截断到本机 size_t。
        if (meta->bytesleft < 0 || (uint64_t)meta->bytesleft > CUBEE_SIGNAL_LIMIT - used)
            return -EMSGSIZE;
        // 当前帧读完和整条消息结束是两个独立条件。
        // 分片的最后一帧才交付上层。
        if (!meta->bytesleft && !(meta->flags & CURLWS_CONT)) {
            memcpy(buf, s->partial, used);
            s->used = 0;
            s->fragment_due = 0;
            *size = used;
            return used ? 0 : -EPROTO;
        }
        // 已填满缓冲区却还有后续数据时直接失败。
        // 连接关闭会丢弃剩余片段。
        if (used == CUBEE_SIGNAL_LIMIT) return -EMSGSIZE;
        s->used = used;
        // 从首次片段开始计时，不能让每个新片段续期。
        // 空的非末尾片段也会开启这个期限。
        if (!s->fragment_due) s->fragment_due = now + 750;
    }
}

// 原房间和短时通道共用证书、URL 和主机名约束，后者绝不携带 Bearer 头。
int cubee_signal_open(struct cubee_signal **out, const char *url, const char *token,
                      time_t expires, const char *ca)
{
    return cubee_connect(out,url,token,expires,ca,false);
}

// 握手线程只拥有复制的地址、摘要与 TLS 句柄，不持有采集、房间或授权对象。
// 成功与否都经 done 发布，主路无需同步等候第二次网络连接。
struct cubee_early {
    char *url, *ca;
    time_t expires;
    uint8_t ticket[32];
    struct cubee_signal *signal;
    atomic_bool done;
    pthread_t thread;
};

// 短期凭据只放在首个二进制帧中。一次失败即降级，不重试或改用明文。
static void *cubee_early_worker(void *arg)
{
    struct cubee_early *e=arg;
    int rc=cubee_connect(&e->signal,e->url,"direct",e->expires,e->ca,true);
    if (!rc) rc=cubee_signal_send(e->signal,e->ticket,sizeof(e->ticket));
    mbedtls_platform_zeroize(e->ticket,sizeof(e->ticket));
    if (rc) {
        fprintf(stderr,"direct handshake rc=%d\n",rc);
        cubee_signal_close(&e->signal);
    }
    atomic_store(&e->done,true);
    return NULL;
}

// 只为明确允许直连的本次观看调用。原始凭据不交给后台线程。
struct cubee_early *cubee_early_start(const char *url,const char *token,time_t expires,const char *ca)
{
    if (cubee_rtc_validate(url,token,expires,ca)) return NULL;
    struct cubee_early *e=calloc(1,sizeof(*e));
    if (!e) return NULL;
    atomic_init(&e->done,false);
    e->expires=expires;
    e->url=strdup(url);
    if (ca) e->ca=strdup(ca);
    if (!e->url || (ca && !e->ca) ||
        mbedtls_sha256((const unsigned char *)token,strlen(token),e->ticket,0) ||
        pthread_create(&e->thread,NULL,cubee_early_worker,e)) {
        free(e->url);
        free(e->ca);
        mbedtls_platform_zeroize(e,sizeof(*e));
        free(e);
        return NULL;
    }
    return e;
}

// 轮询只接管已完成的句柄。取消时等待有界的 TLS 握手退出，防止悬挂引用。
void cubee_early_take(struct cubee_early **handle,struct cubee_signal **out)
{
    struct cubee_early *e=*handle;
    if (!e || (out && !atomic_load(&e->done))) return;
    pthread_join(e->thread,NULL);
    if (out) *out=e->signal;
    else cubee_signal_close(&e->signal);
    free(e->url);
    free(e->ca);
    free(e);
    *handle=NULL;
}
