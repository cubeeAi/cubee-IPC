// 录像和直播共享同一 .audio 连接；方向独立，禁用麦克风同时撤销两路采集。
#define _GNU_SOURCE
#include "capture_internal.h"
#include "cubee_sound.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// 请求由 sound_lock 串行化，收包线程只获取下方 lock。
// 世代号在发送控制前切换，旧世代帧不能进入新会话。
// 同一采集进程只维护一个物理连接。
// 监听、播放、录音分别占用一个方向。
// 业务租约变化不改变其他方向的控制序号。
struct cubee_sound {
    struct cubee_capture *owner;
    // failure 保存连接级错误。
    // result 只描述当前命令，不能用它判断连接已经失效。
    int fd, failure, result;
    // 扬声器故障只结束当前发话代际，共用连接继续交付 AI 与 AAC。
    int talk_error;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    // 方向编号从一开始，零留给能力查询。
    // 各方向可独立判断返回帧是否过期。
    uint32_t serial, generation[4];
    // pending 保存操作号加一，使查询命令也能与空槽区分。
    // count 只统计监听队列中的未消费帧。
    unsigned caps, pending, count;
    // active 表示硬件对该命令的确认。
    // playing 必须等到扬声器的独立事件。
    // expected 供回执一致性检查使用。
    bool active[4], playing, expected;
    struct cubee_frame up[3];
    // 直播 Opus 以二十毫秒采样帧推进，每次重新开麦后以首帧的硬件时间为锚点。
    uint64_t capture_pts, uplink_pts;
};

// 标准 Opus TOC 解码。RTP 时钟为 48kHz，不能从采集设备采样率推导包时长。
// 允许收到多个编码帧组成的单个 Opus 包。
// 超过协议上限的时长统一返回零。
unsigned cubee_sound_duration(const uint8_t *data, size_t size)
{
    if (!data || !size || size>65536) return 0;
    // 高五位选择编码模式。
    // 低两位选择帧数编码方式。
    unsigned config=data[0]>>3, mode=data[0]&3;
    // 模式三从第二字节读取六位帧数。
    // 缺少第二字节时拒绝该包。
    unsigned count=mode==3 ? (size>1 ? data[1]&63 : 0) : mode ? 2 : 1;
    // CELT 最短为 2.5ms，混合模式仅含 10ms 和 20ms。
    // SILK 最长单帧取 60ms。
    unsigned us=config>=16 ? 2500u<<(config&3) : config>=12 ? 10000u<<(config&1) :
                (config&3)==3 ? 60000u : 10000u<<(config&3);
    return us*count<=120000 ? us*count : 0;
}

// 固定三帧监听队列，拥塞时保留最新约 60ms。
// 队首载荷所有权由调用者接管。
// 调用前必须持有连接状态锁且队列非空。
// 复制描述符时载荷仍由原内存管理。
static struct cubee_frame cubee_up_pop(struct cubee_sound *s)
{
    struct cubee_frame f=s->up[0];
    memmove(s->up,s->up+1,--s->count*sizeof(f));
    return f;
}

// 控制回执必须匹配请求序号、方向、世代号和预期开关。
// 播放开始由音频服务的真实事件确认，不能拿写入成功替代。
// 完整状态包固定为十六字节。
// 响应和异步事件共用同一解码入口。
// 调用者已经校验音频头部时间为零。
static int cubee_reply(struct cubee_sound *s, const uint8_t *p)
{
    unsigned op=p[8], event=p[11];
    uint32_t id=cubee_get32(p), generation=cubee_get32(p+4);
    int code=(int32_t)cubee_get32(p+12);
    // 不忽略能力位中的未知标记。
    // 错误协议版本不能被解释为支持全双工。
    if (op>3 || p[9]>1 || p[10]>31 || event>2) return -EPROTO;
    // 异步事件没有请求编号。
    // 事件必须绑定一个实际的音频方向。
    if (event) {
        if (id || !op) return -EPROTO;
        // 旧播放线程延迟上报不能误激活已经撤销的对讲。
        // 使用方向世代而非全局最新请求号作比较。
        if (generation!=s->generation[op]) return 0;
        // 先阻断出错方向的数据。AO 错误由对讲服务消费并收口，
        // 读线程继续接收同一个连接上的设备收音和录像样本。
        if (code) s->active[op]=false;
        if (op==2) {
            s->playing=event==1 && !code;
            s->talk_error=code;
            return 0;
        }
        return code;
    }
    // 回复只可能属于当前尚未完成的命令。
    // 旧命令结束后的重复应答不改变状态。
    if (id!=s->serial || !s->pending) return 0;
    // 设备拒绝开启时允许返回实际关闭状态。
    // 操作成功时开关值必须与请求完全匹配。
    if (s->pending!=op+1 || generation!=s->generation[op] || (!code && p[9]!=s->expected))
        return -EPROTO;
    // 先发布控制结果，再清空等待标记。
    // 所有字段在同一把状态锁下可见。
    s->result=code;
    s->caps=p[10];
    s->active[op]=!code && s->expected;
    s->pending=0;
    pthread_cond_broadcast(&s->changed);
    return 0;
}

