// 在独立网络命名空间里验证真实 SFU 的定向控制、延迟发布以及音频订阅。
// 两个端点分别使用自己的凭据，任何测试报错都不得回显 Token。
#define _POSIX_C_SOURCE 200809L
#include "cubee_room.h"
#include "../livekit/cubee_signal.h"
#include "livekit_rtc.pb.h"
#include "peer.h"
#include "direct.h"
#include "publisher.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <stdatomic.h>
#include <sys/socket.h>
#include <com/amazonaws/kinesis/video/webrtcclient/Include.h>

// 只在本测试进程的第一次发布屏蔽 STUN，模拟信令可用但首个 UDP 映射无回包。
static atomic_bool cubee_drop;
static atomic_uint cubee_dropped;
static unsigned cubee_restarts;
static bool cubee_block_both;
static bool cubee_tls_only;
// 隔离测试仅丢弃首次提名，普通连通检查和所有响应仍正常通过。
static atomic_bool cubee_drop_nomination;
static atomic_uint cubee_nominations;

// 只检查 STUN Binding 请求里的无载荷 USE-CANDIDATE 标志，不访问属性值。
static bool cubee_nomination(const uint8_t *p,size_t n)
{
    if (n<20 || p[0] || p[1]!=1 || memcmp(p+4,"\x21\x12\xa4\x42",4)) return false;
    for (size_t i=20; i+4<=n;) {
        size_t len=(size_t)p[i+2]*256+p[i+3];
        if (!p[i] && p[i+1]==0x25 && !len) return true;
        // 线上的 STUN 属性按四字节补齐。
        i+=4+((len+3)&~(size_t)3);
    }
    return false;
}
ssize_t __real_sendto(int,const void *,size_t,int,const struct sockaddr *,socklen_t);
STATUS __real_restartIce(PRtcPeerConnection);

// 暂存首次发布的 Answer 并保持 WSS 顺序，模拟 SID 先到、应答晚于重启下限。
// 仍按原读超时返回空闲，让房间在此期间处理候选和预算。
static bool cubee_late_answer;
static int64_t cubee_answer_due;
int __real_cubee_signal_read(struct cubee_signal *,uint8_t *,size_t *,int);
int __wrap_cubee_signal_read(struct cubee_signal *s,uint8_t *buf,size_t *size,int wait)
{
    static uint8_t pending[CUBEE_SIGNAL_LIMIT];
    static size_t length;
    if (!cubee_late_answer) return __real_cubee_signal_read(s,buf,size,wait);
    struct timespec now;
    if (!length) {
        int rc=__real_cubee_signal_read(s,buf,size,wait);
        if (rc || !*size || buf[0]!=(LIVEKIT_PB_SIGNAL_RESPONSE_ANSWER_TAG<<3|2)) return rc;
        memcpy(pending,buf,*size);
        length=*size;
        assert(!clock_gettime(CLOCK_MONOTONIC,&now));
        cubee_answer_due=(int64_t)now.tv_sec*1000+now.tv_nsec/1000000+2850;
    }
    assert(!clock_gettime(CLOCK_MONOTONIC,&now));
    if ((int64_t)now.tv_sec*1000+now.tv_nsec/1000000<cubee_answer_due) {
        const struct timespec pause={0,10000000};
        nanosleep(&pause,NULL);
        *size=0;
        return -ETIMEDOUT;
    }
    *size=length;
    memcpy(buf,pending,length);
    cubee_late_answer=false;
    return 0;
}

