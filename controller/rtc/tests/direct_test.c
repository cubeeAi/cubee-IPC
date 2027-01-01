// 使用本机两条真实 ICE/DTLS/SRTP 连接端点，不访问公网或真实摄像头。
// 仅替代房间收发；SFU 参数故意传空，以返回码观察实际投递决策。
#include "direct.h"
#include "peer.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <com/amazonaws/kinesis/video/webrtcclient/Include.h>

// 所有测试使用同一授权，但每轮重新创建媒体和房间状态。
// 身份包含会话后缀，必须与名册传入值完全一致。
// 报文头由对端独立构造，不调用生产编码函数形成自证。
#define CUBEE_VIEWER "viewer:7:local"
#define CUBEE_HEADER "0123456789abcdef0123456789abcdef\nTR_video\n"
// 以下连接指针只由主线程访问。
// 接收回调通过原子事件交付结果，避免跨线程借用帧指针。
static struct cubee_direct *path;
static PRtcPeerConnection receiver;
// 描述对象较大，固定放在静态区。
// 同一地址也标识唯一的测试 SFU 发送器，绝不交给 SDK。
static RtcSessionDescriptionInit offer;
static atomic_bool received;
// 确认标志只由模拟房间写入，不能从本地发出请求推断成功。
static bool committed, restored;
static bool active;
// 房间线程只在后台回收前和 join 返回后访问结果，不需要轮询或真实延时。
static pthread_t worker;
static bool released;

// 仅链接本测试的关闭包装器。空指针代表尚未分配资源，允许在房间线程处理。
// 有效句柄的退出可能跨越多帧，场景覆盖手动切回和租约过期。
// 使用真实的 SDK 关闭接口，同时检查耗时的回收不会阻塞房间工作者。
// 验证线程归属比在测试主机上断言关闭耗时更加稳定。
int __real_cubee_publisher_close(struct cubee_publisher **);
int __wrap_cubee_publisher_close(struct cubee_publisher **peer)
{
    if (*peer) {
        assert(!pthread_equal(worker,pthread_self()));
        released=true;
    }
    return __real_cubee_publisher_close(peer);
}

// 复现实板接收首帧探测时，SFU 尚未通知设备观看者已经 ACTIVE 的时序。
bool cubee_room_active(struct cubee_room *room,const char *viewer)
{
    (void)room;
    return active && !strcmp(viewer,CUBEE_VIEWER);
}
// 发布第一条本机候选后回调不再修改它，下一轮在释放连接后清空。
static char local[601];
static atomic_bool gathered;

// cubee_local 只把本地 SDK 的回调转换成单视频的增量候选。
// 测试不把地址输出到日志；出错仅标识格式约束。
static void cubee_local(UINT64 arg,PCHAR json)
{
    (void)arg;
    if (!json || atomic_load(&gathered)) return;
    // SDK 的增量候选是 JSON，设备协议只接收 candidate 的字符串值。
    // 单媒体段不需要传递可由对端自行选择的轨道索引。
    char *start=strstr(json,"candidate:");
    assert(start);
    size_t n=strcspn(start,"\"");
    assert(n && n<sizeof(local));
    // 对端只需要一条有效地址，忽略后续接口避免依赖主机网卡数量。
    memcpy(local,start,n);
    local[n]=0;
    atomic_store(&gathered,true);
}

// 房间在工作者内同步向接收端转送消息。
// 所有控制报文必须定向且符合实际分片上限。
// 固定的测试轨道号必须与报文头中的轨道字段对应。
// 真实 SFU 分配轨道的路径由 room_pair 单独覆盖。
const char *cubee_room_video_sid(const struct cubee_room *room)
{
    (void)room;
    return "TR_video";
}