// cubee_uplink_pts 将采集时间的微秒抖动对齐到实际 PCM 帧长。
// 硬件时间的整帧空洞用于保留丢样间隔，后续队列丢包不改变已经分配的时间戳。
// 时钟倒退维持原始时间戳，由发布端按现有轨道单调性约束处理。
static uint64_t cubee_uplink_pts(struct cubee_sound *s,uint64_t hardware_us,uint32_t duration_us)
{
    uint64_t pts=hardware_us;
    if (s->capture_pts && hardware_us>s->capture_pts) {
        uint64_t elapsed=hardware_us-s->capture_pts;
        uint64_t frames=elapsed/duration_us;
        if (elapsed%duration_us>=duration_us/2) ++frames;
        if (!frames) frames=1;
        if (frames<=(UINT64_MAX-s->uplink_pts)/duration_us) pts=s->uplink_pts+frames*duration_us;
    }
    s->capture_pts=hardware_us;
    s->uplink_pts=pts;
    return pts;
}

// 音频端点与视频端点复用帧头，但种类含义不同。
// 在校验世代和格式后才复制数据，控制请求的过期包直接丢弃。
// 接收时不允许调用者借用 JSON 或房间对象。
// 控制包走回执路径。
// 音频包按录音与监听两个消费者分别交付。
static int cubee_sample(struct cubee_sound *s, uint8_t *h, uint8_t *p, size_t n)
{
    uint32_t duration=cubee_get32(h+16);
    uint64_t pts=cubee_get32(h+8) | (uint64_t)cubee_get32(h+12)<<32;
    if (h[5]==6) return n==16 && !pts && !duration ? cubee_reply(s,p) : -EPROTO;
    if ((h[5]!=7 && h[5]!=9) || n<5 || !pts) return -EPROTO;
    // 世代前缀属于本地 IPC。
    // 不能将其连同编码内容发送到 RTP 或写入 MP4。
    unsigned op=h[5]==9 ? 3 : 1;
    if (!s->active[op] || cubee_get32(p)!=s->generation[op]) return 0;
    p+=4;
    n-=4;
    struct cubee_frame f={.kind=h[5],.payload=p,.payload_size=n,.timestamp_us=pts,.duration_us=duration};
    // AAC 内容携带 ADTS 头。
    // 录像服务负责检查采样率、通道数和真实帧长。
    // 错误帧不能污染视频队列。
    if (op==3) {
        if (n<8 || n>8192 || p[0]!=255 || (p[1]&0xf6)!=0xf0 || duration!=64000) return -EPROTO;
        cubee_capture_aac(s->owner,&f);
        return 0;
    }
    // 上行版本固定每包二十毫秒。
    // 除了帧头外，还要检查实际 Opus TOC 与之相符。
    if (duration!=20000 || cubee_sound_duration(p,n)!=duration) return -EPROTO;
    uint8_t *data=malloc(n);
    if (!data) return -ENOMEM;
    f.payload=memcpy(data,p,n);
    f.timestamp_us=cubee_uplink_pts(s,pts,duration);
    // 房间 API 使用通用帧种类。
    // 不能沿用专用音频 socket 的值七。
    f.kind=CUBEE_FRAME_OPUS_UPLINK;
    // 消费者处理网络延迟时优先保留最近的声音。
    // 每次丢弃时同时释放对应副本。
    if (s->count==3) free((void *)cubee_up_pop(s).payload);
    s->up[s->count++]=f;
    return 0;
}