// 只对测试进程的指定故障生效，不存储报文。WSS 始终通过真实网络栈。
ssize_t __wrap_sendto(int fd,const void *buf,size_t n,int flags,const struct sockaddr *to,socklen_t len)
{
    // 限定本轮测试进程，丢弃全部原生 UDP 包。TURN/TLS 使用内核 TCP 套接字。
    if (cubee_tls_only) {
        int type=0;
        socklen_t size=sizeof(type);
        assert(!getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&size));
        if (type==SOCK_DGRAM) {
            atomic_fetch_add(&cubee_dropped,1);
            return (ssize_t)n;
        }
    }
    if (atomic_load(&cubee_drop_nomination) && cubee_nomination(buf,n) &&
        !atomic_fetch_add(&cubee_nominations,1)) return (ssize_t)n;
    if (atomic_load(&cubee_drop) && n>=20 && !memcmp((const uint8_t *)buf+4,"\x21\x12\xa4\x42",4)) {
        atomic_fetch_add(&cubee_dropped,1);
        return (ssize_t)n;
    }
    return __real_sendto(fd,buf,n,flags,to,len);
}

// 只有真正调用 SDK 才解除故障，排除初次协商侥幸成功的情况。
STATUS __wrap_restartIce(PRtcPeerConnection pc)
{
    STATUS rc=__real_restartIce(pc);
    if (cubee_answer_due) {
        struct timespec now;
        assert(!cubee_late_answer && !clock_gettime(CLOCK_MONOTONIC,&now));
        assert((int64_t)now.tv_sec*1000+now.tv_nsec/1000000>=cubee_answer_due+1000);
    }
    ++cubee_restarts;
    if (!cubee_block_both) atomic_store(&cubee_drop,false);
    return rc;
}

// 人工构造的恢复帧和 Opus 静音包，不访问摄像头或用户录制内容。
// 首帧带有可供协商的 SPS 和 PPS。
// 此次测试只验证发布和音频转发，不进行画面解码。
static const uint8_t key[]={0,0,0,1,0x67,0x42,0xe0,0x1f,0,0,1,0x68,1,0,0,1,0x65,0x80};
// HEVC 单元依次为 VPS、SPS、PPS 和恢复图像。测试观察端只检查重组。
static const uint8_t hevc[]={0,0,0,1,64,1,1,0,0,0,1,66,1,1,0,0,1,68,1,1,0,0,1,38,1,128};
static const uint8_t opus[]={0xf8,0xff,0xfe};

// 失败阶段只报告接口名和错误号。
// 子进程使用断言表示失败。
// 测试脚本会把退出码传播给外层构建。
static void cubee_check(int err,const char *where)
{
    if (err) fprintf(stderr,"%s (%d)\n",where,err);
    assert(!err);
}

// 轮流推进双方信令，避免单客户端死等另一端握手。
// 每轮双方共享固定的时间预算。
// 信令失败会在对应的客户端直接终止测试。
// 两个独立的 PeerConnection 在一个进程内运行。
// 库级初始化只能执行一次，所有连接释放后再关闭。
static void cubee_pump(struct cubee_room *a,struct cubee_room *b)
{
    cubee_check(cubee_room_service(a,10),"service a");
    cubee_check(cubee_room_service(b,10),"service b");
}

// 两个入口仅编译进本测试进程，检查 SFU 是否向对端真实发送新 SID 的视频。
int cubee_test_video_subscription(struct cubee_room *r,const char *sid,bool enabled);
unsigned cubee_test_video_count(unsigned segment);