// cubee_room_data 替代房间的传输边界，不替代直连的任何 SDK 调用。
// 每次处理都在原始发送函数返回前完成，借用的 data 不跨轮保存。
int cubee_room_data(struct cubee_room *room,const char *viewer,const char *topic,
                    const uint8_t *data,size_t size)
{
    (void)room;
    assert(!strcmp(viewer,CUBEE_VIEWER) && !strcmp(topic,CUBEE_DIRECT_TOPIC));
    assert(size<768 && size>strlen(CUBEE_HEADER));
    // 先按二进制长度复制，为解析类型和候选留一个终止符。
    // 回执的头部也必须回显同一尝试号，不能串入其他观看。
    char packet[768]={0};
    memcpy(packet,data,size);
    assert(!strncmp(packet,CUBEE_HEADER,strlen(CUBEE_HEADER)));
    char *kind=packet+strlen(CUBEE_HEADER);
    // 只切开类型之后的换行，SDP 内部换行仍由对端 SDK 检查。
    char *s=strchr(kind,'\n');
    assert(s);
    *s++=0;
    if (!strcmp(kind,"offer") || !strcmp(kind,"offerEnd")) {
        // 端侧按可靠通道顺序拼接，不需要额外的分片缓存。
        assert(strlen(s)<=600 && strlen(offer.sdp)+strlen(s)<sizeof(offer.sdp));
        strcat(offer.sdp,s);
    } else if (!strcmp(kind,"ice")) {
        // 接收端必须能直接解析设备发来的增量地址。
        // 任一方向的候选未送达都可能导致后续握手超时。
        assert(addIceCandidate(receiver,s)==STATUS_SUCCESS);
    } else if (!strcmp(kind,"direct")) committed=true;
    else if (!strcmp(kind,"restoring")) restored=true;
    // 未知回复意味着协议出现变化，不能静默跳过。
    else abort();
    return 0;
}

// cubee_input 从观看端传入一条消息，覆盖处理器的真实报文头校验。
static void cubee_input(const char *sender,const char *kind,const char *data,int64_t now)
{
    // 处理器允许原地切分消息，测试每次都要生成新的可写副本。
    // 发送者来自独立名册，不能借助正文改变身份。
    struct cubee_user_data msg={0};
    strcpy(msg.sender,sender);
    int n=snprintf((char *)msg.body,sizeof(msg.body),CUBEE_HEADER "%s\n%s",kind,data);
    assert(n>0 && n<768);
    // 实际数据通道的载荷长度不含 C 终止符。
    msg.size=(size_t)n;
    cubee_direct_receive(path,&msg,now);
}

// cubee_received 在 SDK 回调里只验证帧尾，不把借用的数据传给其他线程。
// 末尾标记跨越多个 RTP 包，短包或丢片不能满足条件。
static void cubee_received(UINT64 arg,PFrame f)
{
    (void)arg;
    assert(f->size>=3000 && f->frameData[f->size-1]==0x7d);
    atomic_store(&received,true);
}

