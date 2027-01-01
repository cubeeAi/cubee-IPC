// 仅房间工作者修改直连状态。原连接全程承载控制和语音，
// 也提供切回时所需的已发布视频轨道，避免再次入房、签发或编码。
#include "direct.h"
#include "cubee_signal.h"
#include "peer.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// 小报文适应嵌入式可靠通道。完整 SDP 只在协商期间驻留。
// 增量候选只经本次固定配对的短连接，或原房间的定向数据通道。
// 上限按每方向分别计算。最后一片携带正文，整除时也无需空包。
// 考虑真实房间内身份、主题和 protobuf 开销，不能直接用媒体 MTU 切片。
enum { CUBEE_SLICE=600, CUBEE_SDP=8192, CUBEE_ICE_MAX=12, CUBEE_ACTIVE_WAIT=2000, CUBEE_DUAL_WAIT=2500 };
// OFF 是终态，失败后不在弱网中反复消耗设备资源。
// DUAL 等待真实播放确认，只有 DIRECT 可以抑制原轨道的视频帧。
enum cubee_path { CUBEE_IDLE, CUBEE_OFFER, CUBEE_CONNECTING, CUBEE_DUAL, CUBEE_DIRECT, CUBEE_OFF };

// 同一板卡最多增加一条连接。其余观看会话的 SFU 轨道各自独立。
// 释放失败时仍占用名额，防止重复分配尚未回收的传输资源。
static atomic_flag cubee_busy=ATOMIC_FLAG_INIT;

// 初始状态由 calloc 设为 IDLE，只有名册确认、轨道发布和终端探测后才能协商。
// 每个观看拥有独立上下文，只有板级直连名额在不同工作者之间共享。
struct cubee_direct {
    // 房间寿命覆盖本对象。peer 只拥有直连视频发送器。
    struct cubee_room *room;
    struct cubee_publisher *peer;
    // 接管后的短连接同样只由房间工作者使用，不能从第二个入口补齐半份 SDP。
    struct cubee_signal *signal;
    bool early, leased, standalone;
    int64_t retry_key;
    // 观看者来自服务端授权，SID 取自房间名册。
    // track 和 attempt 共同隔离迟到的控制与历史候选。
    // 身份和轨道上限与房间固定数组一致，空 SID 表示尚未确认名册。
    // 尝试号对应终端生成的 16 字节安全随机数，小写十六进制表示。
    char viewer[257], sid[32], track[64], attempt[33], stun[32];
    // 格式从首次编码输出复制，不能依赖客户端声明。
    // AVC 使用 SPS 的三个字节协商 profile-level-id。
    // HEVC 无需填写 AVC 参数，保留原编码类型和实际宽高。
    char profile[7];
    uint16_t width, height;
    uint8_t kind;
    enum cubee_path path;
    // 期限均为本机单调时钟毫秒。远端不能延长协商窗口。
    int64_t deadline, probe_at;
    // 一个临时缓冲同时承担双向 SDP 的存储，length 不含结尾的零。
    // 远端描述交给 SDK 后释放，不为后续候选保留空间。
    char *answer;
    size_t length;
    // 健康消息只允许解码计数前进。重复消息不能续期。
    unsigned local, remote, decoded;
    // owns 从申请名额持续到 SDK 回调退出。
    // key 只消费一次，wait_key 与 restore 分别把守直连和原轨的首帧。
    bool owns, key, restore, wait_key;
    // JOINED 时消息可能已送达，但直到收到 ACTIVE 才允许交换候选。
    bool active;
    // 仅在终态启动一次。离房时等待该线程，确保回调不越过房间寿命。
    pthread_t cleanup;
    bool cleaning;
    int cleanup_result;
};