// 切换前后都要验证对端实际收帧。仅观察发布端返回值无法确认 SFU 是否转发。
// 先订阅对应 SID，发送一段新的恢复帧并实际计数。
static void cubee_test_watch(struct cubee_room *a,struct cubee_room *b,struct cubee_frame *frame)
{
    // 观察端只能订阅本轮发送端返回的远端身份。
    // 旧的 SID 即使仍保留在测试变量中也不能复用。
    const char *sid=cubee_room_video_sid(b);
    int subscription=-EAGAIN;
    // 只标记合成 IDR 的末尾，上一条轨道的迟到包不能通过本轮验收。
    // 只有该测试进程使用这十一段，生产发送和解码均不依赖标记。
    static unsigned segment;
    ++segment;
    assert(segment<12);
    uint8_t payload[64];
    size_t n=frame->payload_size;
    assert(n<=sizeof(payload)-3);
    memcpy(payload,frame->payload,n);
    payload[n]=0xac;
    payload[n+1]=0xb7;
    payload[n+2]=(uint8_t)segment;
    struct cubee_frame tagged=*frame;
    tagged.payload=payload;
    tagged.payload_size=n+3;
    // 跨网验收按单调时钟拆分订阅等待与收到恢复点的时间，不与 UI 首帧混用。
    struct timespec begin,now;
    assert(!clock_gettime(CLOCK_MONOTONIC,&begin));
    long first=-1,subscribe=-1;
    // 每次推进双方信令后再提交恢复点。
    // 等待窗口有明确上限，收到十帧后停止本次投递。
    unsigned received=0;
    for (int i=0;i<170 && received<10;++i) {
        cubee_pump(a,b);
        // 沿用本轮原有预算，名册等待和解码进度均计入，订阅只发一次。
        if (subscription==-EAGAIN) {
            subscription=cubee_test_video_subscription(a,sid,true);
            if (subscription!=-EAGAIN) {
                cubee_check(subscription,"watch video");
                assert(!clock_gettime(CLOCK_MONOTONIC,&now));
                subscribe=(now.tv_sec-begin.tv_sec)*1000L+(now.tv_nsec-begin.tv_nsec)/1000000L;
            }
        }
        frame->timestamp_us+=frame->duration_us;
        tagged.timestamp_us=frame->timestamp_us;
        cubee_check(cubee_room_frame(b,&tagged),"stream");
        // 同一轮使用同一份计数，避免批量到达的十帧在记录首帧前就结束循环。
        received=cubee_test_video_count(segment);
        if (first<0 && received>0) {
            assert(!clock_gettime(CLOCK_MONOTONIC,&now));
            first=(now.tv_sec-begin.tv_sec)*1000L+(now.tv_nsec-begin.tv_nsec)/1000000L;
        }
    }
    assert(!clock_gettime(CLOCK_MONOTONIC,&now));
    long elapsed=(now.tv_sec-begin.tv_sec)*1000L+(now.tv_nsec-begin.tv_nsec)/1000000L;
    fprintf(stderr,"observed video frames=%u first_ms=%ld elapsed_ms=%ld sub_ms=%ld\n",
            received,first,elapsed,subscribe);
    assert(received>=10 && first>=0 && subscribe>=0);
    // 先取消观察再触发下一次发布。
    // 额外推进几次信令，以便接收端处理停用通知。
    cubee_check(cubee_test_video_subscription(a,sid,false),"stop watch");
    for (int i=0;i<16;++i) cubee_pump(a,b);
}

// 将合成序号送进正式 SDK 回调，测试不用等 SFU 恰好产生丢包或乱序。
void cubee_test_voice_input(struct cubee_publisher *,uint32_t ssrc,uint16_t seq,uint32_t tick);

// cubee_expect_opus_after 检查交付的是期望的 RTP 时间和载荷，消费方负责释放。
static void cubee_expect_opus_after(struct cubee_publisher *p,uint64_t timestamp_us)
{
    struct cubee_frame frame;
    assert(cubee_peer_audio(p,&frame)==1 && frame.timestamp_us==timestamp_us &&
           frame.duration_us==20000 && frame.payload_size==sizeof(opus));
    assert(!memcmp(frame.payload,opus,sizeof(opus)));
    free((void *)frame.payload);
}