// 空闲时允许无限等待首字节，由 shutdown 唤醒。收到部分帧后限制整帧时间。
// 异常唤醒所有等待回执的线程，禁止继续使用错位的字节流。
// 一个线程独占连接读取。
// 控制、错误和数据按线上顺序处理。
// 无需并行解析多个包。
static void *cubee_sound_reader(void *context)
{
    struct cubee_sound *s=context;
    // 四字节方向世代加最大编码载荷构成接收上限。
    // 临时缓冲整个连接生命周期内复用。
    uint8_t h[32], *p=malloc(65540);
    int rc=p ? 0 : -ENOMEM;
    while (!rc) {
        // 静音状态合法，未开启采集时不应触发读超时。
        // 关闭连接时由 shutdown 主动唤醒。
        struct pollfd fd={s->fd,POLLIN,0};
        if (poll(&fd,1,-1)<0) {
            if (errno==EINTR) continue;
            rc=-errno;
            break;
        }
        // 收到头部后不能无限等待缺失的尾部。
        // 整个包在相同的绝对时间前读完。
        int64_t end=cubee_clock_us(CLOCK_MONOTONIC)+1000000;
        rc=cubee_local_io(s->fd,h,sizeof(h),false,end);
        if (rc) break;
        // 音频没有视频的关键帧、宽高或保留字段。
        // 只有校验完整包头后才分派载荷。
        size_t n=cubee_get32(h+20);
        if (memcmp(h,"CIPC\1",5) || h[6] || h[7] || cubee_get32(h+24) ||
            cubee_get32(h+28) || n>65540) { rc=-EPROTO; break; }
        // 读阻塞窗口不占用状态锁。
        // 允许命令发起线程同时设置等待槽。
        rc=cubee_local_io(s->fd,p,n,false,end);
        pthread_mutex_lock(&s->lock);
        if (!rc) rc=cubee_sample(s,h,p,n);
        pthread_mutex_unlock(&s->lock);
    }
    // 离开读循环后整个连接失效。
    // 不能留下仍在等待 ACK 的控制请求。
    free(p);
    pthread_mutex_lock(&s->lock);
    s->failure=rc;
    pthread_cond_broadcast(&s->changed);
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

// 小端字段按协议写入，状态帧不附加音频时间。
// 对讲单次写入最多等待 100ms，连接写错时不重试同一帧。
// 调用者持有状态锁，控制和对讲字节永不交错。
// 网络工作者只在设备线程之外调用此接口。
static int cubee_sound_write(struct cubee_sound *s, unsigned op, bool enabled,
                             const struct cubee_frame *f)
{
    uint8_t h[44]={'C','I','P','C',1, f ? 8 : 5};
    // 对讲携带微秒采集时间和真实包时长。
    // 载荷中的世代由连接层生成。
    if (f) {
        cubee_put32(h+8,f->timestamp_us);
        cubee_put32(h+12,f->timestamp_us>>32);
        cubee_put32(h+16,f->duration_us);
        // 媒体服务只收到 Opus 原始包和短前缀。
        // 不能复制 LiveKit 容器和 RTP 头。
        cubee_put32(h+20,4+f->payload_size);
        cubee_put32(h+32,s->generation[2]);
    } else {
        // 控制请求固定十二字节。
        // 未使用字段均已清零。
        cubee_put32(h+20,12);
        cubee_put32(h+32,s->serial);
        cubee_put32(h+36,s->generation[op]);
        h[40]=op;
        h[41]=enabled;
    }
    // 音频写入预算短于控制回执等待。
    // 头部和数据分开发送，但不能各自延长期限。
    int64_t end=cubee_clock_us(CLOCK_MONOTONIC)+100000;
    int rc=cubee_local_io(s->fd,h,f ? 36 : 44,true,end);
    if (!rc && f) rc=cubee_local_io(s->fd,(void *)f->payload,f->payload_size,true,end);
    // 发送失败后帧边界可能已经断开。
    // 保存失败状态，禁止在半包之后接着写新命令。
    if (rc) s->failure=rc;
    return rc;
}

// 语音和录音开关共用一个递增序号。命令超时会废弃该连接。
// 控制不在读线程执行，读线程始终可以送达硬件确认。
// 调用时已持有外部声音锁。
// 等待回执期间释放内部状态锁，读线程可继续处理旧包。
// 其他控制者不能并发复用序号。
static int cubee_sound_command(struct cubee_sound *s, unsigned op, bool enabled)
{
    pthread_mutex_lock(&s->lock);
    int64_t began=cubee_clock_us(CLOCK_MONOTONIC);
    // 序号耗尽不能回绕。
    // 必须重新建立连接并重新查询能力。
    if (s->serial==UINT32_MAX) s->failure=-EOVERFLOW;
    int rc=s->failure;
    if (!rc) {
        // 进行能力查询时请求编号递增。
        // 零号方向的世代始终保持初始值。
        s->serial++;
        if (op) s->generation[op]=s->serial;
        s->active[op]=false;
        if (op==1) {
            while (s->count) free((void *)cubee_up_pop(s).payload);
            s->capture_pts=s->uplink_pts=0;
        }
        if (op==2) {
            s->playing=false;
            s->talk_error=0;
        }
        s->expected=enabled;
        // 等待槽必须先于发送设置。
        // 硬件快速应答时不会出现先收包后登记的问题。
        s->pending=op+1;
        rc=cubee_sound_write(s,op,enabled,NULL);
        // 状态锁使用单调时钟。
        // 线程被无关事件唤醒时仍沿用原来的一秒预算。
        struct timespec until=cubee_after_ms(1000);
        while (!rc && !s->failure && s->pending)
            rc=-pthread_cond_timedwait(&s->changed,&s->lock,&until);
        if (rc) s->failure=rc;
        // 连接失效优先于命令错误。
        // 设备业务拒绝不会自动切断其他活动方向。
        rc=s->failure ? s->failure : s->result;
    }
    int64_t spent=cubee_clock_us(CLOCK_MONOTONIC)-began;
    // 同步控制会阻塞直播工作线程；超过视频输入预算时留下可定位的时延证据。
    // 不记录音频内容、设备身份或网络信息。
    if (spent>=50000) fprintf(stderr,"audio command slow op=%u enabled=%u elapsed_us=%lld rc=%d\n",
                              op,(unsigned)enabled,(long long)spent,rc);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

// 关闭连接会使服务端回收所有方向，读线程退出后再释放队列。
// 外部互斥锁在销毁期间禁止新操作者进入。
// 内部锁不能跨 join 持有，以免阻塞读线程退出。
static void cubee_sound_destroy(struct cubee_sound *s)
{
    // 先解除读取等待，再收割线程。
    // 关闭描述符后不会留下持有它的异步线程。
    shutdown(s->fd,SHUT_RDWR);
    pthread_join(s->thread,NULL);
    close(s->fd);
    while (s->count) free((void *)cubee_up_pop(s).payload);
    pthread_cond_destroy(&s->changed);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

// 首次使用才打开声音端点，查询失败不能猜测硬件能力。
// 没有运行中的媒体服务就没有可依赖的设备端点。
// 首次打开的能力查询必须成功，不能以配置推断实际能力。
static int cubee_sound_open(struct cubee_capture *c)
{
    if (!cubee_capture_running(c)) return -ENODEV;
    if (c->sound) return 0;
    struct cubee_sound *s=calloc(1,sizeof(*s));
    if (!s) return -ENOMEM;
    // 读线程借用管理对象的生命周期。
    // 最后一份采集租约释放时会先关闭此端点。
    s->owner=c;
    s->fd=cubee_local_connect(c->cfg.socket_path,".audio");
    if (s->fd<0) {
        int rc=s->fd;
        free(s);
        return rc;
    }
    // 条件等待和控制期限使用同一个时钟源。
    // 避免平台授时影响音频命令时限。
    pthread_condattr_t attr;
    int rc=-pthread_condattr_init(&attr);
    if (rc) goto fail;
    if (!(rc=-pthread_condattr_setclock(&attr,CLOCK_MONOTONIC)))
        rc=-pthread_cond_init(&s->changed,&attr);
    pthread_condattr_destroy(&attr);
    if (rc) goto fail;
    rc=-pthread_mutex_init(&s->lock,NULL);
    if (!rc) {
        // 先初始化全部同步原语，再允许线程处理对端输入。
        // 构造失败路径按相反顺序释放。
        rc=-pthread_create(&s->thread,NULL,cubee_sound_reader,s);
        if (!rc) {
            // 查询只读取能力，不打开物理采集或播放。
            // 应答校验通过后才向其他业务发布端点。
            rc=cubee_sound_command(s,0,false);
            if (rc) cubee_sound_destroy(s);
            else c->sound=s;
            return rc;
        }
        pthread_mutex_destroy(&s->lock);
    }
    pthread_cond_destroy(&s->changed);
fail:
    close(s->fd);
    free(s);
    return rc;
}

// 麦克风总开关在所有采集入口生效。禁用后排空未消费的本地 AAC。
// 监听和 AAC 都属于麦克风权限。
// 扬声器是独立方向，禁用录音不能把它一并关闭。
static int cubee_set_locked(struct cubee_capture *c, unsigned op, bool enabled)
{
    if (enabled && op!=2 && !c->allowed) return -EACCES;
    // 空闲期间撤销权限不应唤醒设备。
    // 没有物理连接时也没有需要下发的关闭动作。
    if (!enabled && !c->sound) return 0;
    int rc=cubee_sound_open(c);
    if (rc) return rc;
    // 方向三的能力位是八。
    // 中间的位四表示双工能力，不是另一个硬件方向。
    unsigned bit=op==3 ? 8 : op;
    pthread_mutex_lock(&c->sound->lock);
    bool supported=(c->sound->caps&bit)!=0;
    // 录像等待录音设备恢复时会周期性重试。已经工作时不能重置 AAC 时间线。
    bool active=c->sound->active[op] && !c->sound->failure;
    pthread_mutex_unlock(&c->sound->lock);
    // 刷新录像状态不能重新创建音频世代。
    // 没有新命令时保留当前所有在途样本。
    if (active && enabled) return 0;
    // 不支持的开启动作向上层报告明确错误。
    // 重复关闭未实现方向可安全收口。
    if (supported) rc=cubee_sound_command(c->sound,op,enabled);
    else if (enabled) rc=-ENOSYS;
    if (op==3) {
        pthread_mutex_lock(&c->lock);
        // AAC 队列的可见性受视频数据锁保护。
        // 禁用时立即丢弃未提交的旧音频。
        c->aac.enabled=enabled && !rc;
        if (!c->aac.enabled) cubee_drain(&c->aac);
        pthread_mutex_unlock(&c->lock);
    }
    return rc;
}

// 控制入口共享同一串行锁，不允许直播和录像同时改写同一请求槽。
// 所有音频方向都经过相同的连接级锁。
// 读线程不反向申请它，因此可以在等待控制应答时继续工作。
static int cubee_direction(struct cubee_capture *c, unsigned op, bool enabled)
{
    if (!c) return -EINVAL;
    pthread_mutex_lock(&c->sound_lock);
    int rc=cubee_set_locked(c,op,enabled);
    pthread_mutex_unlock(&c->sound_lock);
    return rc;
}

// 监听使用 Opus，不影响本地 AAC 编码器。
int cubee_sound_listen(struct cubee_capture *c,bool enabled) { return cubee_direction(c,1,enabled); }
// 对讲只改变扬声器方向。
int cubee_sound_talk(struct cubee_capture *c,bool enabled) { return cubee_direction(c,2,enabled); }
// 录像只改变 AAC 方向。
int cubee_capture_record_audio(struct cubee_capture *c,bool enabled) { return cubee_direction(c,3,enabled); }

// 无论第一个关闭请求是否成功，都必须尝试关闭第二个采集方向。
// 总权限是跨业务的事实。
// 撤销时先更新许可，再逐一停止硬件。
// 重新许可只改变后续命令的准入条件。
int cubee_capture_microphone(struct cubee_capture *c,bool allowed)
{
    if (!c) return -EINVAL;
    pthread_mutex_lock(&c->sound_lock);
    c->allowed=allowed;
    int a=0,b=0;
    if (!allowed) {
        a=cubee_set_locked(c,1,false);
        b=cubee_set_locked(c,3,false);
        // 不能确认设备已停止采集时主动断开共享连接。
        // 调用方仍然获得关闭失败的错误。
        if ((a || b) && c->sound) {
            cubee_sound_destroy(c->sound);
            c->sound=NULL;
        }
    }
    pthread_mutex_unlock(&c->sound_lock);
    return a ? a : b;
}

// 仅读取当前权限，不能用其绕过真正打开设备时的复核。
// 该状态只反映本地授权。
// 远端请求仍要检查房间、发送者及对应设备能力。
bool cubee_sound_allowed(struct cubee_capture *c)
{
    if (!c) return false;
    pthread_mutex_lock(&c->sound_lock);
    bool allowed=c->allowed;
    pthread_mutex_unlock(&c->sound_lock);
    return allowed;
}

// 返回服务端确认的能力位，失败不生成默认值。
// 能力发现与媒体帧读取互不依赖。
// 硬件没有明确声明的能力不能通过接收到的包类型推断。
int cubee_sound_capabilities(struct cubee_capture *c,unsigned *caps)
{
    if (!c || !caps) return -EINVAL;
    pthread_mutex_lock(&c->sound_lock);
    int rc=cubee_sound_open(c);
    if (!rc) {
        pthread_mutex_lock(&c->sound->lock);
        rc=c->sound->failure;
        *caps=c->sound->caps;
        pthread_mutex_unlock(&c->sound->lock);
    }
    pthread_mutex_unlock(&c->sound_lock);
    return rc;
}

// 获取一帧已经检查过时长的监听数据。禁用后不交付已排队帧。
// 调用者只能拿到当前已授权世代的一帧。
// 没有数据时保持输出参数不变。
int cubee_sound_next(struct cubee_capture *c,struct cubee_frame *out)
{
    if (!c || !out) return -EINVAL;
    pthread_mutex_lock(&c->sound_lock);
    struct cubee_sound *s=c->sound;
    int rc=0;
    // 获取方向锁之前已完成总权限复核。
    // 撤销动作和领取载荷不可能同时修改队列。
    if (s && c->allowed) {
        pthread_mutex_lock(&s->lock);
        rc=s->failure;
        if (!rc && s->count && s->active[1]) {
            *out=cubee_up_pop(s);
            rc=1;
        }
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&c->sound_lock);
    return rc;
}

// 调用端以单调递增的微秒 PTS 调度 Opus。设备帧与 RTP 包分开处理。
// 输入已经过订阅者和 SID 复核。
// 这里再次检查音频格式及长度，避免畸形远端样本进入设备。
int cubee_sound_play(struct cubee_capture *c,const struct cubee_frame *f)
{
    if (!c || !f || !f->timestamp_us || !f->duration_us ||
        cubee_sound_duration(f->payload,f->payload_size)!=f->duration_us) return -EINVAL;
    pthread_mutex_lock(&c->sound_lock);
    struct cubee_sound *s=c->sound;
    // 没有活动扬声器时不得报告写入成功。
    // 输出超时由会话控制层收口处理。
    int rc=-ENOTCONN;
    if (s) {
        pthread_mutex_lock(&s->lock);
        if (s->failure || s->talk_error) rc=s->failure ? s->failure : s->talk_error;
        else if (s->active[2]) rc=cubee_sound_write(s,2,true,f);
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&c->sound_lock);
    return rc;
}

// 只有本世代播放确认才对外报告已经发声。
// 控制成功仅说明对讲方向已开启。
// 播放状态由当前世代的独立事件决定。
int cubee_sound_status(struct cubee_capture *c,bool *playing)
{
    if (!c || !playing) return -EINVAL;
    pthread_mutex_lock(&c->sound_lock);
    struct cubee_sound *s=c->sound;
    int rc=-ENOTCONN;
    if (s) {
        pthread_mutex_lock(&s->lock);
        *playing=s->playing;
        rc=s->failure ? s->failure : s->talk_error;
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&c->sound_lock);
    return rc;
}

// 在最后租约释放时回收共享端点。锁覆盖整个关闭过程。
// 该入口可以在采集启动失败时调用。
// 没有创建过声音连接时无需额外回收。
void cubee_sound_close(struct cubee_capture *c)
{
    pthread_mutex_lock(&c->sound_lock);
    if (c->sound) cubee_sound_destroy(c->sound);
    c->sound=NULL;
    pthread_mutex_unlock(&c->sound_lock);
}