// cubee_direct_new 只保存轻量策略，不创建候选、套接字或第二个编码器。
// 内存紧张时上层继续按原方式单路发送。
struct cubee_direct *cubee_direct_new(struct cubee_room *room,const struct cubee_admission *a,
                                      const struct cubee_frame *frame,const char *profile)
{
    struct cubee_direct *d=calloc(1,sizeof(*d));
    if (!d) return NULL;
    d->room=room;
    // 格式来自通过检查的初始恢复点，不需要延长采集帧寿命。
    d->kind=frame->kind;
    d->width=frame->width;
    d->height=frame->height;
    strcpy(d->profile,profile);
    // 两个字段已经在设备接纳入口校验，来源为同一份观看授权。
    strcpy(d->viewer,a->direct_viewer);
    strcpy(d->stun,a->direct_stun);
    return d;
}

// cubee_direct_send 只向本次授权指定身份发送，绝不广播地址或证书指纹。
// kind 是固定的内部常量。SDP 保留换行，长度按字节计算。
static int cubee_direct_send(struct cubee_direct *d,const char *kind,const char *body,size_t n)
{
    char packet[768];
    // 头部还包含尝试号、轨道、类型和三个换行。
    // 不能把末尾被截断的分片误作完整描述。
    int len=snprintf(packet,sizeof(packet),"%s\n%s\n%s\n%.*s",
                     d->attempt,d->early ? "early" : d->track,kind,(int)n,body);
    if (len<0 || (size_t)len>=sizeof(packet)) return -EMSGSIZE;
    // 只将协商和早期取消放入临时信令。进入双发后仍由原房间进行控制。
    if (d->standalone && !d->signal) return -ENOTCONN;
    if (d->early && d->signal)
        return cubee_signal_send(d->signal,(uint8_t *)packet,(size_t)len);
    // 房间发送接口会再次检查名册，所有主题共享底层连续序号。
    return cubee_room_data(d->room,d->viewer,CUBEE_DIRECT_TOPIC,(uint8_t *)packet,(size_t)len);
}

// cubee_direct_release 等底层回调完全退出后再归还板级名额。
// 未取得名额的观看不能清除其他观看的标志。
static int cubee_direct_release(struct cubee_direct *d)
{
    free(d->answer);
    d->answer=NULL;
    // SDK 的关闭和释放可以独立失败，剩余指针决定是否仍持有回调。
    int rc=cubee_publisher_close(&d->peer);
    if (d->owns && !d->peer) {
        d->owns=false;
        atomic_flag_clear(&cubee_busy);
    }
    return rc;
}

// cubee_direct_cleanup 独占终态的 peer、answer 和 owns，避免 SDK 关闭阻塞采集。
// 工作线程不读房间、状态机或恢复标志。房间线程只在 join 后再检查释放结果。
static void *cubee_direct_cleanup(void *arg)
{
    struct cubee_direct *d=arg;
    d->cleanup_result=cubee_direct_release(d);
    return NULL;
}

// cubee_direct_stop 撤销抑制后必须从关键帧恢复。
// 网络异常时客户端可能收不到通知，终端还有独立的停帧检测。
// 旧发送器退出期间原轨可以持续发送新帧，不会因采集队列溢出再等一个 GOP。
void cubee_direct_stop(struct cubee_direct *d)
{
    if (!d || d->path==CUBEE_OFF) return;
    // 协商和双发期间原轨的参考链仍完整，不需要主动跳帧。
    // 只有已经停发的 SFU 才需要在恢复之前等待新的 IDR。
    // 仅记录阶段、候选数量和最后一次确认进度，不记录身份、地址或 SDP。
    if (*d->attempt) fprintf(stderr,"direct stop phase=%d candidates=%u/%u decoded=%u\n",
                             d->path,d->local,d->remote,d->decoded);
    d->restore=d->path==CUBEE_DIRECT;
    d->key=d->restore;
    d->path=CUBEE_OFF;
    // 先封闭再通知。对端离房时定向发送可能失败，不能改成广播。
    if (*d->attempt && cubee_direct_send(d,"restoring","",0))
        fprintf(stderr,"direct restore notification unavailable\n");
    cubee_signal_close(&d->signal);
    // OFF 之后，收包、反馈、帧投递和定时检查均不再访问直连发送器。
    // 未建立连接时无需线程。线程创建失败则保持名额，离房时同步回收。
    if (!d->peer) {
        if (cubee_direct_release(d)) fprintf(stderr,"direct cleanup pending\n");
    } else if (!pthread_create(&d->cleanup,NULL,cubee_direct_cleanup,d)) {
        d->cleaning=true;
    } else {
        fprintf(stderr,"direct cleanup deferred to room close\n");
    }
}

