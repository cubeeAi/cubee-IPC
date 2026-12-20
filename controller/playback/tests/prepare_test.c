// 还原回放拖动期间首个 Open 长时间不返回的场景。
// 仅替换文件和网络边界，命令鉴权、重放、准备调度和所有终态均使用正式实现。
#define _POSIX_C_SOURCE 200809L
#include "../player.h"
#include <assert.h>
#include <stdio.h>

// 阻塞开关和打开计数由文件工作者与测试线程共享。
// 其他状态仅由模拟观看的单一控制线程读取或修改。
// blocked 控制首个打开动作何时返回。
// opens 统计尝试次数，active 统计尚未归还的读者。
static atomic_bool blocked;
static atomic_uint opens,active;
// 协商成功与真正提交首帧分开计数。
// 取消可能发生在这两个事件之间。
static unsigned frames,tracks,acks;
// 每条回执预留协议上限以及一个字符串终止符。
// 字节比较涵盖回执序号和时间戳。
static char wire[24][4097];
// 单槽只在控制线程使用。
// 建轨桩可在返回前把新命令放入这个槽。
static struct cubee_user_data received;
// 同号重试沿用首次发送时间，避免触发请求摘要冲突。
static int64_t wall;
static bool replace_during_tracks;
// 会话绑定来自平台。
// 下文通过改写传输层身份模拟另一位观看者。
static struct cubee_playback_scope scope={.viewer="viewer:1:session"};

// 在测试中把不透明文件句柄缩减为本次定位位置。
// 通过唯一句柄和原子计数同时约束读取者并发数量。
struct cubee_playback_reader { int64_t at; };
static struct cubee_playback_reader reader;

// 等待时间由外层测试总时限保护。
// 控制线程主动推进准备状态，不依赖真实 TF 卡的随机读写延迟。
static void cubee_wait(void)
{
    struct timespec t={.tv_nsec=1000000};
    assert(!nanosleep(&t,NULL));
}

// 进入读卡前先登记当前占用。
// 只有第三个请求被确认后才允许第一个任务返回。
const char *__wrap_cubee_recording_open_playback(const struct cubee_storage_options *storage,
    const char *id,int64_t at,int64_t end,struct cubee_playback_reader **out,struct cubee_playback_info *info)
{
    // 测试仅依赖调用者传入的定位点。
    // 无需创建目录或访问真实卡片。
    (void)storage;
    (void)end;
    // 在返回句柄之前就计算占用。
    // 若排队中的操作提前打开，第一轮阻塞期间即可发现。
    assert(!strcmp(id,"clip") && !atomic_fetch_add(&active,1));
    // 先完成占用检查，再通知控制线程开始拖动。
    // 这样第二个请求不会因线程尚未运行而改变测试场景。
    atomic_fetch_add(&opens,1);
    while (atomic_load(&blocked)) cubee_wait();
    // 用请求点作为可恢复点，便于识别误用旧任务结果的情况。
    // 时间单位与正式存储接口一致，均为 UTC 微秒。
    reader.at=at;
    info->position_us=at;
    info->end_us=at+10000000;
    // 连续十秒的单窗口不触发间隙处理。
    // 窗口边界用于正式回执中的覆盖信息。
    info->range=(struct cubee_recording_range){at,info->end_us};
    *out=&reader;
    return NULL;
}

// 首帧只提供时间信息。测试在发布接口处统计调用，不能据此判断编码质量。
const char *__wrap_cubee_recording_next(struct cubee_playback_reader *r,struct cubee_playback_frame *f)
{
    f->at_us=r->at;
    // 固定的帧间隔使第一次提交后进入正常播放节拍。
    // 恢复帧必须允许播放器解除等候关键帧的状态。
    f->frame.duration_us=33333;
    f->frame.flags=CUBEE_FRAME_FLAG_KEYFRAME;
    return NULL;
}

// 清理旧任务必须先于再次打开。
// 重复关闭和未关闭的错误均可由计数观察到。
int __wrap_cubee_recording_close_playback(struct cubee_playback_reader *r)
{
    assert(r==&reader && atomic_fetch_sub(&active,1)==1);
    return 0;
}