// cubee_test_voice_window 验证 16 位序号回绕、短时乱序、单包尾音和订阅撤销。
// 媒体时钟人为设置，等待超时只取决于本机单调时钟。
static void cubee_test_voice_window(void)
{
    struct cubee_publisher *p=NULL;
    cubee_check(cubee_peer_open(&p,0,0,0,true,NULL,NULL),"voice window");
    struct cubee_frame unused;
    cubee_test_voice_input(p,7,UINT16_MAX-1,960);
    cubee_expect_opus_after(p,20000);
    // 回绕后的零号包先到，仍应给上一圈的最后一个包留出补齐机会。
    // 判断顺序使用序号，断言使用独立的采样时间。
    cubee_test_voice_input(p,7,0,2880);
    cubee_test_voice_input(p,7,UINT16_MAX,1920);
    cubee_expect_opus_after(p,40000);
    cubee_expect_opus_after(p,60000);
    cubee_test_voice_input(p,7,2,4800);
    // 跳过缺失的序号 1，即使没有后续包来推进 RTP 时间也能读出尾包。
    const struct timespec hold={.tv_nsec=70000000};
    assert(!nanosleep(&hold,NULL));
    // 这里的 100 ms 是包内采样位置，与本机已经等待的 70 ms 无关。
    cubee_expect_opus_after(p,100000);
    // 超时跳过的旧包不得重新打开已消费的时间段。
    cubee_test_voice_input(p,7,1,3840);
    assert(!cubee_peer_audio(p,&unused));
    // 撤销发生在三号包缺失时，缓存中的四号包不能跨越订阅边界。
    cubee_test_voice_input(p,7,4,6720);
    cubee_peer_audio_reset(p);
    assert(!cubee_peer_audio(p,&unused));
    // 新 SSRC 的初始序号与旧流无关，第一帧无需等待旧流的缺口。
    cubee_test_voice_input(p,8,51,960);
    cubee_expect_opus_after(p,20000);
    cubee_check(cubee_publisher_close(&p),"voice window close");
}

