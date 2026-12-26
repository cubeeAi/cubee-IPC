// 将平台下发的观看身份与本机设备、会话、房间和实际业务用途绑定。
// 此处只验证入房参数，Token 真伪由 LiveKit 服务端校验。
// 任何本地检查失败都不能启动摄像头或连接下发的目标地址。
#define _XOPEN_SOURCE 700
#include "cubee_admission.h"
#include "json_fields.h"
#include "cubee_rtc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <mbedtls/platform_util.h>

// cubee_date 解析平台的 RFC3339 时间，保留到秒级的保守截止时间。
// 接受 Z 与显式时区，不修改进程 TZ。小数部分不能让授权跨过下一秒。
// 先核对固定位置和数字，避免时间库对缺位及非法日期自动进行修正。
static int cubee_date(const char *s, time_t *out)
{
    if (!s || strlen(s) < 20) return -EPROTO;
    // 固定十九字节日期前缀。
    // 偏移量部分单独校验，不能被当成本地时间。
    const char pattern[] = "0000-00-00T00:00:00";
    for (unsigned i = 0; i < 19; ++i) {
        if (pattern[i] == '0' ? (s[i] < '0' || s[i] > '9') : s[i] != pattern[i])
            return -EPROTO;
    }
    struct tm date = {0};
    // 读取到第十九个字节之后才允许存在小数或时区。
    // 不接受闰秒归一化。
    char *tail = strptime(s, "%Y-%m-%dT%H:%M:%S", &date);
    if (tail != s+19 || date.tm_sec > 59) return -EPROTO;
    // 小数秒可以带一至九位有效数字。
    if (*tail == '.') {
        ++tail;
        // 十进制点后至少要有一位数字。
        // 丢弃不足一秒的尾部使授权偏保守。
        size_t n = strspn(tail, "0123456789");
        if (!n || n > 9) return -EPROTO;
        tail += n;
    }
    int offset = 0;
    // 时区标识 Z 必须位于末尾。
    // 带符号的偏移也不能附加额外文本。
    if (strcmp(tail, "Z")) {
        // 时差必须以冒号分隔且同时提供小时和分钟。
        if (strlen(tail) != 6 || (tail[0] != '+' && tail[0] != '-') ||
            tail[3] != ':' || strspn(tail+1, "0123456789") != 2 ||
            strspn(tail+4, "0123456789") != 2) return -EPROTO;
        // 转换前已经确认是两位数字。
        // 此处计算的是本地墙钟相对 UTC 的偏移。
        int h = (tail[1]-'0')*10 + tail[2]-'0';
        int m = (tail[4]-'0')*10 + tail[5]-'0';
        if (h > 23 || m > 59) return -EPROTO;
        offset = (h*60 + m)*60 * (tail[0] == '-' ? -1 : 1);
    }
    // timegm 可能把二月三十日进位到三月。
    // 与原始年月日回读结果不一致时拒绝该时间。
    time_t stamp = timegm(&date);
    char actual[20];
    if (stamp < 0 || strftime(actual, sizeof(actual), "%Y-%m-%dT%H:%M:%S", &date) != 19 ||
        memcmp(actual, s, 19)) return -EPROTO;
    // 只将解析结果转成 UTC 秒，不更改摄像头的显示时区。
    *out = stamp - offset;
    return 0;
}

// cubee_session_id 与现有观看工作者共享字节约束。
// 空白字符串和 ASCII 控制字符不能作为会话身份。
static bool cubee_session_id(const char *s)
{
    // 观看槽不能由纯空白身份占据。
    // 后续遍历继续拒绝换行和其他控制字符。
    if (!s || !*s || !s[strspn(s, " ")]) return false;
    for (; *s; ++s)
        if ((unsigned char)*s < 32 || *s == 127) return false;
    return true;
}