// cubee_direct_close 离房时不再发送通知，也无需等待新的摄像头输出。
// 调用者在无法释放时保留房间句柄。
int cubee_direct_close(struct cubee_direct **handle)
{
    struct cubee_direct *d=*handle;
    if (!d) return 0;
    cubee_signal_close(&d->signal);
    // 尚未取得回收线程的退出结果时不可释放上下文或重复关闭。
    int rc=0;
    if (d->cleaning) {
        int error=pthread_join(d->cleanup,NULL);
        if (error) return -error;
        d->cleaning=false;
        rc=d->cleanup_result;
    } else {
        // 直接离房、线程创建失败以及上次关闭仍保有句柄时走同步路径。
        rc=cubee_direct_release(d);
    }
    if (!d->peer) {
        free(d);
        *handle=NULL;
    }
    return rc;
}

// cubee_direct_copy 借用 SDK 回调当次的字符串，拒绝截断。
// 保留尾部零供下一步按片读取。
static int cubee_direct_copy(char *sdp,uint8_t *buf,size_t cap,size_t *size)
{
    *size=strlen(sdp);
    if (!*size || *size>=cap) return -EMSGSIZE;
    memcpy(buf,sdp,*size+1);
    return 0;
}

// cubee_direct_offer 只由有效 probe 触发。直连完全独立于房间的 TURN 配置。
// 同一临时区先存本地 Offer 后拼接 Answer，不随候选数量增长。
static int cubee_direct_offer(struct cubee_direct *d,int64_t now)
{
    // 板上名额竞争失败属于正常降级，其他房间仍能独立观看。
    // 不排队，防止旧观看请求在用户换页后才开始协商。
    if (atomic_flag_test_and_set(&cubee_busy)) return -EBUSY;
    d->owns=true;
    // 不复制 SFU 的 ICE 配置，避免无意启用 TURN。
    // 空列表仍能通过本机候选完成局域网协商。
    struct cubee_ice_config ice={.video_only=true};
    if (*d->stun) {
        ice.count=1;
        ice.servers[0].url=d->stun;
    }
    d->answer=malloc(CUBEE_SDP+1);
    if (!d->answer) return -ENOMEM;
    // 不创建麦克风发送器和业务数据通道。
    // 建连失败时可能留下仍需执行关闭的句柄，由统一终止入口收口。
    int rc=cubee_peer_open(&d->peer,d->kind,d->width,d->height,false,&ice,d->profile);
    size_t n=0;
    // 本地描述生效即开始收集，无需等待 STUN 超时才发送第一片。
    if (!rc) rc=cubee_peer_offer(d->peer,true,cubee_direct_copy,(uint8_t *)d->answer,CUBEE_SDP+1,&n);
    // 可靠有序通道中最后一片明确标记结束，不依赖换行或短片推测。
    for (size_t off=0;!rc && off<n;off+=CUBEE_SLICE) {
        size_t left=n-off;
        bool last=left<=CUBEE_SLICE;
        rc=cubee_direct_send(d,last ? "offerEnd" : "offer",d->answer+off,last ? left : CUBEE_SLICE);
    }
    d->path=CUBEE_OFFER;
    // 协商预算从收到探测开始计算，分片和初始化时间也计入。
    d->deadline=now+8000;
    return rc;
}