// 按浏览器实际协议构建请求。固定时间使同号重发的完整字节保持不变。
static void cubee_queue(unsigned seq,const char *kind,unsigned generation,const char *extra)
{
    // 命令若未消费，不允许下一次模拟入队覆盖它。
    // 否则旧请求丢失会被误判为成功取消。
    assert(!received.size);
    // 真实发送者和主题由房间层提供。
    // 它们独立于正文自报的 source。
    strcpy(received.sender,scope.viewer);
    strcpy(received.topic,CUBEE_PLAY_TOPIC);
    // 请求序号同时用于生成稳定的请求号。
    // expectedGeneration 始终由测试显式提供，避免从被测状态反推正确答案。
    int n=snprintf((char *)received.body,sizeof(received.body),
        "{\"schemaVersion\":1,\"topic\":\"" CUBEE_PLAY_TOPIC "\",\"type\":\"playback.%s\","
        "\"reqId\":\"r%u\",\"sessionId\":\"session\",\"deviceId\":\"demo\","
        "\"source\":\"viewer\",\"target\":\"device\",\"seq\":%u,\"ts\":%lld,\"expiresAt\":%lld,"
        "\"payload\":{\"expectedGeneration\":%u%s}}",
        kind,seq,seq,(long long)wall,(long long)wall+8,generation,extra);
    // 截断后的 JSON 可能在授权前即被丢弃。
    // 测试必须保证每条指令都能完整到达协议解析器。
    assert(n>0 && n<4096);
    received.size=(size_t)n;
}

// 模拟预热会话先收到查询，再得知观看者已 ACTIVE。
// 两种入房顺序由测试明确指定，不借用外部服务。
struct cubee_room {
    unsigned polls, snapshots;
    bool restricted, already_active;
};
static struct cubee_room warm;
static atomic_bool finished;

// 回放预热只建立纯数据连接，不能提前暴露媒体。
int __wrap_cubee_room_open(struct cubee_room **out,const struct cubee_admission *auth,
                           const struct cubee_frame *first,bool audio)
{
    assert(!*out && auth && !first && !audio);
    *out=&warm;
    return 0;
}

// 初始状态和补发都只能定向发送给允许的观看者。
int __wrap_cubee_room_restrict(struct cubee_room *r,const char *viewer)
{
    assert(r==&warm && !strcmp(viewer,scope.viewer));
    r->restricted=true;
    return 0;
}

// 第一轮请求到达时下行尚未同步，第二轮才完成名册更新。
bool __wrap_cubee_room_active(struct cubee_room *r,const char *viewer)
{
    assert(r==&warm && !strcmp(viewer,scope.viewer));
    return r->already_active || r->polls>=2;
}

// 发生 ACTIVE 转换时在第三轮取消，确保补发无需等到定时器到期。
// 若入场前已 ACTIVE，则让有界事件循环运行到第一轮定时补发。
int __wrap_cubee_room_service(struct cubee_room *r,int wait)
{
    assert(r==&warm && r->restricted && wait>0);
    if (++r->polls==1) cubee_queue(1,"state.get",0,"");
    if (r->already_active) {
        if (r->snapshots>=2) atomic_store(&finished,true);
        else cubee_wait();
    } else if (r->polls==3) atomic_store(&finished,true);
    return 0;
}

// 关闭后不允许继续使用预热房间。
int __wrap_cubee_room_close(struct cubee_room **r)
{
    assert(*r==&warm);
    *r=NULL;
    return 0;
}

// 每次只交付测试实际排入的一条控制。
// 空队列需显式返回零，不能重复返回上一条指令。
int __wrap_cubee_room_receive(struct cubee_room *r,struct cubee_user_data *out)
{
    (void)r;
    if (!received.size) return 0;
    // 播放器拿到单独的消息副本。
    // 清空槽位后，重试必须由测试再次明确入队。
    *out=received;
    received.size=0;
    return 1;
}