// cubee_stop_decode 在接单前验证完整的停止信封，不接受跨用途字段。
// 与启动共用会话字节约束，避免两种命令对同一身份作出不同解释。
int cubee_stop_decode(char session[129], const struct cubee_message *msg)
{
    if (!session || !msg || msg->topic != CUBEE_COMMAND || !msg->packet ||
        !msg->payload || !msg->size || msg->size > 16384) return -EINVAL;
    static const char *const keys[] = {"schemaVersion","reqId","type","ts","payload"};
    static const char *const params[] = {"sessionId"};
    yyjson_doc *doc = yyjson_read((const char *)msg->payload,msg->size,0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *body = yyjson_obj_get(root,"payload");
    const char *id = cubee_text(body,"sessionId",128);
    const char *request = cubee_text(root,"reqId",256);
    int rc = -EPROTO;
    // 停止指令只影响精确匹配的直播。
    // 命令身份与会话身份独立验证，不能用其中任意一个代替另一个。
    if (cubee_fields(root,keys,5) && cubee_fields(body,params,1) &&
        yyjson_get_uint(yyjson_obj_get(root,"schemaVersion")) == 1 &&
        (yyjson_equals_str(yyjson_obj_get(root,"type"),"stopLive") ||
         yyjson_equals_str(yyjson_obj_get(root,"type"),"stopPlayback")) && cubee_seconds(root) &&
        request && *request && cubee_session_id(id)) {
        memcpy(session,id,strlen(id)+1);
        rc = 0;
    }
    yyjson_doc_free(doc);
    return rc;
}

// cubee_watch_codec 未声明能力时使用 AVC，声明同时支持两种编码时优先 HEVC。
// 不接受 null、超长列表或未知编解码器，避免设备和观看者各自采取不同回退。
static int cubee_watch_codec(yyjson_val *body, uint8_t *kind)
{
    // 老版本请求没有能力字段，沿用现有 AVC 行为。
    *kind = CUBEE_FRAME_H264;
    yyjson_val *v = yyjson_obj_get(body, "supportedVideoCodecs");
    if (!v) return 0;
    // 字段存在时需要明确列表，不能把 null 解释成无约束。
    if (!yyjson_is_arr(v) || yyjson_arr_size(v) > 2) return -EPROTO;
    size_t idx, count;
    yyjson_val *codec;
    // 任一未知编码都拒绝本轮。
    // 即使已经发现 HEVC 也要检查剩余元素。
    yyjson_arr_foreach(v, idx, count, codec) {
        if (yyjson_equals_str(codec, "h265")) *kind = CUBEE_FRAME_H265;
        else if (!yyjson_equals_str(codec, "h264")) return -EPROTO;
    }
    return 0;
}

// cubee_watch_credentials 只复制当前请求所需的短期凭据。
// 回放的 source、storageId、channel 和 audioAllowed 不属于直播合同。
// 不能用 Viewer 传入的 URL 或 JWT 声明替代已经核对的设备身份。
static int cubee_watch_credentials(struct cubee_watch *w, yyjson_val *conn, const char *ca)
{
    // 列出原合同中可能存在的字段。
    // 用途相关的限制在通用字段检查之后单独处理。
    static const char *const fields[] = {"sessionId","room","identity","livekitUrl","token",
        "expiresAt","purpose","viewerIdentity","activeUntil","source","storageId","channel","audioAllowed","direct"};
    // 房间、设备和 session 三项必须同时匹配。
    // 不能从授权正文推测本地设备编号。
    if (!cubee_fields(conn, fields, sizeof(fields)/sizeof(*fields)) ||
        !yyjson_equals_str(yyjson_obj_get(conn, "sessionId"), w->session) ||
        !yyjson_equals_str(yyjson_obj_get(conn, "room"), w->room) ||
        !yyjson_equals_str(yyjson_obj_get(conn, "identity"), w->identity)) return -EPROTO;
    // 允许旧消息省略 purpose。只要提供，就必须仍然是直播。
    const char *purpose = cubee_text(conn, "purpose", 16);
    if (w->playback) {
        // 本地回放只能访问传入的 sd0 和零号通道。所有时间均须带三位毫秒。
        yyjson_val *channel=yyjson_obj_get(conn,"channel"),*audio=yyjson_obj_get(conn,"audioAllowed");
        const char *viewer=cubee_text(conn,"viewerIdentity",256);
        if (!purpose || strcmp(purpose,"playback") ||
            !yyjson_equals_str(yyjson_obj_get(conn,"source"),"local") ||
            !yyjson_equals_str(yyjson_obj_get(conn,"storageId"),"sd0") ||
            !yyjson_is_uint(channel) || yyjson_get_uint(channel) || !yyjson_is_bool(audio) ||
            !viewer || !*viewer || strncmp(viewer,"viewer:",7) || strspn(viewer+7,"0123456789")>20 ||
            !cubee_playback_utc(cubee_text(conn,"expiresAt",24))) return -EPROTO;
        w->scope.until_us=cubee_playback_utc(cubee_text(conn,"activeUntil",24));
        if (!w->scope.until_us) return -EPROTO;
        strcpy(w->scope.viewer,viewer);
        // 入房授权只定义是否允许申请音频。
        // 实际开启还要检查文件音轨和解码器。
        w->scope.audio=yyjson_get_bool(audio);
    } else {
    if (yyjson_obj_get(conn, "purpose") && (!purpose || (*purpose && strcmp(purpose, "live"))))
        return -EPROTO;
    // 回放的通道零同样是显式的通道声明。
    // 不能把数字零当作字段缺失。
    if ((yyjson_obj_get(conn,"source") && !yyjson_equals_str(yyjson_obj_get(conn,"source"), "")) ||
        (yyjson_obj_get(conn,"storageId") && !yyjson_equals_str(yyjson_obj_get(conn,"storageId"), "")) ||
        yyjson_obj_get(conn,"channel") || yyjson_obj_get(conn,"audioAllowed")) return -EPROTO;
    // 直播允许省略指定观看者。若提供则须属于当前会话，不能因此授予音频。
    }
    const char *viewer = cubee_text(conn, "viewerIdentity", 512);
    // 区分没有指定观看者和指定了非法类型。
    // 后者不能退化为向所有观看者开放。
    if (yyjson_obj_get(conn, "viewerIdentity") && !viewer) return -EPROTO;
    if (viewer && *viewer) {
        if (strncmp(viewer,"viewer:",7)) return -EACCES;
        // 只解析身份约定中的数字部分。
        // 剩余会话名允许自身包含冒号，必须整体比较。
        size_t digits = strspn(viewer+7, "0123456789");
        if (!digits || viewer[7+digits] != ':' || strcmp(viewer+8+digits, w->session)) return -EACCES;
    }
    // 长度上限与 WSS 握手入口保持一致。
    // 凭据过长时不能静默截断签名。
    const char *url = cubee_text(conn, "livekitUrl", 2048);
    const char *token = cubee_text(conn, "token", 8192);
    if (!url || !token) return -EPROTO;
    // 只做三段式结构检查，既不提取签名中的声明，也不在设备上自行签发。
    const char *dot = strchr(token, '.');
    if (!dot || dot == token) return -EPROTO;
    // 必须恰好有两个分隔点。
    // 三段中的任一空段都不是有效的入房凭据。
    const char *end = strchr(dot+1, '.');
    if (!end || end == dot+1 || !end[1] || strchr(end+1, '.')) return -EPROTO;
    // 平台默认使用短期 Token。
    // 超过三分钟窗口的授权不能被用作长期身份。
    time_t now = time(NULL), expires = 0, active = 0;
    if (now < 0 || cubee_date(cubee_text(conn, "expiresAt", 48), &expires) || expires > now+180)
        return -EPROTO;
    // 过期与非法字段分开返回，便于主控给出准确失败原因。
    if (expires <= now) return -ETIMEDOUT;
    // activeUntil 与入房期限的含义不同。前者失效时需要终止已建立的观看。
    const char *until = cubee_text(conn, "activeUntil", 48);
    // 未提供独立观看时限时保留零值。
    // 显式提供但类型错误仍然拒绝。
    if (yyjson_obj_get(conn, "activeUntil") && !until) return -EPROTO;
    if (until && *until) {
        if (cubee_date(until, &active)) return -EPROTO;
        if (active <= now) return -ETIMEDOUT;
    }
    // 在建立任何设备端点前拒绝明文或不受支持的信令地址。
    if (cubee_rtc_validate(url, token, expires, ca)) return -EPROTO;
    // 信任根只取本机配置，远程消息不能改变证书验证策略。
    // 复制到独占内存后可释放外部 JSON 文档。
    // 指针只向本次观看对象内部回指。
    memcpy(w->url, url, strlen(url)+1);
    memcpy(w->token, token, strlen(token)+1);
    w->auth = (struct cubee_admission){.url=w->url, .token=w->token, .room=w->room,
        .identity=w->identity, .session=w->session, .ca=ca, .expires=expires, .active_until=active};
    // 直连只消费平台指定的观看者，不能用客户端信令补齐身份。
    // 回放和导出没有接入这一媒体分支。
    yyjson_val *direct=yyjson_obj_get(conn,"direct");
    if (!direct) return 0;
    // 必须显式声明版本，未知字段和非法类型不能按空配置处理。
    // 新字段的身份长度上限与房间控制入口保持一致。
    static const char *const keys[]={"version","stun"};
    if (w->playback || !viewer || !*viewer || strlen(viewer)>256 ||
        !cubee_fields(direct,keys,2) || !yyjson_is_uint(yyjson_obj_get(direct,"version")) ||
        yyjson_get_uint(yyjson_obj_get(direct,"version"))!=1) return -EPROTO;
    // 空串表示仅使用主机候选。明确禁止从 SDP 取得中继或发现服务。
    // 数字 IPv4 不会使媒体工作者阻塞在 DNS 查询上。
    const char *stun=cubee_text(direct,"stun",31);
    if (!stun) return -EPROTO;
    if (*stun) {
        if (strncmp(stun,"stun:",5)) return -EPROTO;
        // 只允许单个地址和端口，用户名、路径和查询参数都不属于该结构。
        // 先限制输入宽度，后续数值转换不会超过目标平台的 long。
        const char *port=strchr(stun+5,':');
        char host[INET_ADDRSTRLEN]={0};
        struct in_addr ip;
        if (!port || port-stun-5>=INET_ADDRSTRLEN || port[1]=='0' ||
            strlen(port+1)>5 || strspn(port+1,"0123456789")!=strlen(port+1)) return -EPROTO;
        memcpy(host,stun+5,(size_t)(port-stun-5));
        long n=strtol(port+1,NULL,10);
        if (n<1024 || n>65535 || inet_pton(AF_INET,host,&ip)!=1) return -EPROTO;
        // 平台和设备对保留地址的约束保持一致，允许明确配置的内网网关。
        unsigned first=ntohl(ip.s_addr)>>24;
        if (!first || first==127 || first>=224) return -EPROTO;
        strcpy(w->auth.direct_stun,stun);
    }
    // 最后才标记已授权，前置失败时不能留下可用目标。
    strcpy(w->auth.direct_viewer,viewer);
    return 0;
}

// cubee_watch_release 清空独占身份区。它不持有本地 CA 文件名的所有权。
void cubee_watch_release(struct cubee_watch **watch)
{
    if (!watch || !*watch) return;
    // 先擦除授权再归还堆空间，避免后一次分配保留之前的密钥内容。
    mbedtls_platform_zeroize(*watch, sizeof(**watch));
    free(*watch);
    *watch = NULL;
}

// cubee_watch_decode 仅接受设备 cmd 主题上经过 MQTT 层校验的完整 QoS 1 下行。
// 从本地 device 和业务 session 构造期望房间，并在连接前核对服务端授权。
// 解码错误不产生部分可用的观看对象，连接授权不能被自动复用于下一条命令。
int cubee_watch_decode(struct cubee_watch **out, const struct cubee_message *msg,
                       const char *device, const char *ca)
{
    // 即使上层已经过滤主题，也要阻止错误地将响应或传输确认作为观看命令。
    // 设备编号约束与 MQTT 主题生成处一致。
    if (!out || *out || !msg || msg->topic != CUBEE_COMMAND || !msg->packet ||
        !msg->payload || !msg->size || msg->size > 16384 || !device || !*device ||
        strnlen(device,129) > 128 ||
        device[strspn(device, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")])
        return -EINVAL;
    // 对信封和业务参数分别设置允许的字段列表。
    // 支持旧客户端省略编码能力。
    static const char *const envelope[] = {"schemaVersion","reqId","type","ts","payload","mediaConnection"};
    static const char *const params[] = {"sessionId","supportedVideoCodecs"};
    static const char *const playback_keys[]={"sessionId","source","storageId","channel","initialPlayback"};
    // 解码器按字节长度处理输入。
    // 不依赖 MQTT 正文末尾存在零字节。
    yyjson_doc *doc = yyjson_read((const char *)msg->payload, msg->size, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *body = yyjson_obj_get(root, "payload");
    // 两个标识分别对应操作和会话。
    // 多次不同操作可以指向同一次观看。
    const char *request = cubee_text(root, "reqId", 256);
    const char *session = cubee_text(body, "sessionId", 128);
    int rc = -EPROTO;
    struct cubee_watch *w = NULL;
    bool playback=yyjson_equals_str(yyjson_obj_get(root,"type"),"startPlayback");
    // 请求信封不能伪装成 ACK，也不能夹入未定义的媒体选项。
    // 消息版本、时间和类型必须先通过通用约束。
    // 之后才能接触短期授权。
    if (!cubee_fields(root, envelope, sizeof(envelope)/sizeof(*envelope)) ||
        !(playback ? cubee_fields(body,playback_keys,5) : cubee_fields(body,params,2)) || !request || !*request ||
        !cubee_session_id(session) || !cubee_seconds(root) ||
        yyjson_get_uint(yyjson_obj_get(root, "schemaVersion")) != 1 ||
        (!playback && !yyjson_equals_str(yyjson_obj_get(root, "type"), "startLive"))) goto done;
    // 在校验业务外层后才分配观看对象。
    // 不根据不受信任的长度扩大对象。
    w = calloc(1, sizeof(*w));
    if (!w) {
        rc = -ENOMEM;
        goto done;
    }
    // 业务标识已分别限制为二百五十六及一百二十八字节。
    // 复制时一并带上结束符。
    memcpy(w->request, request, strlen(request)+1);
    memcpy(w->session, session, strlen(session)+1);
    // 不能接受 Token 自己指定的任意房间和本地参与者标识。
    int n = snprintf(w->identity, sizeof(w->identity), "device:%s", device);
    int m = snprintf(w->room, sizeof(w->room), "ipc/%s/%s", device, session);
    // 即使两个身份由本机生成也要检查截断。
    // 只比较完整的预期房间名。
    if (n < 0 || m < 0 || (size_t)n >= sizeof(w->identity) || (size_t)m >= sizeof(w->room))
        goto done;
    // 先确认可协商的媒体格式，再将授权字段复制进最终对象。
    if (playback) {
        // 回放入口先验证本机选择，再独立核对平台签发的授权范围。
        const char *storage=cubee_text(body,"storageId",32);
        yyjson_val *channel=yyjson_obj_get(body,"channel");
        // 回放会话名有单独的长度上限。
        // 校验逻辑不依赖本机相机当前是否启用。
        if (strlen(session)>80 || !yyjson_equals_str(yyjson_obj_get(body,"source"),"local") ||
            !storage || !*storage || !yyjson_is_uint(channel) || yyjson_get_uint(channel)>15) goto done;
        if (strcmp(storage,"sd0")) { rc=-ENODEV; goto done; }
        if (yyjson_get_uint(channel)) { rc=-ENOTSUP; goto done; }
        yyjson_val *initial=yyjson_obj_get(body,"initialPlayback");
        if (initial) {
            static const char *const names[]={"recordingId","positionAt"};
            const char *recording=cubee_text(initial,"recordingId",256);
            if (!cubee_fields(initial,names,2) || !cubee_playback_id(recording)) goto done;
            w->scope.at_us=cubee_playback_utc(cubee_text(initial,"positionAt",24));
            if (!w->scope.at_us) goto done;
            strcpy(w->scope.id,recording);
        }
        w->playback=true;
        rc=0;
    } else rc = cubee_watch_codec(body, &w->kind);
    if (!rc) rc = cubee_watch_credentials(w, yyjson_obj_get(root,"mediaConnection"), ca);
done:
    // 任何错误都不能让借用指针越过文档生命周期。
    // 只有完整建立的对象才交给调用者。
    yyjson_doc_free(doc);
    if (rc) cubee_watch_release(&w);
    else *out = w;
    return rc;
}
