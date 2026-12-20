// 设备只使用 MQTT 3.1.1 的持久会话、双主题订阅以及有界 QoS 0/1 发布。
// TLS 握手复用 libcurl 的证书及异步 DNS 支持，CURL 只提供加密字节流。
// 收发包都由本文件按 MQTT 固定头和变长 Remaining Length 分帧。
#define _POSIX_C_SOURCE 200809L
#include "cubee_mqtt.h"
#include <curl/curl.h>
#include <mbedtls/platform_util.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// 保留原主控的正文预算和协议头余量。
// 无论对端声明多少字节，都不以 Remaining Length 为依据申请内存。
// 头部包含一个控制字节和最多四字节的变长整数。
// 窗口限制未获传输确认的可靠消息数。
enum { BODY = 16384, PACKET = BODY + 1024, HEADER = 5, WINDOW = 4 };

// 每个连接一次性分配两个缓冲，发送回执时仍能读取入站正文。
// 各个活跃上行独立持有报文号与过期时间，最多四条。
struct cubee_mqtt {
    // TLS 句柄归当前工作者独占。
    // 读写不跨线程并发调用。
    CURL *tls;
    // 活动描述符交由 libcurl 管理。
    // 此处仅等待底层网络就绪。
    curl_socket_t fd;
    // 主题名由本机设备编号在连接前统一构造。
    // 订阅和下行匹配使用同一组字符串。
    char topics[6][160];
    // 收发区不能重叠。
    // 拒绝命令时可能仍在读取请求字段。
    uint8_t rx[PACKET], tx[HEADER + PACKET];
    // serial 用于 MQTT 传输层，与平台 reqId 独立。
    uint16_t serial, incoming;
    unsigned receipt;
    // 不保存媒体令牌或整条上行。
    // 业务重试使用上层持有的原请求。
    struct {
        uint16_t id;
        unsigned tag;
        enum cubee_topic topic;
        // 长时间不确认的可靠消息会使本次连接失效。
        int64_t due;
    } pending[WINDOW];
    // 最近发送和等待 Ping 响应的期限均使用单调毫秒。
    int64_t sent, ping_due;
    // 只有两个订阅都完成后，发布接口才能进入可用状态。
    bool connected;
    // 持久会话重连后，Broker 可先于 SUBACK 推送离线消息。
    // 采用与原客户端相同的八条上限，按到达顺序交给正式读取入口。
    // 未通过订阅检查前绝不向 Broker 发送这些消息的 PUBACK。
    struct {
        uint8_t *body;
        size_t size;
        uint8_t type;
    } early[8];
    unsigned queued, delivered;
};