// cubee_direct_candidate 只允许单视频组件的 UDP IPv4 地址。
// 不允许候选带入 JSON 控制字符、域名、回环、多播或转发地址。
// 不把陌生扩展交给 SDK 重新解释，规范化为必要的八个字段。
static int cubee_direct_candidate(struct cubee_direct *d,const char *s)
{
    char foundation[33], transport[4], priority[11], address[16], port[6], type[6];
    int end=0;
    // 先限制次数，随后按固定字符集和宽度解析必要字段。
    // 只接受单组件，拒绝混入其他媒体或端口的候选。
    if (++d->remote>CUBEE_ICE_MAX ||
        sscanf(s,"candidate:%32[a-zA-Z0-9+/] 1 %3s %10[0-9] %15[0-9.] %5[0-9] typ %5s%n",
               foundation,transport,priority,address,port,type,&end)!=6 || !end ||
        (s[end] && s[end]!=' ') || strcasecmp(transport,"udp") ||
        (strcmp(type,"host") && strcmp(type,"srflx"))) return -EPROTO;
    // inet_pton 只处理完整数字地址，不调用名称服务器。
    // 端口和优先级在传给核心前就必须落在相应整数范围中。
    struct in_addr ip;
    long n=strtol(port,NULL,10);
    if (inet_pton(AF_INET,address,&ip)!=1 || n<1024 || n>65535 ||
        strtoull(priority,NULL,10)>UINT32_MAX) return -EPROTO;
    unsigned first=ntohl(ip.s_addr)>>24;
    if (!first || first==127 || first>=224) return -EPROTO;
    // KVS 的增量接口接受 RTCIceCandidateInit，mid 固定对应首个媒体段。
    // 只回写数字与固定标记，避免二次解析未经约束的候选扩展。
    char json[256];
    int len=snprintf(json,sizeof(json),"{\"candidate\":\"candidate:%s 1 udp %s %s %ld typ %s\","
                     "\"sdpMid\":\"0\",\"sdpMLineIndex\":0}",foundation,priority,address,n,type);
    if (len<0 || (size_t)len>=sizeof(json)) return -EOVERFLOW;
    return cubee_peer_candidate(d->peer,json);
}

// cubee_direct_answer 只接受单个可接收视频段。
// 端侧拒绝硬件编码参数时会返回零端口，必须立即保持 LiveKit。
// 候选单独交换，禁止完整 SDP 绕过增量地址检查。
static int cubee_direct_answer(struct cubee_direct *d,const char *body,bool last)
{
    size_t n=strlen(body);
    // 用剩余容量做比较再复制，额外一个字节始终留给结束符。
    // 非末片必须完整，不能用大量极小报文规避分片预算。
    if (!n || (!last && n!=CUBEE_SLICE) || n>CUBEE_SDP-d->length) return -EPROTO;
    memcpy(d->answer+d->length,body,n+1);
    d->length+=n;
    if (!last) return 0;
    // 第一段必须是视频，与候选媒体索引零一致。
    char *m=strstr(d->answer,"\nm=");
    // 本版本 KVS 即使没有打开数据通道也生成 SCTP 媒体段。
    // 仅允许该可选段跟在视频之后，不在其上注册任何业务处理器。
    char *extra=m ? strstr(m+1,"\nm=") : NULL;
    if (extra && (strncmp(extra,"\nm=application ",15) || strstr(extra+1,"\nm="))) return -EPROTO;
    if (strncmp(d->answer,"v=0\r\n",5) || !m || strncmp(m,"\nm=video ",9) || m[9]=='0' ||
        !strstr(m,"\na=recvonly\r\n") ||
        strstr(d->answer,"candidate:")) return -EPROTO;
    // 远端描述由 SDK 同步复制，不再借用应答缓冲。
    // 此时仍需要等待底层 ICE、DTLS 完成才能发送。
    int rc=cubee_peer_answer(d->peer,d->answer);
    free(d->answer);
    d->answer=NULL;
    d->path=CUBEE_CONNECTING;
    return rc;
}