// 测试程序只能接收本地临时 CA。
// 运行器负责隔离网络、签发短期令牌和启动官方服务。
int main(int argc,char **argv)
{
    // 机内测试使用回环。隔离跨网验收可传入受测试 CA 约束的 WSS 地址。
    assert(argc==2 || argc==3);
    cubee_check(cubee_rtc_init(),"init");
    cubee_test_voice_window();
    struct cubee_room *a=NULL,*b=NULL;
    // 两个账号拥有相同的会话但不同的参与者身份。
    // 共享授权范围使定向发送和第三方拒绝都可验证。
    struct cubee_admission grant={.url=argc==3 ? argv[2] : "wss://localhost:18443",.session="local",.ca=argv[1],
        .identity="viewer:1:local",.room="ipc/camera_test/local",.token=getenv("CUBEE_CLIENT_1"),
        .expires=time(NULL)+60};
    // 由运行器分别启动 AVC 和 HEVC 两种会话，覆盖相同的信令、切档和接收断言。
    bool avc=!getenv("CUBEE_TEST_HEVC");
    struct cubee_frame frame={.kind=avc ? CUBEE_FRAME_H264 : CUBEE_FRAME_H265,.flags=1,
        .payload=avc ? key : hevc,.payload_size=avc ? sizeof(key) : sizeof(hevc),
        .width=1280,.height=720,.timestamp_us=1,.duration_us=33333};
    // 端点一带完整音视频轨道入房。
    // 它随后作为指定麦克风的接收端。
    // 只有第一个承担发布职责的端点接收策略，另一端仅加入数据通道。
    strcpy(grant.direct_viewer,"viewer:2:local");
    // 使用生产直播的预连接路径，验证接管后的信令和首帧投递。
    const char *relay=getenv("CUBEE_TEST_TURN_TLS");
    cubee_tls_only=relay && !strcmp(relay,"1");
    struct cubee_dial *dial=cubee_room_dial(&grant);
    assert(dial);
    // 正常起播作为对照。只在隔离进程中按需制造首轮丢包或持续不可达。
    const char *failure=getenv("CUBEE_TEST_FIRST_ICE");
    cubee_late_answer=failure && !strcmp(failure,"late-answer");
    cubee_block_both=failure && !strcmp(failure,"timeout");
    bool nominate=failure && !strcmp(failure,"nominate");
    atomic_store(&cubee_drop_nomination,nominate);
    atomic_store(&cubee_drop,failure && !nominate);
    int start_rc=cubee_room_finish(&a,&grant,&frame,true,dial,0);
    if (failure && !strcmp(failure,"late-answer")) assert(cubee_answer_due && !cubee_late_answer);
    if (nominate) {
        // 第二次必须来自同一次协商，禁止靠重启整个 ICE 或下一个房间碰巧通过。
        atomic_store(&cubee_drop_nomination,false);
        unsigned count=atomic_load(&cubee_nominations);
        fprintf(stderr,"nomination checks=%u restarts=%u rc=%d\n",count,cubee_restarts,start_rc);
        assert(count>1 && !cubee_restarts && !start_rc);
    } else if (failure) assert(atomic_load(&cubee_dropped)>0 && cubee_restarts==1);
    else assert(!cubee_restarts);
    if (cubee_block_both) {
        // 持续不通必须在原预算内失败，不能移交无效房间或循环重建。
        assert(start_rc==-ETIMEDOUT && !a);
        cubee_check(cubee_rtc_shutdown(),"shutdown");
        return 0;
    }
    cubee_check(start_rc,"primary");
    // 对照组和强制 TCP 中继必须按最终选路区分，不能仅凭入房参数判定。
    assert(cubee_room_tcp_video(a,NULL)==cubee_tls_only);
    if (cubee_tls_only) {
        assert(atomic_load(&cubee_dropped)>0);
        fprintf(stderr,"TURN/TLS ready; direct UDP dropped=%u\n",atomic_load(&cubee_dropped));
    }
    cubee_check(cubee_room_frame(a,&frame),"first key");
    grant.identity="viewer:2:local";
    grant.token=getenv("CUBEE_CLIENT_2");
    // 第二个端点先只加入可靠数据通道，模拟导出和回放准备。
    cubee_check(cubee_room_open(&b,&grant,NULL,false),"data-only");
    // 等待名册更新后才允许投递数据。
    // 这样能区分授权失败和信令传播中的暂时不可见。
    for (int i=0;i<200 && !cubee_room_present(a,grant.identity);++i) cubee_pump(a,b);
    assert(cubee_room_present(a,grant.identity));
    // 不能向房间之外的参与者发包。
    assert(cubee_room_data(a,"viewer:3:local","test",opus,sizeof(opus))==-EACCES);
    // DataChannel 的可写状态可能晚于 DTLS 连接。
    // 只对尚未可写的状态重试，不吞掉其他错误。
    int rc=-EAGAIN;
    for (int i=0;i<200 && rc==-EAGAIN;++i) {
        cubee_pump(a,b);
        rc=cubee_room_data(a,grant.identity,"test",opus,sizeof(opus));
    }
    cubee_check(rc,"direct data");
    // 验证经过 SFU 回填的身份和主题。
    // 正文必须保持原始二进制字节，不允许额外编码层。
    struct cubee_user_data message;
    int received=0;
    for (int i=0;i<200 && !received;++i) {
        cubee_pump(a,b);
        received=cubee_room_receive(b,&message);
    }
    assert(received==1 && !strcmp(message.sender,"viewer:1:local") && !strcmp(message.topic,"test"));
    assert(message.size==sizeof(opus) && !memcmp(message.body,opus,sizeof(opus)));
    // 同时验证纯数据端到已发布端的控制回程，使用实际回放主题和接近快照的大小。
    // 不允许错误身份获取历史录像订阅权限。
    const char *viewer="viewer:1:local";
    assert(cubee_room_restrict(b,"viewer:3:local")==-EACCES);
    cubee_check(cubee_room_restrict(b,viewer),"bound viewer");
    // 快照使用含零字节的固定长度数据。
    // 字符串截断和长度前缀错误都会在接收侧暴露。
    const uint8_t state[667]={0};
    cubee_check(cubee_room_data(b,viewer,"cubee.ipc.playback.v1",state,sizeof(state)),"first state");
    received=0;
    for (int i=0;i<200 && !received;++i) {
        cubee_pump(a,b);
        received=cubee_room_receive(a,&message);
    }
    assert(received==1 && !strcmp(message.sender,grant.identity) && message.size==sizeof(state));
    assert(!strcmp(message.topic,"cubee.ipc.playback.v1") && !memcmp(message.body,state,sizeof(state)));
    // 仅在已确认双向数据通道后发起真实探测，检查 SFU 名册及分片边界。
    // 接收端刻意不提交直连，原轨随后仍须支持播放、订阅和换档。
    // 固定尝试号只用于隔离测试，轨道必须使用真实发布回执。
    // 若轨道尚未就绪，不能靠构造一个测试 SID 通过探测。
    char header[128],request[160];
    int head=snprintf(header,sizeof(header),"0123456789abcdef0123456789abcdef\n%s\n",
                      cubee_room_video_sid(a));
    assert(head>0 && (size_t)head<sizeof(header));
    assert(*cubee_room_video_sid(a));
    int probe=snprintf(request,sizeof(request),"%sprobe\n",header);
    assert(probe>0 && (size_t)probe<sizeof(request));
    cubee_check(cubee_room_data(b,viewer,CUBEE_DIRECT_TOPIC,(uint8_t *)request,(size_t)probe),"probe");
    // 两个工作者都要推进房间信令，本端还需执行名册与超时检查。
    // 上限只用于判定握手失败，不作为业务延迟样本。
    unsigned fragments=0;
    bool complete=false;
    for (int i=0;i<200 && !complete;i++) {
        cubee_check(cubee_room_service_live(a,10),"direct service");
        cubee_check(cubee_room_service(b,10),"viewer service");
        // 控制消息由房间内消费，不能落到语音协议。
        assert(!cubee_room_receive(a,&message));
        if (cubee_room_receive(b,&message)!=1) continue;
        assert(!strcmp(message.sender,viewer) && !strcmp(message.topic,CUBEE_DIRECT_TOPIC));
        // 校验每片的头和大小，独立的短包测试不能发现超出分片上限的问题。
        assert(message.size>(size_t)head && message.size<=768 && !memcmp(message.body,header,(size_t)head));
        message.body[message.size]=0;
        char *kind=(char *)message.body+head;
        complete=!strncmp(kind,"offerEnd\n",9);
        assert(complete || !strncmp(kind,"offer\n",6));
        fragments++;
    }
    // 完整 Offer 超过单个分片，只有尾片也送达才算通过。
    assert(complete && fragments>=2);
    // 模拟不支持该编码的终端主动放弃，等待有序通道送回恢复确认。
    int cancel=snprintf(request,sizeof(request),"%sfallback\n",header);
    assert(cancel>0 && (size_t)cancel<sizeof(request));
    cubee_check(cubee_room_data(b,viewer,CUBEE_DIRECT_TOPIC,(uint8_t *)request,(size_t)cancel),"fallback");
    // 只检查传输级有序回复，新媒体恢复点由独立直连回环覆盖。
    // 预算内未收到回复即失败，不能把超时当作成功降级。
    bool restored=false;
    for (int i=0;i<200 && !restored;i++) {
        cubee_check(cubee_room_service_live(a,10),"fallback service");
        cubee_check(cubee_room_service(b,10),"resume viewer");
        assert(!cubee_room_receive(a,&message));
        if (cubee_room_receive(b,&message)!=1) continue;
        // 最后几个主机候选可能排在恢复确认之前。
        assert(message.size>(size_t)head && !memcmp(message.body,header,(size_t)head));
        restored=message.size==(size_t)head+10 && !memcmp(message.body+head,"restoring\n",10);
    }
    // 原有回放测试开始前必须收完本轮探测消息，防止串入后续断言。
    // 原房间应当仍然在线，后续操作应复用原来的发布连接。
    assert(restored);
    // 首个真实帧到达后协商视频和声音，验证非初始 SDP 的轨道添加。
    cubee_check(cubee_room_tracks(b,&frame,true),"playback tracks");
    cubee_check(cubee_room_frame(b,&frame),"first video");
    // 订阅必须使用服务端真实分配的轨道 SID。
    // 不能把本地轨道名当作授权身份。
    const char *sid=cubee_room_audio_sid(b);
    assert(sid && *sid);
    // 只允许订阅属于远端身份的轨道。
    assert(cubee_room_talk(a,"viewer:3:local",sid,true)==-EACCES);
    // 新增轨道也通过参与者名册通知。
    // 等待对端完成可见性更新后发起订阅。
    rc=-EACCES;
    for (int i=0;i<200 && rc==-EACCES;++i) {
        cubee_pump(a,b);
        rc=cubee_room_talk(a,grant.identity,sid,true);
    }
    cubee_check(rc,"talk subscription");
    // RTP 音频帧以二十毫秒间隔送入。
    // 样本不包含厂商私有头。
    struct cubee_frame up={.kind=CUBEE_FRAME_OPUS_UPLINK,.payload=opus,.payload_size=sizeof(opus),
                           .timestamp_us=1,.duration_us=20000};
    struct cubee_frame down;
    received=0;
    for (int i=0;i<350 && !received;++i) {
        // 订阅期间两端须持续推进，不允许一轮阻塞到两秒 ICE 收集超时。
        // 隔离网络为调度和模拟器留出余量，此断言仅防止秒级停顿回归。
        struct timespec start, end;
        assert(!clock_gettime(CLOCK_MONOTONIC,&start));
        cubee_pump(a,b);
        assert(!clock_gettime(CLOCK_MONOTONIC,&end));
        assert((end.tv_sec-start.tv_sec)*1000000000LL+end.tv_nsec-start.tv_nsec<1000000000LL);
        cubee_check(cubee_room_frame(b,&up),"send opus");
        up.timestamp_us+=20000;
        received=cubee_room_audio(a,&down);
    }
    // 只有真实收到订阅的 Opus 才算通过。
    // 收到房间 ACK 或视频发布成功都不能提前结束。
    assert(received==1 && down.duration_us==20000 && down.payload_size==sizeof(opus));
    free((void *)down.payload);
    cubee_check(cubee_room_talk(a,grant.identity,sid,false),"remove subscription");
    // 纯数据连接的第一条真实视频应同样可以订阅。
    cubee_test_watch(a,b,&frame);
    // 一次播放、暂停、静音恢复、重新开启声音以及有声拖动。
    // 每一代的 SID 必须与先前不同，静音代不能泄露旧音轨 SID。
    char prior_video[64],prior_audio[64];
    // 房间始终复用内部 SID 缓冲，不能把指针本身当作旧值。
    // 每轮变更之前需要保存实际字符串。
    strcpy(prior_video,cubee_room_video_sid(b));
    strcpy(prior_audio,sid);
    for (int i=0;i<3;++i) {
        cubee_check(cubee_room_pause(b),"pause tracks");
        assert(!*cubee_room_video_sid(b) && !cubee_room_audio_sid(b));
        cubee_check(cubee_room_tracks(b,&frame,i!=0),"resume tracks");
        assert(strcmp(prior_video,cubee_room_video_sid(b)));
        strcpy(prior_video,cubee_room_video_sid(b));
        // 第一个恢复窗口关闭声音，随后两次重新启用。
        // 恢复视频不会隐式授权播放之前的声音。
        if (!i) assert(!cubee_room_audio_sid(b));
        else {
            assert(cubee_room_audio_sid(b) && strcmp(prior_audio,cubee_room_audio_sid(b)));
            strcpy(prior_audio,cubee_room_audio_sid(b));
            cubee_check(cubee_room_frame(b,&up),"resumed audio");
            up.timestamp_us+=20000;
        }
        cubee_check(cubee_room_frame(b,&frame),"resumed frame");
        // 观察端跨过五个历史媒体段，验证相同 PC 仍可订阅新一代音视频。
        cubee_test_watch(a,b,&frame);
    }
    // 改变录像编码时必须重协商，不得用旧发送器附加新编码。
    // 先切换到另一种板载编码，再恢复到首种编码。
    struct cubee_frame h=frame;
    // 两轮测试互换起始编码与目标编码。
    // 旧音轨仍需随新视频重新获得发布许可。
    h.kind=avc ? CUBEE_FRAME_H265 : CUBEE_FRAME_H264;
    h.payload=avc ? hevc : key;
    h.payload_size=avc ? sizeof(hevc) : sizeof(key);
    for (int i=0;i<2;++i) {
        cubee_check(cubee_room_pause(b),"pause before new codec");
        cubee_check(cubee_room_tracks(b,i ? &frame : &h,true),"new codec");
        cubee_check(cubee_room_frame(b,i ? &frame : &h),"other codec key");
        // 即使本轮只检查编码切换也持续发送测试音频。
        // 远端无法从只建立过信令的空轨收取 Opus。
        cubee_check(cubee_room_frame(b,&up),"other codec audio");
        up.timestamp_us+=20000;
        for (int j=0;j<15;++j) cubee_pump(a,b);
    }
    // 恢复播放后使用新音频 SID 实际订阅并接收音频。
    // 单纯成功拿到发布回执不能证明 RTP 转发正常。
    sid=cubee_room_audio_sid(b);
    rc=-EACCES;
    for (int i=0;i<200 && rc==-EACCES;++i) {
        cubee_pump(a,b);
        // 等待名册同步时仍按实时节拍提交数据。
        // 允许暂时找不到发布通知，不忽略其他连接错误。
        cubee_check(cubee_room_frame(b,&up),"new track audio");
        up.timestamp_us+=20000;
        rc=cubee_room_talk(a,grant.identity,sid,true);
    }
    cubee_check(rc,"resubscribe");
    received=0;
    for (int i=0;i<250 && !received;++i) {
        cubee_pump(a,b);
        cubee_check(cubee_room_frame(b,&up),"resumed opus");
        up.timestamp_us+=20000;
        received=cubee_room_audio(a,&down);
    }
    // 发生重新订阅后验证抖动缓冲接纳新的 SSRC。
    // 收帧接口转交的样本只能在本次测试释放一次。
    assert(received==1 && down.payload_size==sizeof(opus));
    free((void *)down.payload);
    cubee_check(cubee_room_talk(a,grant.identity,sid,false),"unsubscribe again");
    // 由另一端作为独立观看者验证真正的直播切换。
    // 每次从服务端获得的 SID 均应携带可接收的新访问单元。
    // 交换发布者与观察者的角色，避免只验证单向信令。
    // 普通直播在首次入房已经发送视频，此处验证切换之前的基准。
    cubee_test_watch(b,a,&frame);
    for (int i=0;i<6;++i) {
        // 连续跨过 SDK 的五条媒体段上限，订阅端必须仍能处理新旧 MID。
        // 重复相同分辨率序列可覆盖收发器先被停用再重新分配 CID。
        // 轨道总数不得随着切换次数不断增加。
        unsigned step=(unsigned)i%3;
        frame.width=step==0 ? 640 : step==1 ? 1280 : 2560;
        frame.height=step==0 ? 360 : step==1 ? 720 : 1440;
        frame.timestamp_us+=33333;
        cubee_check(cubee_room_switch(a,&frame),"switch quality");
        cubee_test_watch(b,a,&frame);
    }
    // 先关闭发送者再关闭接收者。
    // 两条连接分别检查资源回收结果。
    cubee_check(cubee_room_close(&b),"close b");
    cubee_check(cubee_room_close(&a),"close a");
    cubee_check(cubee_rtc_shutdown(),"shutdown");
    puts("SFU directed data, deferred tracks and subscribed Opus passed");
    return 0;
}