// cubee_tick 使用绝对时间预算，处理信号中断时不会重置等待窗口。
static int64_t cubee_tick(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    // 先转换为宽整数再算毫秒。
    // 避免板端长期运行后出现普通整数回绕。
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// cubee_transfer 精确传输一个头字段或载荷。
// 仅在整个固定头尚未开始时允许报告空闲，其余超时都要结束连接。
// libcurl 缓冲中可能已有明文，先尝试收发，再等底层 socket 就绪。
static int cubee_transfer(struct cubee_mqtt *c, uint8_t *data, size_t n,
                          bool sending, int64_t end)
{
    while (n) {
        // 每轮复核同一个绝对期限。
        // 即使对端不断发送单字节，也不能长期占用工作者。
        int64_t now = cubee_tick();
        if (now < 0) return -EIO;
        if (now >= end) return -ETIMEDOUT;
        size_t count = 0;
        // 写入字节和读取字节使用相同的计数约定。
        // 一次返回并不代表完整 MQTT 包。
        CURLcode result = sending ? curl_easy_send(c->tls, data, n, &count) :
                                    curl_easy_recv(c->tls, data, n, &count);
        if (result == CURLE_AGAIN) {
            // SIGINT 只会打断本轮 poll，后续重试仍检查原始期限。
            // 只等待当前传输方向。
            // 不能因为套接字平常可写就终止对输入的等待。
            struct pollfd fd = {.fd=c->fd, .events=sending ? POLLOUT : POLLIN};
            int ret = poll(&fd, 1, (int)(end - now));
            if (ret < 0 && errno == EINTR) continue;
            if (ret < 0) return -errno;
            if (!ret) return -ETIMEDOUT;
            // 就绪和断开可能同时到达。
            // 允许再次收取已进入缓冲区的最后一段数据。
            if (!(fd.revents & fd.events)) return -EPIPE;
            continue;
        }
        // 零进度表示连接结束。不能把半个报文交给下一轮继续解释。
        if (result || !count || count > n) return -EPIPE;
        // 只有库实际消耗的前缀才可以跳过。
        // 避免短写后重复发送同一字段。
        data += count;
        n -= count;
    }
    return 0;
}

// cubee_packet 从固定的五字节头预留区末尾开始拼装。
// 正文已经由调用者写入 tx+HEADER，无需重新移动大块载荷。
static int cubee_packet(struct cubee_mqtt *c, uint8_t type, size_t len)
{
    if (len > PACKET) return -EMSGSIZE;
    // 当前报文预算最多使用三个 Remaining Length 字节。
    unsigned width = len < 128 ? 1 : len < 16384 ? 2 : 3;
    // 控制头紧贴已填好的载荷。
    // 预留区中未使用的字节不会被发出。
    uint8_t *h = c->tx + HEADER - width - 1;
    h[0] = type;
    size_t left = len;
    // 先编码低七位。
    // 除最后一组外，都用最高位指示还有后续长度。
    for (unsigned i = 1; i <= width; ++i) {
        h[i] = (uint8_t)((left & 127) | (i < width ? 128 : 0));
        left >>= 7;
    }
    // 组装完成再开始发送计时。
    // 窗口与后续等待服务端应答的预算相互独立。
    int64_t now = cubee_tick();
    if (now < 0) return -EIO;
    int rc = cubee_transfer(c, h, len + width + 1, true, now + 5000);
    // 只有成功写出报文才更新保活基准。
    // 收到下行本身不延长客户端发送期限。
    if (!rc) c->sent = now;
    return rc;
}

// cubee_receive 在接收正文前拒绝非规范编码、超限长度和过长的变长头。
// 读取第一个字节后，整包最多再占用五秒，不能让慢速发送者无限延长期限。
static int cubee_receive(struct cubee_mqtt *c, uint8_t *type, size_t *len, int64_t until)
{
    // 固定头首字节属于空闲等待。
    // 后续内容一旦开始就不可丢弃后重新寻找包头。
    int rc = cubee_transfer(c, type, 1, false, until);
    if (rc) return rc;
    int64_t start = cubee_tick();
    if (start < 0) return -EIO;
    *len = 0;
    // 每个长度字节的有效范围是零至一百二十七。
    // 第四个字节也只能贡献七位。
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t octet;
        rc = cubee_transfer(c, &octet, 1, false, start + 5000);
        if (rc) return -EPIPE;
        // 逐组检查累计长度。
        // 无需接收超限包的完整长度或正文。
        *len |= (size_t)(octet & 127) << (7 * i);
        if (*len > PACKET) return -EMSGSIZE;
        if (!(octet & 128)) {
            // 长度的最高有效组不能为零，零长度报文本身只需一个字节。
            if (i && !octet) return -EPROTO;
            // 这里已经消费完整头部。
            // 正文超时后只能关闭流，禁止当作空闲继续读取。
            rc = cubee_transfer(c, c->rx, *len, false, start + 5000);
            return rc == -ETIMEDOUT ? -EPIPE : rc;
        }
    }
    return -EPROTO;
}