// cubee_direct_receive 对固定头只切三次，第四段包含原始 SDP 换行。
// 未匹配的历史尝试直接丢弃。只有指定观看者能发起本房间唯一一次协商。
// 消息由调用者独占，消费后不再传给语音协议。
static void cubee_direct_parse(struct cubee_direct *d,uint8_t *bytes,size_t size,int64_t now,bool early)
{
    if ((d->standalone && !early) || d->path==CUBEE_OFF || size>768 || memchr(bytes,0,size)) return;
    bytes[size]=0;
    char *id=(char *)bytes;
    // 不接受缩写的尝试号。只有固定字母表的正文才允许进入关联判断。
    char *track=strchr(id,'\n');
    if (!track || track-id!=32 || strspn(id,"0123456789abcdef")!=32) return;
    *track++=0;
    char *kind=strchr(track,'\n');
    if (!kind) return;
    *kind++=0;
    // 保留最后分隔符以后的全部字符，避免破坏 SDP 的 CRLF 边界。
    char *body=strchr(kind,'\n');
    if (!body) return;
    *body++=0;
    size_t n=strlen(body);
    // 匹配的是本房间的发布回执，对方不能通过正文指定其他轨道。
    if (n>CUBEE_SLICE || strcmp(track,(early || d->early) ? "early" : d->track)) return;
    // 只有本次授权配对产生的探测才能抢先进入。后续房间通道只允许控制。
    if (*d->attempt && early!=d->early && (early || (!strcmp(kind,"ice") ||
        !strcmp(kind,"answer") || !strcmp(kind,"answerEnd")))) return;
    if (d->path==CUBEE_IDLE) {
        // 只有空载荷探测能够申请资源，重复探测不会重建连接。
        if (*d->attempt) {
            // 已保留一轮探测。重复消息不得刷新截止时间，原轮次取消仍须生效。
            if (!n && !strcmp(id,d->attempt) && !strcmp(kind,"fallback")) cubee_direct_stop(d);
            return;
        }
        // 独立租约只能从平台完成双端配对的加密连接取得，禁止房间消息伪造。
        if (n) return;
        if (d->standalone) {
            if (!early || (strcmp(kind,"probe2") && strcmp(kind,"probe"))) {
                cubee_direct_stop(d);
                return;
            }
            d->leased=!strcmp(kind,"probe2");
        } else if (strcmp(kind,"probe")) return;
        d->early=early;
        if (!early) cubee_signal_close(&d->signal);
        strcpy(d->attempt,id);
        d->probe_at=now;
        // 探测可能早于名册的 ACTIVE 更新。仅保留尝试号，不缓存整包。
        // 该窗口也计入八秒协商总预算，原房间继续正常发送。
        d->deadline=now+CUBEE_ACTIVE_WAIT;
        if ((early || d->active) && cubee_direct_offer(d,now)) cubee_direct_stop(d);
        return;
    }
    // 进入应答阶段以后不能再换用另一个尝试号。
    if (strcmp(id,d->attempt)) return;
    // 切回请求在协商、短时双发和稳定直连阶段均有效。
    // 迟到的 commit 不能撤销已进入的终态。
    if (!strcmp(kind,"fallback") && !n) {
        fprintf(stderr,"direct viewer fallback after_ms=%lld\n",(long long)(now-d->probe_at));
        cubee_direct_stop(d);
    } else if (d->path==CUBEE_OFFER && (!strcmp(kind,"answer") || !strcmp(kind,"answerEnd"))) {
        // 任意片失败都要放弃整份应答，不能拼入下一轮描述。
        if (cubee_direct_answer(d,body,!strcmp(kind,"answerEnd"))) cubee_direct_stop(d);
    } else if (d->path>=CUBEE_CONNECTING && !strcmp(kind,"ice")) {
        // 仅在远端描述已提交后接收独立候选，避免增加板端等待队列。
        if (cubee_direct_candidate(d,body)) cubee_direct_stop(d);
    } else if (d->path==CUBEE_DUAL && (d->leased || d->active) && !d->wait_key && !strcmp(kind,"commit") && !n && now<d->deadline) {
        // 此时终端已经显示直连纹理。回执发送失败即撤销抑制。
        d->path=CUBEE_DIRECT;
        // 为确认到达和第一条健康消息返回预留往返时间。
        d->deadline=now+2000;
        if (cubee_direct_send(d,"direct","",0)) cubee_direct_stop(d);
        else fprintf(stderr,"direct committed after_ms=%lld\n",(long long)(now-d->probe_at));
    } else if (d->path==CUBEE_DIRECT && !strcmp(kind,"health") &&
               n && n<=9 && strspn(body,"0123456789")==n) {
        // 九位十进制足以覆盖单次观看，板端解析不会溢出。
        // 健康时间取本机时钟，远端不能指定下一次截止时间。
        unsigned decoded=(unsigned)strtoul(body,NULL,10);
        if (decoded>d->decoded) {
            if (!d->decoded) fprintf(stderr,"direct first health after_ms=%lld\n",(long long)(now-d->probe_at));
            d->decoded=decoded;
            d->deadline=now+2000;
            // 回执使两端均能识别半开连接。没有新解码进度不得续期。
            if (d->leased && cubee_direct_send(d,"alive","",0)) cubee_direct_stop(d);
        }
    }
}