// 保存可靠 ACK 原字节以便核对重投。
// 状态通知仍通过相同的消息序列化路径，不计入 ACK 下标。
int __wrap_cubee_room_data(struct cubee_room *r,const char *viewer,const char *topic,
                           const uint8_t *data,size_t size)
{
    // 即便主题匹配，也不能将回执投递给其他观看者。
    // 全量检查同样覆盖状态通知。
    assert(!strcmp(viewer,scope.viewer) && !strcmp(topic,CUBEE_PLAY_TOPIC) && size<=4096);
    // 保持真实序列化结果直到解析完成。
    // 只有 ACK 写入历史，状态通知不能挤占断言位置。
    yyjson_doc *doc=yyjson_read((const char *)data,size,0);
    assert(doc);
    // 首次查询 ACK 与能力快照分开计数，不能把上行查询当作下行已就绪。
    yyjson_val *root=yyjson_doc_get_root(doc);
    if (r==&warm && yyjson_equals_str(yyjson_obj_get(root,"type"),"playback.state")) {
        assert(r->restricted && yyjson_is_obj(yyjson_obj_get(yyjson_obj_get(root,"payload"),"capabilities")));
        ++r->snapshots;
    }
    if (yyjson_equals_str(yyjson_obj_get(root,"type"),"ack")) {
        assert(acks<24);
        // 发送缓冲区只借用至调用返回。
        // 保存字节副本才能在原有缓存更新后继续比较。
        memcpy(wire[acks],data,size);
        wire[acks++][size]=0;
    }
    yyjson_doc_free(doc);
    return 0;
}

// 验证当前代次仍然拥有已授权的远端身份。
// 将取消操作插在协商返回之前，覆盖已拿到 SID 但尚未发出首帧的窗口。
bool __wrap_cubee_room_present(struct cubee_room *r,const char *viewer)
{
    (void)r;
    return !strcmp(viewer,scope.viewer);
}

// 本场景始终为静音回放，不能凭文件信息自行增发音轨。
// 成功返回模拟设备完成协商，尚未发出任何视频样本。
int __wrap_cubee_room_tracks(struct cubee_room *r,const struct cubee_frame *f,bool audio)
{
    (void)r;
    assert(!audio && f->flags);
    ++tracks;
    // 第五代开始建轨后才送入停止请求。
    // 若控制器只在建轨前检查代次，帧计数就会异常增加。
    if (replace_during_tracks) cubee_queue(7,"stop",5,"");
    return 0;
}

// 只核对调用次数和媒体代次。收发链路另由双端 SFU 测试验收。
int __wrap_cubee_room_pause(struct cubee_room *r) { (void)r; return 0; }
// PLI 是一次性事件，不能把同一请求重复消费为多次补发。
static bool pli;
static uint64_t last_pts;
bool __wrap_cubee_room_idr(struct cubee_room *r)
{
    (void)r;
    bool pending=pli;
    pli=false;
    return pending;
}
const char *__wrap_cubee_room_video_sid(const struct cubee_room *r) { (void)r; return "TR_test"; }
// 记录实际交付的帧数，和轨道创建次数分别断言。
// 只接收已改为发送时间线的帧。
int __wrap_cubee_room_frame(struct cubee_room *r,const struct cubee_frame *f)
{
    (void)r;
    assert(f->timestamp_us);
    last_pts=f->timestamp_us;
    ++frames;
    return 0;
}

// 旧操作的外层 generation 与当前状态的 generation 可以不同。
// 准备快照不得泄露上一代轨道 SID。
static void cubee_ack(unsigned index,const char *id,const char *code,unsigned op,unsigned current)
{
    // 按顺序核对历史，缺少旧操作终态也会立即失败。
    // 将请求身份和结果码一起验证，避免把新命令接受误当成旧命令结束。
    assert(index<acks);
    yyjson_doc *doc=yyjson_read(wire[index],strlen(wire[index]),0);
    yyjson_val *root=yyjson_doc_get_root(doc),*p=yyjson_obj_get(root,"payload");
    yyjson_val *state=yyjson_obj_get(p,"state");
    assert(yyjson_equals_str(yyjson_obj_get(root,"ackOf"),id));
    assert(yyjson_equals_str(yyjson_obj_get(p,"code"),code));
    assert(yyjson_get_uint(yyjson_obj_get(p,"generation"))==op);
    assert(yyjson_get_uint(yyjson_obj_get(state,"generation"))==current);
    // 被替换属于失败终态，客户端据此停止等待旧操作。
    // 新的目标尚未就绪，不能沿用上一次播放的轨道标识。
    if (!strcmp(code,"SUPERSEDED")) {
        assert(!yyjson_get_bool(yyjson_obj_get(p,"ok")));
        assert(yyjson_equals_str(yyjson_obj_get(state,"phase"),"preparing"));
        assert(yyjson_is_null(yyjson_obj_get(state,"videoTrackSid")));
    }
    yyjson_doc_free(doc);
}