// cubee_pair 验证实际单视频协商，重复使用同一进程以检查板级名额回收。
// 两条退出路径分别由显式回退和健康租约超时触发。
static void cubee_pair(bool timeout)
{
    // 每轮清空上轮协商结果。旧帧或旧应答不得让本轮断言提前满足。
    // 重用进程还能覆盖静态名额在两次成功连接间的归还。
    memset(&offer,0,sizeof(offer));
    atomic_store(&received,false);
    worker=pthread_self();
    released=restored=committed=false;
    active=!timeout;
    struct cubee_admission auth={.direct_viewer=CUBEE_VIEWER};
    // 一个完整的 HEVC 恢复点含 VPS、SPS、PPS 和 IDR。
    // 合成负载用于验证分片与传输，不把它作为真实解码器输入。
    uint8_t au[3000]={0,0,0,1,64,1,1,0,0,0,1,66,1,1,0,0,0,1,68,1,1,0,0,0,1,38,1,128};
    // 填充字节从首片头部之后开始，避免覆盖参数集或意外制造起始码。
    memset(au+28,0x7d,sizeof(au)-28);
    struct cubee_frame f={.kind=CUBEE_FRAME_H265,.width=1280,.height=720,.duration_us=40000,
        .payload=au,.payload_size=sizeof(au),.flags=CUBEE_FRAME_FLAG_KEYFRAME,.timestamp_us=40000};
    // 此处只借用格式，首次实际写帧须等到握手完成。
    // 测试时钟以毫秒表示，与下方微秒级媒体时间戳相互独立。
    if (!active) {
        // 重发探测不能延长初次等待。恰好超时的 ACTIVE 不得触发地址交换。
        path=cubee_direct_new(NULL,&auth,&f,"");
        assert(path);
        cubee_direct_tick(path,CUBEE_VIEWER,"PA_1",1);
        cubee_input(CUBEE_VIEWER,"probe","",3);
        cubee_input(CUBEE_VIEWER,"probe","",1500);
        active=true;
        cubee_direct_tick(path,CUBEE_VIEWER,"PA_1",2003);
        assert(restored && !*offer.sdp && !cubee_direct_close(&path) && !path);
        // 重新建房后才允许下一次探测。保留空的 offer 缓冲验证前轮未发出描述。
        active=restored=false;
    }
    path=cubee_direct_new(NULL,&auth,&f,"");
    assert(path);
    cubee_direct_tick(path,CUBEE_VIEWER,"PA_1",1);
    // 其他观看者不能抢占资源。协商未完成也不能提前改变原路。
    cubee_input("viewer:8:local","probe","",2);
    assert(!*offer.sdp);
    cubee_input(CUBEE_VIEWER,"probe","",3);
    // 即使尝试号正确，提前提交也不能抑制原始轨道。
    cubee_input(CUBEE_VIEWER,"commit","",4);
    assert(!committed && !restored && cubee_direct_frame(path,NULL,&f)==-EINVAL);
    if (!active) {
        // JOINED 期间不能发送地址或另开连接，随后同 SID 的 ACTIVE 只放行一次。
        assert(!*offer.sdp);
        active=true;
        cubee_direct_tick(path,CUBEE_VIEWER,"PA_1",700);
    }
    // SDK 可能自动携带 SCTP 描述，必须保证没有额外音轨。
    assert(strstr(offer.sdp,"m=video ") && !strstr(offer.sdp,"m=audio"));
    // 接收端不创建任何数据或音频轨道。
    // 两端均不配置 STUN，测试只使用本机可达地址。
    // 先注册收集回调，避免快速收集时遗漏首个候选。
    RtcConfiguration config={0};
    assert(createPeerConnection(&config,&receiver)==STATUS_SUCCESS);
    atomic_store(&gathered,false);
    assert(peerConnectionOnIceCandidate(receiver,0,cubee_local)==STATUS_SUCCESS);
    // 接收能力必须与设备发布的 HEVC 相符。
    // 只声明接收方向，不能反向注入音频或其他媒体。
    RtcMediaStreamTrack track={.kind=MEDIA_STREAM_TRACK_KIND_VIDEO,.codec=RTC_CODEC_H265};
    RtcRtpTransceiverInit opt={.direction=RTC_RTP_TRANSCEIVER_DIRECTION_RECVONLY};
    PRtcRtpTransceiver tr=NULL;
    assert(addSupportedCodec(receiver,track.codec)==STATUS_SUCCESS);
    assert(addTransceiver(receiver,&track,&opt,&tr)==STATUS_SUCCESS);
    assert(transceiverOnFrame(tr,0,cubee_received)==STATUS_SUCCESS);
    // 在完整 Offer 解析成功前不生成 Answer。
    // 设备发送的描述原样进入第二个 SDK 端点。
    offer.type=SDP_TYPE_OFFER;
    assert(setRemoteDescription(receiver,&offer)==STATUS_SUCCESS);
    // 先生成无候选的 Answer，再启动收集，按 v1 分片提交。
    RtcSessionDescriptionInit answer={0};
    assert(createAnswer(receiver,&answer)==STATUS_SUCCESS);
    assert(setLocalDescription(receiver,&answer)==STATUS_SUCCESS);
    for (char *s=answer.sdp;*s;) {
        size_t n=strlen(s);
        // 前面的分片填满 600 个字节，最后一片带明确的结束标记。
        // 末尾的零只供测试构造消息，不进入线路负载。
        char slice[601]={0};
        memcpy(slice,s,n>600 ? 600 : n);
        cubee_input(CUBEE_VIEWER,n>600 ? "answer" : "answerEnd",slice,705);
        s+=strlen(slice);
    }
    // 拒绝编码或应答解析失败时设备会立即回复恢复通知。
    assert(!restored);
    // 在工作者上投递候选，等原子完成标记后才能读取回调写入的地址。
    for (unsigned i=0;i<300 && !atomic_load(&gathered);i++) usleep(10000);
    assert(atomic_load(&gathered) && *local);
    // 逻辑时钟晚于两种入房顺序的应答时刻，避免用倒退的时间延长协商。
    cubee_input(CUBEE_VIEWER,"ice",local,710);
    // 等待真实传输就绪，起始时只有恢复点会触发双发。
    // 循环上限约束真实等待时间，注入的逻辑时间只推进设备租约。
    // 不使用真实网络耗时作为是否允许进入双发的断言。
    int64_t dual_at=0;
    for (int i=0;i<400;i++) {
        // 即使最后一轮才连接，后续的提交也晚于建连并在双发期限以内。
        cubee_direct_tick(path,CUBEE_VIEWER,"PA_1",2800+3*i);
        if (cubee_direct_idr(path)) { dual_at=2800+3*i; break; }
        assert(!restored && i<399);
        usleep(10000);
    }
    // 在双发期使用测试包装的 SFU 写入，真实直连继续经 SDK 发包。
    // 多次送入完整帧，为重组器提供下一个时间戳边界。
    // 只收到连接状态事件无法通过接收断言。
    for (int i=0;i<12 && !atomic_load(&received);i++) {
        f.timestamp_us+=40000;
        assert(!cubee_direct_frame(path,(void *)&offer,&f));
        usleep(30000);
    }
    // 只有接收回调核验过解密后的尾部字节才允许模拟终端提交。
    assert(atomic_load(&received));
    // 复现解码与确认累计超过 1.8 秒。原轨在确认之前仍必须保持。
    assert(dual_at);
    cubee_direct_tick(path,CUBEE_VIEWER,"PA_1",dual_at+2100);
    // 双发期间仍要限制中继的关键帧，只有直连提交才恢复原编码预算。
    assert(!restored && !committed && !cubee_direct_committed(path));
    cubee_input(CUBEE_VIEWER,"commit","",dual_at+2200);
    // 空 SFU 指针在正常转发时必然报错。
    // 提交后继续发送成功表明新视频仅写入直连发送器。
    assert(committed && !restored && cubee_direct_committed(path));
    f.timestamp_us+=40000;
    assert(!cubee_direct_frame(path,NULL,&f));
    // 只接受前进的解码计数，同一帧不能通过反复报告无限延长停发。
    cubee_input(CUBEE_VIEWER,"health","9",dual_at+2700);
    cubee_input(CUBEE_VIEWER,"health","9",dual_at+4100);
    // 超时点选在有效健康消息之后两秒，且离重复消息不到一秒。
    // 如果实现误把重复解码进度当作续租，本轮将得不到恢复确认。
    if (timeout) cubee_direct_tick(path,CUBEE_VIEWER,"PA_1",dual_at+4701);
    else cubee_input(CUBEE_VIEWER,"fallback","",dual_at+4200);
    // 直连失联后必须与恢复帧一起重新启用中继限制。
    assert(restored && !cubee_direct_committed(path) && cubee_direct_idr(path));
    // 模拟迟到的旧提交，恢复状态不得退回直连。
    cubee_input(CUBEE_VIEWER,"commit","",dual_at+4800);
    // 等待恢复帧期间不得投递预测帧，下一帧 IDR 必须进入 SFU。
    f.flags=0;
    assert(!cubee_direct_frame(path,NULL,&f));
    f.flags=CUBEE_FRAME_FLAG_KEYFRAME;
    assert(cubee_direct_frame(path,NULL,&f)==-EINVAL);
    assert(!cubee_direct_frame(path,(void *)&offer,&f));
    // 恢复 IDR 提交后，关闭入口必须等待后台回收完成。
    // 下一轮只能在当前接收端的回调完全退出后开始。
    // 只检查返回码会漏掉释放路径完全未执行的情况，故同时核对包装器的记录。
    // released 在 join 完成前由回收线程独占，不允许把断言移到 close 前面。
    assert(!cubee_direct_close(&path) && !path && released);
    assert(closePeerConnection(receiver)==STATUS_SUCCESS);
    assert(freePeerConnection(&receiver)==STATUS_SUCCESS);
}

// 仅拦截本机房间占位指针。真实直连与空指针都走生产实现。
int __real_cubee_publish_frame(struct cubee_publisher *,const struct cubee_frame *);
// 链接器包装只作用于这个测试进程，设备发布路径不包含替身。
int __wrap_cubee_publish_frame(struct cubee_publisher *p,const struct cubee_frame *f)
{
    return (void *)p==(void *)&offer ? 0 : __real_cubee_publish_frame(p,f);
}

// 两轮探测共享 SDK 初始化，验证会话结束后的资源再用。
int main(void)
{
    assert(!cubee_rtc_init());
    cubee_pair(false);
    cubee_pair(true);
    // 两轮都已交还连接，才能在进程级销毁 SDK。
    assert(!cubee_rtc_shutdown());
    return 0;
}