// cubee_u16 与 cubee_field 只写入已校验上限的本地字段。
// MQTT 的报文号和 UTF-8 长度使用网络序，不能复用 CIPC 的小端解包。
static uint8_t *cubee_u16(uint8_t *p, uint16_t v)
{
    // 报文号的高字节在前。
    // 返回指针正好指向下一个字段。
    *p++ = (uint8_t)(v >> 8);
    *p++ = (uint8_t)v;
    return p;
}

// 长度由固定身份、密钥或本地派生主题给出，不包括 C 字符串末尾的零。
static uint8_t *cubee_field(uint8_t *p, const char *s)
{
    size_t n = strlen(s);
    // 标识和密码分别计长。
    // 设备密钥并非可直接拼入协议头的字段。
    p = cubee_u16(p, (uint16_t)n);
    memcpy(p, s, n);
    return p + n;
}

// cubee_mqtt_close 只回收本轮连接，绝不发起隐式的后台重连。
// 出错时可能存在未完成的 MQTT 报文，直接终止流以免拼接错误。
void cubee_mqtt_close(struct cubee_mqtt **client)
{
    if (!client || !*client) return;
    struct cubee_mqtt *c = *client;
    // 清理握手中途失败的实例时允许句柄为空。
    curl_easy_cleanup(c->tls);
    // 订阅失败时尚未交付的离线消息也可能含有短期身份。
    for (unsigned i = c->delivered; i < c->queued; ++i) {
        mbedtls_platform_zeroize(c->early[i].body, c->early[i].size);
        free(c->early[i].body);
    }
    // 接收区可能仍持有平台下发的临时凭据。
    // 归还堆内存前清空整个工作区。
    mbedtls_platform_zeroize(c, sizeof(*c));
    free(c);
    *client = NULL;
}

// cubee_tls_connect 仅允许现有协议中的 ssl:// 或 tls://，且必须显式提供端口。
// 采用 HTTPS 的 connect-only 模式完成 TCP 和证书握手，不发送 HTTP 请求。
// 禁用 HTTP/2 的 ALPN 协商，首个应用层字节必须是 MQTT CONNECT。
static int cubee_tls_connect(struct cubee_mqtt *c, const struct cubee_broker *o)
{
    const char *uri = o->endpoint;
    // 不允许从 URI 取用户名和密码。
    // 连接参数只能由原设备配置的专用字段提供。
    if (!uri || (strncmp(uri, "tls://", 6) && strncmp(uri, "ssl://", 6)) ||
        strnlen(uri, 2049) > 2048 || strpbrk(uri + 6, "@/\\?# \t\r\n")) return -EINVAL;
    // 最后一个冒号之后必须是完整的十进制端口。
    // IPv6 方括号内的冒号不作为最终分隔。
    const char *port = strrchr(uri + 6, ':');
    if (!port || port == uri + 6 || !port[1] || strlen(port+1) > 5 ||
        port[1 + strspn(port+1, "0123456789")]) return -EINVAL;
    // 字符集和长度已经受限。
    // 数值仍必须排除端口零和超过十六位的端口。
    long number = strtol(port + 1, NULL, 10);
    if (number < 1 || number > 65535) return -EINVAL;
    // 域名和端口全部来自同一个已受限地址。主机名由 TLS 证书再次确认。
    char address[2052];
    int n = snprintf(address, sizeof(address), "https://%s", uri + 6);
    if (n < 0 || (size_t)n >= sizeof(address)) return -EINVAL;
    c->tls = curl_easy_init();
    if (!c->tls) return -ENOMEM;
    // 只建立 TLS 流，不能调用 HTTP 层发送数据。
    // 身份信息稍后才进入 MQTT CONNECT。
    if (curl_easy_setopt(c->tls, CURLOPT_URL, address) ||
        curl_easy_setopt(c->tls, CURLOPT_CONNECT_ONLY, 1L) ||
        curl_easy_setopt(c->tls, CURLOPT_SSL_ENABLE_ALPN, 0L) ||
        curl_easy_setopt(c->tls, CURLOPT_TIMEOUT_MS, 10000L) ||
        curl_easy_setopt(c->tls, CURLOPT_NOSIGNAL, 1L) ||
        // 最低版本沿用设备控制链路的 TLS 1.2 要求。
        // 证书链和主机名需要同时验证。
        curl_easy_setopt(c->tls, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2) ||
        curl_easy_setopt(c->tls, CURLOPT_SSL_VERIFYPEER, 1L) ||
        curl_easy_setopt(c->tls, CURLOPT_SSL_VERIFYHOST, 2L) ||
        curl_easy_setopt(c->tls, CURLOPT_CAINFO, o->ca && *o->ca ? o->ca : CUBEE_CA_BUNDLE))
        return -EINVAL;
    // 证书错误单独报告。
    // 其他连接异常不能误认为 MQTT 密码被拒绝。
    CURLcode status = curl_easy_perform(c->tls);
    if (status == CURLE_PEER_FAILED_VERIFICATION) return -EACCES;
    // 活动描述符只用于轮询。
    // 不能绕过 TLS 句柄直接读取密文。
    if (status || curl_easy_getinfo(c->tls, CURLINFO_ACTIVESOCKET, &c->fd) ||
        c->fd == CURL_SOCKET_BAD) return -ECONNREFUSED;
    return 0;
}