// 房间消息只来自实际名册中已校验的身份。早期探测不能冒充原房间消息。
void cubee_direct_receive(struct cubee_direct *d,struct cubee_user_data *msg,int64_t now)
{
    if (!*d->sid || strcmp(d->viewer,msg->sender)) return;
    cubee_direct_parse(d,msg->body,msg->size,now,false);
}

// 每轮最多处理一份应答和一次候选突发，不会持续占用采集线程。
// 原通道已经开始协商时关闭迟到的短连接。未收到授权探测时断开仍允许旧终端使用房间。
void cubee_direct_poll(struct cubee_direct *d,struct cubee_signal **incoming,uint8_t *buf,int64_t now)
{
    if (*incoming) {
        if (d->path==CUBEE_IDLE && !*d->attempt) {
            d->signal=*incoming;
            *incoming=NULL;
        } else cubee_signal_close(incoming);
    }
    for (unsigned i=0;d->signal && i<8;i++) {
        size_t n=0;
        int rc=cubee_signal_read(d->signal,buf,&n,1);
        if (rc==-ETIMEDOUT) break;
        if (rc) {
            cubee_signal_close(&d->signal);
            if (d->standalone || (d->early && d->path<CUBEE_CONNECTING)) cubee_direct_stop(d);
            break;
        }
        cubee_direct_parse(d,buf,n,now,true);
    }
}

static void cubee_direct_advance(struct cubee_direct *d,int64_t now);

// SFU 仍在完成 ICE，直连已经具备独立的应答和候选通道。
// 名册一旦提供身份就绑定 SID，此后离房、权限变化与多人入房均立即撤销。
bool cubee_direct_preview(struct cubee_direct *d,const char *viewer,const char *sid,int64_t now)
{
    if (!d->early || d->path==CUBEE_OFF) return false;
    if (viewer) {
        if (strcmp(viewer,d->viewer) || !*sid || (*d->sid && strcmp(d->sid,sid))) {
            cubee_direct_stop(d);
            return false;
        }
        strcpy(d->sid,sid);
    } else if (*d->sid) {
        cubee_direct_stop(d);
        return false;
    }
    cubee_direct_advance(d,now);
    return d->path==CUBEE_DUAL;
}