// 使用正式控制循环的先读消息、后推进媒体顺序。
static void cubee_step(struct cubee_player *p)
{
    // 处理已入队的指令后才允许接收异步文件结果。
    // 该顺序决定新目标和旧首帧同时就绪时谁能发布。
    assert(!cubee_play_control(p));
    assert(!cubee_play_tick(p));
}

// 在单轮测试内连续执行三个场景，覆盖已完成与待处理请求的两种语义。
int main(void)
{
    // 会话内的缓存和消息缓冲采用静态存储。
    // 测试栈大小不应决定可验证的协议上限。
    static struct cubee_player p;
    atomic_bool cancel=ATOMIC_VAR_INIT(false);
    wall=time(NULL);
    // 令授权窗口覆盖整个测试。
    // 拒绝分支仅由身份和代次差异触发。
    scope.until_us=(wall+60)*1000000;
    p=(struct cubee_player){.device="demo",.session="session",.scope=&scope,
        .phase="idle",.pts=1,.cancel=&cancel};
    // 三次定位点各相隔一秒，足以分辨错误地沿用旧位置。
    // 中间请求要求播放，最终请求只要求定位。
    const char *first=",\"recordingId\":\"clip\",\"positionAt\":\"2026-01-01T00:00:01.000Z\"";
    const char *second=",\"positionAt\":\"2026-01-01T00:00:02.000Z\",\"play\":true";
    const char *third=",\"positionAt\":\"2026-01-01T00:00:03.000Z\",\"play\":false";
    // 第一次打开故意阻塞，后续控制仍必须及时收口。
    atomic_store(&blocked,true);
    cubee_queue(1,"open",0,first);
    cubee_step(&p);
    cubee_ack(0,"r1","ACCEPTED",1,1);
    while (!atomic_load(&opens)) cubee_wait();
    // 非授权消息与过期代号都不允许取代有效任务。
    cubee_queue(2,"seek",1,second);
    strcpy(received.sender,"viewer:2:session");
    cubee_step(&p);
    assert(acks==1 && p.generation==1);
    // 使用刚被拒绝的同一序号重新发送。
    // 未授权消息不得消耗当前观看者的序号。
    cubee_queue(2,"seek",0,second);
    cubee_step(&p);
    cubee_ack(1,"r2","STALE_GENERATION",1,1);
    // 第二条有效选择取代阻塞中的读取，第三条取代仍未启动的第二条。
    cubee_queue(3,"seek",1,second);
    cubee_step(&p);
    // 被替换的回执应先于新请求接单。
    // 此时第一条文件操作仍被故意阻塞。
    cubee_ack(2,"r1","SUPERSEDED",1,2);
    cubee_ack(3,"r3","ACCEPTED",2,2);
    cubee_queue(4,"seek",2,third);
    cubee_step(&p);
    cubee_ack(4,"r3","SUPERSEDED",2,3);
    cubee_ack(5,"r4","ACCEPTED",3,3);
    // 重投已取消命令只返回原字节，不会再次触碰文件任务。
    cubee_queue(1,"open",0,first);
    cubee_step(&p);
    assert(acks==7 && !strcmp(wire[2],wire[6]) && atomic_load(&opens)==1);
    // 释放慢卡前已经核对两条替换回执。
    // 此后第一份结果只能参与清理，不能重新建轨。
    atomic_store(&blocked,false);
    while (p.job || p.pending.action) { cubee_step(&p); cubee_wait(); }
    cubee_ack(7,"r4","COMPLETED",3,3);
    assert(!strcmp(p.phase,"paused") && p.position==cubee_playback_utc("2026-01-01T00:00:03.000Z"));
    // 只允许最初的阻塞打开和最终定位实际访问文件。
    // 第三代暂停后应立即归还唯一句柄。
    assert(atomic_load(&opens)==2 && !atomic_load(&active) && !tracks && !frames);
    // 已经完成的恢复操作不能在下一次变更时被重新判为被替换。
    cubee_queue(5,"resume",3,"");
    do { cubee_step(&p); cubee_wait(); } while (p.job || p.pending.action);
    cubee_ack(8,"r5","ACCEPTED",4,4);
    cubee_ack(9,"r5","COMPLETED",4,4);
    assert(tracks==1 && frames==1);
    // 模拟第二次协商返回时停止请求已在可靠通道中等候。
    // 本轮新轨道不得再发送恢复点。
    replace_during_tracks=true;
    cubee_queue(6,"seek",4,second);
    do { cubee_step(&p); cubee_wait(); } while (p.job || p.pending.action);
    cubee_ack(10,"r6","ACCEPTED",5,5);
    cubee_ack(11,"r6","SUPERSEDED",5,6);
    cubee_ack(12,"r7","ACCEPTED",6,6);
    cubee_ack(13,"r7","COMPLETED",6,6);
    // 整个序列中只有一次恢复播放能真正写出首帧。
    // 第二次成功建轨随后被停止请求撤销，不应留下打开的读者。
    assert(acks==14 && tracks==2 && frames==1 && !atomic_load(&active));
    assert(!strcmp(p.phase,"idle") && !cubee_prepare_close(&p));
    // 测试直接构造会话，没有调用外层会话退出函数。
    // 按正式退出路径释放回执缓存持有的动态字节。
    for (unsigned i=0;i<62;++i) free(p.cache[i].wire);
    // 新会话只查询状态。主动补发不得重放 ACK、开卡或发布新轨道。
    unsigned previous_opens=atomic_load(&opens);
    struct cubee_admission auth={.session="session"};
    struct cubee_storage_options storage={0};
    atomic_bool prepared=ATOMIC_VAR_INIT(false);
    assert(!cubee_playback_run(&auth,&scope,&storage,"demo",NULL,&prepared,&finished));
    assert(atomic_load(&prepared) && warm.snapshots==2 && acks==15);
    assert(atomic_load(&opens)==previous_opens && tracks==2 && frames==1);
    // 第二种顺序中不会再有 ACTIVE 边沿。仅有上行查询仍需允许补发，
    // 既不能重建播放窗口，也不能增加原请求的业务回执次数。
    warm=(struct cubee_room){.already_active=true};
    atomic_store(&finished,false);
    // 新会话使用全新的回执缓存。相同编号的查询应由当前会话接收，
    // 不得因为上一轮已完成而跳过这个观看者的能力通知。
    atomic_store(&prepared,false);
    assert(!cubee_playback_run(&auth,&scope,&storage,"demo",NULL,&prepared,&finished));
    assert(atomic_load(&prepared) && warm.snapshots==2 && acks==16);
    assert(atomic_load(&opens)==previous_opens && tracks==2 && frames==1);
    // 首帧刚送达时发生 PLI。不等待真实网络，直接让读者处于首帧借用窗口。
    // 补发不能推进录像位置或倒退 RTP 时钟，下一帧之前也不能再次发送。
    int64_t now=cubee_play_time(CLOCK_MONOTONIC);
    p=(struct cubee_player){.reader=&reader,.first_at=now,.deadline=now+33333,
        .position=123,.previous_end=123+33333,.pts=33334,.cancel=&cancel};
    p.frame.frame=(struct cubee_frame){.duration_us=33333,.flags=CUBEE_FRAME_FLAG_KEYFRAME};
    pli=true;
    assert(!cubee_play_tick(&p));
    assert(!pli && !p.first_at && frames==2 && p.position==123 && last_pts>1 && last_pts+33333==p.pts);
    // 未出现 PLI 时窗口会自行结束，无额外发送，也不因预热延迟而突发读卡。
    // 将借用起点移到窗口之外，模拟本轮没有收到刷新请求。
    // 只调整播放器使用的本地截止时间，保留上一轮已经提交的帧数。
    p.first_at=now-300000;
    p.deadline=now-300000+33333;
    assert(!cubee_play_tick(&p));
    assert(!p.first_at && p.deadline>now && frames==2);
    return 0;
}