// cubee_mqtt_open 不以 CONNACK 代替两个主题的订阅授权。
// CONNECT 标志为用户名、密码和非清理会话。报文号 1 为本次 SUBSCRIBE 专用。
int cubee_mqtt_open(struct cubee_mqtt **out, const struct cubee_broker *o)
{
    // 设备编号既用于身份也用于主题。
    // 拒绝通配符、分隔符和超长输入。
    if (!out || *out || !o || !o->device || !*o->device || strnlen(o->device,129) > 128 ||
        !o->secret || !*o->secret || strnlen(o->secret,1025) > 1024 ||
        o->device[strspn(o->device,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")])
        return -EINVAL;
    // 后缀的顺序与公开主题枚举一一对应。
    // 不能把响应主题用于设备发布。
    static const char *const suffix[] = {"cmd", "resp", "req", "cmd/ack", "event", "telemetry"};
    struct cubee_mqtt *c = calloc(1, sizeof(*c));
    if (!c) return -ENOMEM;
    int rc = -EINVAL;
    // 一次性生成订阅和发布地址。
    // 避免上层传入跨设备的自由主题。
    for (int i = 0; i < 6; ++i) {
        int n = snprintf(c->topics[i], sizeof(c->topics[i]), "cubee/%s/%s", o->device, suffix[i]);
        if (n < 0 || (size_t)n >= sizeof(c->topics[i])) goto fail;
    }
    // 只有通过证书检查的连接才可以收到设备口令。
    rc = cubee_tls_connect(c, o);
    if (rc) goto fail;
    // 认证包只在发送缓冲中短暂存在。密码绝不出现在 URI 或诊断输出中。
    static const uint8_t protocol[] = {0,4,'M','Q','T','T',4,0xc0,0,40};
    // 头部预留区容纳变长消息长度。
    // 三个字符串已经分别施加最大长度检查。
    uint8_t *body = c->tx + HEADER;
    memcpy(body, protocol, sizeof(protocol));
    // 用户名与客户端身份均为同一个平台设备编号。
    uint8_t *p = cubee_field(body + sizeof(protocol), o->device);
    p = cubee_field(p, o->device);
    p = cubee_field(p, o->secret);
    rc = cubee_packet(c, 0x10, (size_t)(p - body));
    // 即使短写失败也擦除原始认证正文。
    // 错误路径不打印报文。
    mbedtls_platform_zeroize(body, (size_t)(p - body));
    if (rc) goto fail;
    uint8_t type;
    size_t len;
    // 在 CONNECT 发出后的有限窗口内只接受 CONNACK。
    rc = cubee_receive(c, &type, &len, c->sent + 5000);
    if (rc) goto fail;
    rc = -EPROTO;
    // 标志位只有 Session Present 合法。
    // 其他保留位必须为零。
    if (type != 0x20 || len != 2 || c->rx[0] > 1) goto fail;
    // 返回码四和五表示凭据或授权被拒。
    // 协议错误另行处理。
    if (c->rx[1]) {
        if (c->rx[1] == 4 || c->rx[1] == 5) rc = -EACCES;
        goto fail;
    }
    // QoS 降级会让主控丢失可靠命令，因此任一个主题授权不符都拒绝交付。
    p = cubee_u16(body, ++c->serial);
    // 把两个主题放在同一个订阅包中。
    // 应答中的授权码按相同顺序对应。
    for (int i = 0; i < 2; ++i) {
        p = cubee_field(p, c->topics[i]);
        *p++ = 1;
    }
    rc = cubee_packet(c, 0x82, (size_t)(p - body));
    if (rc) goto fail;
    // 同一个截止时间覆盖提前到达的下行和最终 SUBACK。
    // 收件区上限耗尽时结束连接，未确认消息由持久会话处理。
    for (;;) {
        rc = cubee_receive(c, &type, &len, c->sent + 5000);
        if (rc) goto fail;
        if ((type & 0xf7) != 0x32) break;
        if (len < 5 || c->queued == 8) {
            rc = -EPROTO;
            goto fail;
        }
        unsigned pos = c->queued;
        c->early[pos].body = malloc(len);
        if (!c->early[pos].body) {
            rc = -ENOMEM;
            goto fail;
        }
        // 先保存完整正文。主题及包号仍由统一的接收路径校验。
        memcpy(c->early[pos].body, c->rx, len);
        c->early[pos].type = type;
        c->early[pos].size = len;
        ++c->queued;
    }
    // SUBACK 必须关联本次订阅报文号。
    // 两个结果中任一降为 QoS 0 都不能通过。
    if (type != 0x90 || len != 4 || memcmp(c->rx, "\x00\x01\x01\x01", 4)) {
        rc = -EPROTO;
        goto fail;
    }
    // 连接所有权只在全部步骤完成后转移。
    // 任何中间错误都在本轮关闭。
    c->connected = true;
    *out = c;
    return 0;
fail:
    cubee_mqtt_close(&c);
    return rc;
}

// cubee_mqtt_publish 只允许一个连接的所有者串行调用。
// 报文号回绕时仍须避开所有待确认项，禁止无界积压可靠发布。
int cubee_mqtt_publish(struct cubee_mqtt *c, enum cubee_topic topic,
                       const void *payload, size_t size, unsigned qos)
{
    // 设备只可发布到四个上行。
    // 禁止发送空正文和 QoS 2。
    if (!c || !c->connected || topic < CUBEE_REQUEST || topic > CUBEE_TELEMETRY ||
        !payload || !size || size > BODY || qos > 1 || (!qos && topic != CUBEE_TELEMETRY))
        return -EINVAL;
    // QoS 0 不占确认窗口。
    // 可靠消息找到空位后才能分配报文号。
    unsigned slot = 0;
    uint8_t *body = c->tx + HEADER;
    uint8_t *p = cubee_field(body, c->topics[topic]);
    if (qos) {
        // 背压时不覆盖旧消息的状态。
        // 调用者仍持有未投递的业务请求。
        while (slot < WINDOW && c->pending[slot].id) ++slot;
        if (slot == WINDOW) return -EAGAIN;
        bool occupied;
        do {
            // 报文号零是保留值。
            // 用完非零十六位空间后从一重新开始。
            if (!++c->serial) ++c->serial;
            occupied = false;
            // 最多四个活跃编号，因此查找在有限次数内结束。
            for (unsigned i = 0; i < WINDOW; ++i)
                if (c->pending[i].id == c->serial) occupied = true;
        } while (occupied);
        p = cubee_u16(p, c->serial);
    }
    // 发布过程中只借用输入正文。
    // 传输失败后不保留可能无效的缓冲引用。
    memcpy(p, payload, size);
    int rc = cubee_packet(c, qos ? 0x32 : 0x30, (size_t)(p - body) + size);
    // 完整写入才能开始等待 PUBACK。
    // 业务响应可能在它之前到达。
    if (!rc && qos) {
        c->pending[slot].id = c->serial;
        c->pending[slot].topic = topic;
        c->pending[slot].tag = 0;
        c->pending[slot].due = c->sent + 5000;
    }
    return rc;
}

// cubee_mqtt_accept 只确认当前正在处理的报文，不提前确认后续请求。
// 业务命令的最终结果仍需独立发到 cmd/ack。
int cubee_mqtt_accept(struct cubee_mqtt *c, uint16_t packet)
{
    if (!c || !packet || packet != c->incoming) return -EINVAL;
    // 下行确认只回送本次包号。
    // 它不携带执行结果或新的业务身份。
    cubee_u16(c->tx + HEADER, packet);
    int rc = cubee_packet(c, 0x40, 2);
    // 成功后才释放当前接收区。
    // 写入异常时不能继续处理下个包。
    if (!rc) c->incoming = 0;
    return rc;
}

// cubee_dispatch 过滤保留消息、非 QoS1 交付和跨设备主题。
// 主题按长度与内容同时匹配，不能被嵌入的零字节截断。
static int cubee_dispatch(struct cubee_mqtt *c, struct cubee_message *msg, uint8_t type, size_t n)
{
    const uint8_t *p = c->rx;
    if (type == 0x40 && n == 2) {
        // 仅接受长度恰好为二的传输回执。
        // 非法包号不能释放窗口。
        uint16_t id = (uint16_t)(p[0] << 8 | p[1]);
        if (!id) return -EPROTO;
        for (unsigned i = 0; i < WINDOW; ++i) {
            if (c->pending[i].id != id) continue;
            // 交给业务层的是被确认的发布主题。
            // 零 packet 用来区分无正文的上行回执。
            *msg = (struct cubee_message){.topic=c->pending[i].topic};
            c->receipt = c->pending[i].tag;
            c->pending[i].id = 0;
            return 0;
        }
        // 未知回执不能被错配给其他请求。
        // 结束连接以便重新建立明确的状态。
        return -EPROTO;
    }
    // DUP 位可以出现，同一业务请求由上层按 reqId 去重。
    if ((type & 0xf7) != 0x32 || n < 5) return -EPROTO;
    // 主题长度不含前缀和报文号。
    // 先验证剩余空间再做减法。
    size_t name = (size_t)(p[0] << 8 | p[1]);
    if (name > n - 4 || n - 4 - name > BODY) return -EMSGSIZE;
    // 合法下行只可能属于本设备的命令或响应主题。
    // 未匹配的报文不会被确认。
    int i;
    for (i = 0; i < 2; ++i)
        if (name == strlen(c->topics[i]) && !memcmp(p+2, c->topics[i], name)) break;
    if (i == 2) return -EACCES;
    // 跳过已经验证的主题区。
    // 此时固定还剩一个完整的报文号。
    p += 2 + name;
    c->incoming = (uint16_t)(p[0] << 8 | p[1]);
    if (!c->incoming) return -EPROTO;
    // 载荷直接借用当前接收区。
    // 调用者确认后才能推进下一次读取。
    *msg = (struct cubee_message){.topic=(enum cubee_topic)i, .packet=c->incoming,
                                  .payload=p+2, .size=n-name-4};
    return 0;
}

// cubee_mqtt_read 在同一事件循环维护连接保活、传输超时和业务消息。
// 未接纳的消息防止读取区被覆盖。只有明确的空闲期限才返回 -ETIMEDOUT。
int cubee_mqtt_read(struct cubee_mqtt *c, struct cubee_message *msg, int wait_ms)
{
    if (!c || !msg || wait_ms < 1 || wait_ms > 40000 || c->incoming) return -EINVAL;
    if (c->delivered < c->queued) {
        // 恢复到统一的借用区，调用者无须区分消息到达时机。
        unsigned pos = c->delivered++;
        size_t n = c->early[pos].size;
        memcpy(c->rx, c->early[pos].body, n);
        mbedtls_platform_zeroize(c->early[pos].body, n);
        free(c->early[pos].body);
        return cubee_dispatch(c, msg, c->early[pos].type, n);
    }
    int64_t start = cubee_tick();
    if (start < 0) return -EIO;
    for (;;) {
        // 按所有未决操作中最早的截止时间等待。
        // 持续有业务流量也必须检查传输确认。
        int64_t now = cubee_tick();
        if (now < 0) return -EIO;
        int64_t due = c->ping_due ? c->ping_due : c->sent + 40000;
        for (unsigned i = 0; i < WINDOW; ++i)
            if (c->pending[i].id && c->pending[i].due < due) due = c->pending[i].due;
        // 只有发送空闲达到保活周期时才应构造心跳。
        // 未收到 PUBACK 或 PINGRESP 属于连接失效。
        if (due <= now) {
            if (c->ping_due || due < c->sent + 40000) return -EPIPE;
            int rc = cubee_packet(c, 0xc0, 0);
            if (rc) return rc;
            // 同时只能有一个未决心跳。
            // 不能靠不断发送新心跳刷新等待期限。
            c->ping_due = c->sent + 10000;
            continue;
        }
        // 业务空闲期限可能比保活更短。
        // 由上层决定是否需要重发业务请求。
        if (now >= start + wait_ms) return -ETIMEDOUT;
        if (due > start + wait_ms) due = start + wait_ms;
        uint8_t type;
        size_t n;
        // 只有完全未消费的空闲才重新检查期限。
        // 其他异常直接报告给连接所有者。
        int rc = cubee_receive(c, &type, &n, due);
        if (rc == -ETIMEDOUT) continue;
        if (rc) return rc;
        // PINGRESP 只影响保活状态。
        // 它既不能完成可靠发布也不能充当业务回复。
        if (type != 0xd0 || n) return cubee_dispatch(c, msg, type, n);
        if (!c->ping_due) return -EPROTO;
        c->ping_due = 0;
    }
}

// 通过已建立的 TLS 连接获取真实出口，避免遥测选择另一块网卡。
// 读取失败时由网络模块按显式板级接口声明处理。
const char *cubee_mqtt_local(struct cubee_mqtt *c)
{
    char *ip = NULL;
    if (!c || !c->connected || curl_easy_getinfo(c->tls,CURLINFO_LOCAL_IP,&ip)) return NULL;
    return ip;
}

// 关联刚分配的非零包号，避免两个生产者共用 ACK 主题时相互确认。
// 仅在同一线程调用，期间没有其他发布者改变 serial。
int cubee_mqtt_send(struct cubee_mqtt *c, enum cubee_topic topic, const void *data, size_t n, unsigned tag)
{
    int rc = cubee_mqtt_publish(c,topic,data,n,1);
    if (rc) return rc;
    for (unsigned i = 0; i < WINDOW; ++i) {
        if (c->pending[i].id != c->serial) continue;
        c->pending[i].tag = tag;
        return 0;
    }
    return -EPROTO;
}

// 调用者只在成功读取 PUBACK 后取标记，不能根据主题猜测先后关系。
unsigned cubee_mqtt_receipt(const struct cubee_mqtt *c) { return c->receipt; }

// 发送者先查询剩余窗口，队列饱和时继续消费下行与确认消息。
unsigned cubee_mqtt_room(const struct cubee_mqtt *c)
{
    unsigned n = 0;
    for (unsigned i = 0; i < WINDOW; ++i) n += !c->pending[i].id;
    return n;
}