// cubee_direct_tick 每轮最多取一个本地候选，不等待公网探测完成。
// 在指定观看者尚未入房时允许继续发送 SFU，不提前消耗探测机会。
// 一旦已认领的会话失效，立即停止直接投递。
void cubee_direct_tick(struct cubee_direct *d,const char *viewer,const char *sid,int64_t now)
{
    if (d->path==CUBEE_OFF) return;
    // 新版本在握手后接入真实名册。尚未见到参与者只允许限时双发，不允许提交。
    if (d->early) {
        const char *track=cubee_room_video_sid(d->room);
        if (!track || !*track || (*d->track && strcmp(d->track,track))) {
            cubee_direct_stop(d);
            return;
        }
        if (!*d->track) strcpy(d->track,track);
        if (viewer && cubee_room_active(d->room,viewer)) d->active=true;
        else if (d->active) { cubee_direct_stop(d); return; }
        cubee_direct_preview(d,viewer,sid,now);
        return;
    }
    // 原房间内协商必须同时具备名册和轨道。
    // 重新发布或参与者重连时均不得复用旧连接。
    const char *track=cubee_room_video_sid(d->room);
    if (!viewer || strcmp(viewer,d->viewer) || !*sid || !track || !*track ||
        (*d->sid && (strcmp(d->sid,sid) || strcmp(d->track,track)))) {
        if (*d->sid) cubee_direct_stop(d);
        return;
    }
    if (d->path==CUBEE_IDLE) {
        // 记录已经校验的参与者 SID，消息正文不能自行声明身份。
        strcpy(d->sid,sid);
        strcpy(d->track,track);
        d->active=cubee_room_active(d->room,viewer);
        if (*d->attempt) {
            // 同名重入、离房、轨道替换和撤权已在上面判定。只接受原 SID 的更新。
            if (now<0 || now>=d->deadline) cubee_direct_stop(d);
            else if (d->active && cubee_direct_offer(d,d->deadline-CUBEE_ACTIVE_WAIT)) cubee_direct_stop(d);
        }
        return;
    }
    // 建立后失去活跃状态不再享有初次等待窗口。
    if (!cubee_room_active(d->room,viewer)) {
        cubee_direct_stop(d);
        return;
    }
    cubee_direct_advance(d,now);
}

// 两个信令入口共用相同的候选、传输就绪、双发和健康租约状态机。
static void cubee_direct_advance(struct cubee_direct *d,int64_t now)
{
    // 握手前的未连接状态属于正常等待。
    // 进入双发后任何失联都要立即恢复，无需等到协商截止。
    bool ready=cubee_publisher_ready(d->peer);
    if (now<0 || now>=d->deadline || (d->path>=CUBEE_DUAL && !ready)) {
        fprintf(stderr,"direct %s after_ms=%lld\n",now>=d->deadline ? "timeout" : "disconnected",
                (long long)(now-d->probe_at));
        cubee_direct_stop(d);
        return;
    }
    // 第二路刚就绪时请求带参数集的恢复点。首个关键帧之前不发送预测帧。
    // 双发窗口与 ICE 等待窗口分离，禁止长时间占用两路视频带宽。
    if (d->path==CUBEE_CONNECTING && ready) {
        d->path=CUBEE_DUAL;
        if (!d->leased) cubee_signal_close(&d->signal);
        d->wait_key=true;
        // 首次请求可能恰落在编码器 250ms 限频窗口，已有恢复点则不再补发。
        d->retry_key=now+280;
        // 首次解码、连续帧确认和跨网 commit 共用有限的双发期。
        // 只增加切换前的余量，不延长已停发 SFU 后的故障恢复期限。
        d->deadline=now+CUBEE_DUAL_WAIT;
        fprintf(stderr,"direct dual after_ms=%lld\n",(long long)(now-d->probe_at));
        d->key=true;
    }
    if (d->wait_key && d->retry_key && now>=d->retry_key) {
        d->retry_key=0;
        d->key=true;
    }
    // 连通后无需继续向对端分发其余接口的地址。
    // 尚未取出的候选由连接关闭路径回收。
    if (d->local>=CUBEE_ICE_MAX || ready) return;
    char *json=NULL;
    int rc=cubee_peer_local(d->peer,&json);
    // 队列暂时为空或收集已结束，都允许既有候选继续进行连接检查。
    if (rc==-EAGAIN || rc==-ENODATA) return;
    if (!rc) {
        // 仅展开本机 KVS 序列化的固定字段，接收端据单个视频段还原 mid。
        // 原始候选由出队者持有，发完或丢弃后都必须释放。
        char *start=strstr(json,"candidate:");
        char *end=start ? strchr(start,'"') : NULL;
        // 过长的候选不允许拆分或截断，仍可使用其余地址。
        if (end && end-start<=CUBEE_SLICE) {
            d->local++;
            rc=cubee_direct_send(d,"ice",start,(size_t)(end-start));
        }
        free(json);
    }
    if (rc) cubee_direct_stop(d);
}

// 独立模式不读取 LiveKit 名册。控制帧只来自 Core 配对连接，失联立即终止直连。
int cubee_direct_lease(struct cubee_direct *d,struct cubee_signal **incoming,uint8_t *buf,int64_t now)
{
    d->standalone=true;
    cubee_direct_poll(d,incoming,buf,now);
    if (d->leased && d->path!=CUBEE_OFF) cubee_direct_advance(d,now);
    if (d->path==CUBEE_OFF) return -ENOTCONN;
    if (d->path==CUBEE_DIRECT) return 2;
    return d->path==CUBEE_DUAL ? 1 : 0;
}

// 老版本的 probe 只能交换 SDP。必须移交给已验证的原房间后才能推进到双发，
// 此后的提交和健康继续受房间名册和定向数据通道约束。
struct cubee_direct *cubee_direct_adopt(struct cubee_direct **owner,struct cubee_room *room)
{
    struct cubee_direct *d=*owner;
    if (!room || !d || d->leased || !d->early || d->path==CUBEE_OFF) return NULL;
    d->standalone=false;
    d->room=room;
    *owner=NULL;
    return d;
}

// 返回值表示本帧是否确实提交到直连传输，不能把等待恢复点报为发布成功。
bool cubee_direct_deliver(struct cubee_direct *d,const struct cubee_frame *f)
{
    if (!d || (d->path!=CUBEE_DUAL && d->path!=CUBEE_DIRECT)) return false;
    cubee_direct_video(d,f);
    return !d->wait_key && d->path!=CUBEE_OFF;
}

// cubee_direct_idr 合并直接接收端的反馈和切换事件。
// 失败分支不再取旧轨道的 PLI，避免无效反馈反复拉高码率。
bool cubee_direct_idr(struct cubee_direct *d)
{
    if (!d) return false;
    // 读取即消费本地请求，实际输出由采集线程异步产生。
    bool request=d->key;
    d->key=false;
    if (d->path==CUBEE_DUAL || d->path==CUBEE_DIRECT)
        request=cubee_take_idr(d->peer) || request;
    return request;
}

// 双发仍需保护中继，直连确认出画后才恢复原来的视频预算。
bool cubee_direct_committed(const struct cubee_direct *d)
{
    return d && d->path==CUBEE_DIRECT;
}

// cubee_direct_frame 借用同一个完整 AU，先投递仍在显示的 SFU。
// 直连发送失败只触发回退，不能导致上层释放摄像头。
// 恢复期间跳过依赖丢失参考图像的非关键帧。
int cubee_direct_frame(struct cubee_direct *d,struct cubee_publisher *pub,const struct cubee_frame *f)
{
    // 返回成功表示当前采集帧可以释放，不表示远端已收到画面。
    if (d->restore && !(f->flags&CUBEE_FRAME_FLAG_KEYFRAME)) return 0;
    if (d->path!=CUBEE_DIRECT) {
        // 原始房间仍是控制和故障恢复所必需的连接，沿用其错误处理路径。
        int rc=cubee_publish_frame(pub,f);
        if (rc) return rc;
        // 原轨接受恢复帧后即可继续提交预测帧，无需等待旧连接回收。
        d->restore=false;
    }
    cubee_direct_video(d,f);
    return 0;
}

// 初期原发布端未就绪时仅向已握手的直连发送，之后与原轨共享同一 AU。
void cubee_direct_video(struct cubee_direct *d,const struct cubee_frame *f)
{
    // 拉取 IDR 到编码器实际输出之间可能仍有旧预测帧。
    // SFU 保持发送，直连必须等到有完整参数集后才开始写入。
    if (d->path==CUBEE_DUAL || d->path==CUBEE_DIRECT) {
        if (d->wait_key && !(f->flags&CUBEE_FRAME_FLAG_KEYFRAME)) return;
        d->wait_key=false;
        // 如果仍在双发阶段，前面已经提交的原轨帧不得因直连错误再次投递。
        if (cubee_publish_frame(d->peer,f)) cubee_direct_stop(d);
    }
}
