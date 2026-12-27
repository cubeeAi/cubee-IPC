// 录像回归测试只替换块设备身份探测。目录、文件、提交、摘要、容器均走生产实现。
// 每次运行创建独立临时目录，禁止通过命令行或环境变量指定删除目标。
#include "runner.h"
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

// 只有测试链接此包装符号，生产程序没有允许普通目录的运行模式。
// 包装函数只接受这个模板生成的唯一路径。
// 目录名由 mkdtemp 随机生成。
static atomic_uint fixture_mount = 1;
static char root[] = "/tmp/cubee-recording-XXXXXX";
static struct cubee_storage_options storage = {"/dev/mmcblk0p1","/tmp",root};

// 固定测试目录描述符，真实文件操作仍经 storage 模块的文件类型和路径检查。
int __wrap_cubee_storage_open(const struct cubee_storage_options *o, bool full, struct cubee_directory *d)
{
    (void)full;
    // 测试不放宽生产代码的路径限制。
    // 路径不同意味着误接入真实配置，应立即终止。
    assert(o && EQ(o->recording_root,root));
    // 只取无符号链接的目录句柄。
    // 存储层的后续文件操作相对此句柄执行。
    int fd = open(root,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    assert(fd >= 0);
    struct stat s;
    // 设备号来自临时目录所在的文件系统。
    // 换卷则通过挂载编号的变化模拟。
    assert(!fstat(fd,&s));
    *d = (struct cubee_directory){.fd=fd,.device=s.st_dev,.options=*o,.mount_id=atomic_load(&fixture_mount)};
    // 卷号含有大小写可区分的字符。
    // 删除测试会同时验证规范化和错误卷拒绝。
    strcpy(d->volume_id,"12EF3456");
    strcpy(d->identity,"test");
    return 0;
}

// 让测试只核对已创建的临时目录，绝不尝试挂载真实介质。
int __wrap_cubee_mount_status(const struct cubee_storage_options *o, uint64_t device, bool strict,
                              struct cubee_storage_report *report)
{
    // 包装接口验证请求确实来自当前目录。
    // 严格设备探测不能进入此单测。
    assert(!strict && device && EQ(o->recording_root,root));
    report->mount_id = atomic_load(&fixture_mount);
    report->reason = "";
    return 0;
}

// 定义一台临时写者。测试主动喂帧，因此不创建 MPP 和检测线程。
static struct cubee_recorder *cubee_test_writer(bool event, bool audio)
{
    // 按生产结构分配完整状态，避免占用测试线程栈。
    // 开关由场景分别设置。
    struct cubee_recorder *r = calloc(1,sizeof(*r));
    assert(r);
    // 短文件周期便于少量样本触发真实轮转。
    // 仍保留生产配置要求的最小预留量。
    r->opt = (struct cubee_recording_options){.storage=storage,.audio=audio,.enabled=true,
        .mode=event ? "events" : "continuous",.max_segments=16,.usage_percent=95,
        .reserve_bytes=4194304,.sync_seconds=1,.segment_seconds=1,.stop_when_inactive=true};
    r->event = event;
    // 测试进程可能复用低编号文件描述符。
    // 未打开时必须使用负数。
    r->fd = -1;
    r->quota = 67108864;
    // 删除与检测接口会获取生产锁。
    // 即便单线程注入也要先完成初始化。
    assert(!pthread_mutex_init(&r->store_mutex,NULL));
    assert(!pthread_mutex_init(&r->timeline_mutex,NULL));
    atomic_init(&r->stop,false);
    atomic_init(&r->snapshot_done,false);
    // 使用真实属性校验约束夹具。
    // 测试目录也要遵守单写者锁。
    assert(!cubee_recording_validate(&r->opt));
    assert(!cubee_storage_open(&storage,false,&r->dir));
    assert((r->lock = cubee_directory_lock(&r->dir)) >= 0);
    return r;
}

// 模拟断电时仅关闭描述符，不提交测试期末内存中的媒体。
static void cubee_test_close(struct cubee_recorder *r)
{
    // 刻意跳过引擎结束流程。
    // 下一写者只能根据已落盘的检查点恢复。
    if (r->fd >= 0) assert(!close(r->fd));
    assert(!close(r->lock));
    assert(!cubee_directory_close(&r->dir));
    // 引擎持有帧副本和未发布索引。
    // 关闭文件不会释放这些用户态资源。
    cubee_engine_clear(r);
    assert(!pthread_mutex_destroy(&r->timeline_mutex));
    assert(!pthread_mutex_destroy(&r->store_mutex));
    free(r);
}

// 仅删除本次创建的普通文件，unlinkat 不能递归删除目录。
static void cubee_test_reset(void)
{
    // 清理范围仅限本次临时目录。
    // 遇到子目录时中止，禁止递归删除。
    DIR *d = opendir(root);
    assert(d);
    struct dirent *e;
    while ((e = readdir(d))) {
        // 目录自身和父目录必须跳过。
        // 其他名称由系统枚举返回。
        if (EQ(e->d_name,".") || EQ(e->d_name,"..")) continue;
        assert(!unlinkat(dirfd(d),e->d_name,0));
    }
    assert(!closedir(d));
}

// 人工构造访问单元，仅验证结构、时间和容器，不推断实际解码质量。
// 测试参数集描述全高清画面。
// 混用两种起始码以覆盖 Annex B 分割路径。
static const uint8_t avc[] = {
    0,0,0,1,0x67,0x42,0xc0,0x28,0xd9,0,0x78,2,0x27,0xe5,0x84,0,0,3,0,4,0,0,3,0,0xf0,0x3c,0x60,0xc9,0x20,
    0,0,1,0x68,0xce,0x3c,0x80,0,0,1,0x65,0x88,0x80};
// 另一组参数包含 VPS、SPS 和 PPS。
// 首个视频样本为 HEVC 随机访问单元。
static const uint8_t hevc[] = {
    0,0,0,1,0x40,1,0x80,0,0,0,1,0x42,1,1,1,0x60,0,0,3,0,0x90,0,0,3,0,0,3,0,0x78,
    0xa0,3,0xc0,0x80,0x10,0xe5,0x96,0x66,0x69,0x24,0xca,0xe0,0x10,0,0,3,0,0x10,
    0,0,3,1,0xe0,0x80,0,0,0,1,0x44,1,0x80,0,0,0,1,0x26,1,0x80};

// 音频 ADTS 首部宣告八字节帧，尾部一个字节仅参与容器边界测试。
static const uint8_t adts[] = {255,241,96,64,1,31,252,0x80};
// 产生一个独立可解码结构的关键帧。
// 每个样本的持续时间与一帧 AAC 相同。
static void cubee_test_frame(struct cubee_recorder *r, int64_t utc, unsigned index, bool h)
{
    // 观察墙钟和编码时间保持固定偏差。
    // 递增序号使测试能发现误判的帧缺口。
    struct cubee_capture_frame in = {.sequence=index+1,.observed_us=utc+index*64000,
        .frame={.kind=h ? CUBEE_FRAME_H265 : CUBEE_FRAME_H264,.flags=1,.timestamp_us=US+index*64000,
        .duration_us=64000,.width=1920,.height=1080,.payload=h ? hevc : avc,
        .payload_size=h ? sizeof(hevc) : sizeof(avc)}};
    if (r->opt.audio) {
        // 音频先于同时间的视频到达。
        // 验证待匹配的 AAC 不会被误认为过期。
        struct cubee_capture_frame audio = in;
        audio.frame.kind = 9;
        audio.frame.payload = adts;
        audio.frame.payload_size = sizeof(adts);
        // 夹具中多个帧共用只读负载。
        // 引擎不能修改或接管这些输入。
        assert(!cubee_engine_push(r,&audio));
    }
    // 最后一帧由场景调用结束接口提交。
    // 其余帧在下一关键帧到达时写盘。
    assert(!cubee_engine_push(r,&in));
}

// 测试平台属性完整替换、越界、重复字段和异板通道。
static void cubee_test_settings(void)
{
    // 从空配置开始，检查完整属性可独立解析。
    // 后续故意发送不完整对象。
    struct cubee_recording_options o = {0};
    const char policy[] = "{\"enabled\":true,\"mode\":\"events\",\"audioEnabled\":true,"
        "\"clipDurationSec\":600,\"preRecordSec\":10,\"postRecordSec\":20,"
        "\"retriggerSec\":30,\"stopWhenInactive\":true}";
    // 首次成功后校验音频及预录字段。
    // 解析失败时不能部分覆盖旧配置。
    assert(!cubee_recording_settings(policy,sizeof(policy)-1,&o));
    assert(o.enabled && o.audio && o.stop_when_inactive && o.pre_record_sec == 10);
    assert(cubee_recording_settings("{}",2,&o) == -EINVAL && o.enabled);
    // 检测设置由通道数组表示。
    // 省略灵敏度时应采用正式的默认值。
    const char channel[] = "[{\"channel\":0,\"types\":[\"person\",\"motion\"],\"enabled\":true}]";
    assert(!cubee_detection_settings_read(channel,sizeof(channel)-1,&o.policy));
    assert(o.policy.sensitivity == 50 && EQ(o.policy.types[1],"motion"));
    // 只更改通道编号，保持其余字段完全一致。
    // 保证失败确实来自设备能力限制。
    char changed[sizeof(channel)];
    strcpy(changed,channel);
    *strchr(changed,'0') = '1';
    assert(cubee_detection_settings_read(changed,strlen(changed),&o.policy) == -ENOTSUP);
    // 空数组应清除旧通道定义。
    // 不能沿用之前的类别。
    assert(cubee_detection_settings_read("[]",2,&o.policy) == 0 && !o.policy.present);
}

// 从 IDR 写盘到回放、按完整 GOP 导出、确认报告、卷号验证和删除。
// 所有路径都重新打开已提交文件，避免只检查写入时的内存对象。
static void cubee_test_media(bool h, bool audio)
{
    // 关闭真实采集，分别测试有无音频的容器。
    // 两种编码共用同一读写断言。
    struct cubee_recorder *r = cubee_test_writer(false,audio);
    // 时间对齐到毫秒便于核对上报边界。
    // 不依赖固定的过期日期。
    int64_t utc = cubee_record_now()/1000*1000;
    // 四次独立关键帧应形成四个完整分片。
    // 最后一个仍须在停录时保存。
    for (unsigned i = 0; i < 4; ++i) cubee_test_frame(r,utc,i,h);
    assert(!cubee_engine_finish(r,"stop") && r->size == 1);
    // 分别保留平台身份和卡上文件身份。
    // 删除后不能引用被移除的历史项。
    char logical[37], id[42];
    strcpy(logical,r->history[0].logical);
    strcpy(id,r->history[0].id);
    // 从正式目录读回索引。
    // 写者的临时索引已经释放。
    struct cubee_index *x = NULL;
    assert(!cubee_index_read(&r->dir,id,&x));
    // 结束时间必须包含最后一帧时长。
    // 依据写入配置核对音频轨声明。
    assert(x->complete && x->count == 4 && x->end == utc+256000 && x->audio == audio);
    assert(EQ(x->codec,h ? "h265" : "h264"));
    // 查询结果由调用者释放。
    // 整个窗口只有一个实体，不应返回多余游标。
    char *json = NULL;
    assert(!cubee_recording_query(&storage,utc,utc+US,1,"",&json));
    assert(strstr(json,id) && !strstr(json,"nextCursor"));
    free(json);
    // 首个样本内部位置应定位到对应初始化信息。
    // 左闭右开语义排除精确终点。
    assert(!cubee_recording_locate(&storage,utc+1000,&json) && strstr(json,"initBytes"));
    free(json);
    assert(cubee_recording_locate(&storage,x->end,&json) == -ENOENT);
    // 请求落在关键帧后一个毫秒的位置。
    // 解码从关键帧而非任意字节开始。
    struct cubee_playback_info info;
    struct cubee_playback_reader *reader;
    assert(!cubee_recording_open_playback(&storage,logical,utc+1000,0,&reader,&info));
    assert(info.position_us == utc && info.end_us == utc+256000 && info.has_audio == audio);
    struct cubee_playback_frame frame;
    // 每次调用重新取得借用帧。
    // 前一次的媒体指针不得跨读取保留。
    for (unsigned i = 0; i < 4; ++i) {
        assert(!cubee_recording_next(reader,&frame));
        // 核对回放时间轴与原始帧间隔。
        // 音频返回时必须移除 ADTS 传输头。
        assert(frame.at_us == utc+i*64000 && frame.frame.duration_us == 64000);
        assert(frame.audio_count == (unsigned)audio);
        if (audio) assert(frame.audio[0].at_us == frame.at_us && frame.audio[0].size == 1);
    }
    // 自然耗尽不应映射为媒体丢失。
    // 关闭会归还会话独占的目录和帧。
    assert(EQ(cubee_recording_next(reader,&frame),"EOF"));
    assert(!cubee_recording_close_playback(reader));
    // 整段导出的流长度必须与已提交文件一致。缩短预算触发容量错误。
    struct cubee_export_scope s = {logical,"12EF3456",utc,x->end,0,x->bytes};
    struct cubee_export_reader *exported = NULL;
    uint64_t total = 0;
    // 允许的传输总量恰好覆盖整段。
    // 读取前即可确定请求长度。
    assert(!cubee_recording_export(&storage,&s,&exported,&total) && total == x->bytes);
    // 故意使用无法对齐媒体盒的小缓冲。
    // 最后一次短读也必须计入总量。
    uint8_t buf[37];
    ssize_t n;
    while ((n = cubee_export_read(exported,buf,sizeof(buf))) > 0) total -= n;
    // 读取结束后仍需进行介质复核。
    // 关闭后的对象不能再用于重试。
    assert(!n && !total && !cubee_export_check(exported) && !cubee_export_close(exported));
    // 只减少一个字节也不能超额导出。
    // 失败调用不交付部分读者。
    --s.max_bytes;
    assert(cubee_recording_export(&storage,&s,&exported,&total) == -EFBIG);
    // 重复读取直到收到确认，业务包和原始时间戳保持不变。
    char file[65];
    unsigned part;
    // 平台使用逻辑身份，进度文件采用物理身份。
    // 单包确认的本地序号从一开始。
    assert(!cubee_recording_report(&storage,file,&part,&json));
    assert(strstr(json,logical) && part == 1 && EQ(file,id));
    free(json);
    // 确认后取下一份应得到空队列。
    // 进度不能随重复轮询回退。
    assert(!cubee_recording_report_mark(&storage,file,part));
    assert(cubee_recording_report(&storage,file,&part,&json) == -ENOENT);
    // 先尝试对错误卷发出相同删除请求。
    // 随后对正确卷应仍可完成删除。
    assert(EQ(cubee_recording_delete(&r->opt,r,"00000000",logical),"VOLUME_MISMATCH"));
    assert(EQ(cubee_recording_delete(&r->opt,r,"12ef3456",logical),""));
    assert(!r->size);
    // 索引副本持有自己的内存。
    // 目录回收不会使此副本自动释放。
    cubee_index_free(x);
    cubee_test_close(r);
    cubee_test_reset();
}

// 检测输入只在测试时间轴内注入，模拟同一事件跨多个物理段。
// 已完成成员不能在逻辑事件结束之前对外播放。
static void cubee_test_event(void)
{
    // 尾录长度超过整个测试时间窗。
    // 这里仅测试时长轮转和显式事件结束。
    struct cubee_recorder *r = cubee_test_writer(true,false);
    r->opt.post_record_sec = 3;
    r->detecting = true;
    // 触发和检测证据使用同一采集时刻。
    // 允许瞬时存在的首次和末次相同。
    r->timeline.hits[0] = (struct cubee_hit){US,1};
    r->timeline.count = 1;
    r->timeline.active[1] = (struct cubee_mark){.id="det-1",.target="person",.first=US,.last=US};
    // 总时长超过一个物理文件周期。
    // 连续编码时间应在跨段后仍可拼接。
    int64_t utc = cubee_record_now()/1000*1000-1200000;
    for (unsigned i = 0; i < 20; ++i) cubee_test_frame(r,utc,i,false);
    // 第一段已提交，第二段尚在写入。
    // 播放入口应识别活动标记。
    assert(r->size == 1);
    struct cubee_playback_info info;
    struct cubee_playback_reader *reader;
    // 同一个逻辑事件的所有成员共用回放入口。
    // 完成前按未找到处理。
    const char *logical = r->history[0].logical;
    assert(EQ(cubee_recording_open_playback(&storage,logical,utc,0,&reader,&info),"RECORDING_NOT_FOUND"));
    // 以事件结束原因封闭进行中的文件。
    // 完成后无需重启即可再次查询。
    assert(!cubee_engine_finish(r,"event_end") && r->size == 2);
    assert(!cubee_recording_open_playback(&storage,logical,utc,0,&reader,&info));
    // 连续范围应合并相邻物理段。
    // 返回每一个视频样本再关闭读者。
    assert(info.range.end_us == utc+1280000);
    struct cubee_playback_frame frame;
    for (unsigned i = 0; i < 20; ++i) assert(!cubee_recording_next(reader,&frame));
    assert(!cubee_recording_close_playback(reader));
    // 平台应收到完整事件消息。
    // 跨物理段不会把模式改为连续录像。
    char file[65], *json;
    unsigned part;
    assert(!cubee_recording_report(&storage,file,&part,&json));
    assert(strstr(json,"det-1") && strstr(json,"events"));
    free(json);
    cubee_test_close(r);
    cubee_test_reset();
}

// 回调只记录确认时刻，不读取活动索引。下方用正式发件箱独立核对两条链路。
struct cubee_alarm_test {
    unsigned count;
    uint64_t policy;
    char ids[4][65], occurred[25];
};

// 零表示关闭期间即使目标持续出现也不生成待补发任务。
static uint64_t cubee_test_policy(void *ctx)
{
    return ((struct cubee_alarm_test *)ctx)->policy;
}

// 目标顺序和首次确认时间与录像时间轴的输入保持一致。
static void cubee_test_notice(void *ctx,const struct cubee_notice *v,const char *occurred,const char *recording)
{
    struct cubee_alarm_test *a = ctx;
    const char *targets[] = {"person","vehicle","pet","motion"};
    unsigned i = a->count++%4;
    assert(EQ(v->target,targets[i]) && v->policy==a->policy);
    // 只有第一组确认可能早于文件分配。再次确认必须使用新身份。
    if (a->count<=4) {
        strcpy(a->ids[i],v->detection);
        strcpy(a->occurred,occurred);
    } else {
        assert(!EQ(a->ids[i],v->detection));
        assert(*recording);
    }
}

// 从过滤完成的四类目标出发，经过真实写者、跨段和最终索引。
// 关闭期间保留检测，再开启也不能把持续在场误认为首次出现。
static void cubee_test_alerts(bool event,bool enabled)
{
    struct cubee_recorder *r = cubee_test_writer(event,false);
    struct cubee_alarm_test a = {.policy=enabled};
    r->opt.notice_policy = cubee_test_policy;
    r->opt.notice_context = &a;
    r->opt.notify = cubee_test_notice;
    r->opt.post_record_sec = 10;
    r->detecting = true;
    int64_t utc = cubee_record_now()/1000*1000-2*US;
    // 每帧都是关键帧，十六帧后进入第二个物理文件。
    // 直至切段之后才移走目标，跨段仍是第一次确认的身份。
    for (unsigned i=0; i<22; ++i) {
        if (i==4) a.policy=1;
        cubee_timeline_confirm(r,US+i*64000,15);
        cubee_test_frame(r,utc,i,false);
        assert(a.count==(enabled ? 4u : 0u));
    }
    char first[4][65], when[25];
    assert(!cubee_iso(when,utc));
    if (enabled) assert(EQ(a.occurred,when));
    for (unsigned i=0; i<4; ++i) {
        strcpy(first[i],r->timeline.active[i+1].id);
        if (enabled) assert(EQ(first[i],a.ids[i]));
    }
    // 三秒以上无命中后所有类别都应该重新触发。窗口尾录仍然有效。
    for (unsigned i=22; i<=70; ++i) {
        cubee_timeline_confirm(r,US+i*64000,i==70 ? 15 : 0);
        cubee_test_frame(r,utc,i,false);
    }
    assert(a.count==(enabled ? 8u : 4u));
    assert(!cubee_engine_finish(r,event ? "event_end" : "stop"));
    char file[65], *json;
    unsigned part;
    assert(!cubee_recording_report(&storage,file,&part,&json));
    // 同一批检测即使没有生成告警也必须出现在录像索引。
    assert(strstr(json,when));
    for (unsigned i=0; i<4; ++i) assert(strstr(json,first[i]));
    free(json);
    cubee_test_close(r);
    cubee_test_reset();
}

// 模拟已提交后掉电且部分尾部未提交，恢复只保留有效 GOP。
static void cubee_test_recovery(void)
{
    // 用两次关键帧触发首次检查点。
    // 第二组仅位于写者内存。
    struct cubee_recorder *r = cubee_test_writer(false,false);
    int64_t utc = cubee_record_now();
    cubee_test_frame(r,utc,0,false);
    cubee_test_frame(r,utc,1,false);
    // 记下最后一次可信的文件边界。
    // 恢复结果不能包含随后附加的字节。
    assert(r->x && r->x->count == 1);
    uint64_t bytes = r->x->bytes;
    // 只破坏检查点后的未提交区域。
    // 恢复时应截断尾部而非丢弃整个文件。
    assert(!cubee_record_write(r->fd,"uncommitted",11));
    cubee_test_close(r);
    // 新写者没有前次的内存状态。
    // 真实恢复函数必须能单独判定媒体长度。
    r = cubee_test_writer(false,false);
    assert(!cubee_store_recover(r) && r->size == 1);
    // 历史占用还包含重新生成的正式索引。
    // 正式媒体本身应与检查点等长。
    assert(r->history[0].bytes == bytes+r->history[0].index.size);
    size_t cached = 0;
    // 重新打开序列化后的历史。
    // 校验其文件尺寸和修改时间仍匹配。
    struct cubee_history *history = cubee_history_load(&r->dir,&cached);
    assert(history && cached == 1);
    assert(cubee_history_match(&r->dir,r->history[0].id,history,cached));
    free(history);
    // 同一目录快照损坏时必须回到正式索引路径。
    // 不允许因缓存失效而删除已经提交的媒体。
    assert(!cubee_save(&r->dir,".cubee-history-v1","bad",3,true));
    assert(!cubee_history_load(&r->dir,&cached) && !cached);
    cubee_test_close(r);
    // 再次获取全新写者，绕过损坏缓存。
    // 有效正式段必须仍然可用。
    r = cubee_test_writer(false,false);
    assert(!cubee_store_recover(r) && r->size == 1);
    cubee_test_close(r);
    cubee_test_reset();
}

// 测试进程只允许选择帧差，避免读取真实模型或访问硬件。
// 首个请求可故意返回失败，用来证明属性不会在硬件拒绝时提前生效。
static atomic_int detector_failure;
static atomic_uint detector_calls;
// 模拟真实控制协议的请求边界。
// 应答缓冲属于调用方，函数不保留其地址。
int __wrap_cubee_capture_control(struct cubee_capture *c, unsigned op, const void *in, size_t len,
                                void *out, size_t capacity, size_t *written)
{
    (void)c;
    // 关闭分析通道没有请求体或返回体。
    // 其他调用限定为帧差请求。
    if (op == 5) { assert(!len && !capacity); return 0; }
    const uint8_t *req = in;
    assert(op == 4 && len == 6 && req[0] == 2 && req[1] == 8);
    // 错误注入发生在生成任何观察之前。
    // 返回系统错误以测试热更新回滚。
    assert(capacity >= 12 && written);
    int failure = atomic_load(&detector_failure);
    if (failure) return failure;
    // 给出带采集时钟的有效观察，强移动在自动模式下也立即成立。
    // 同步回执必须等待该观察通过解码。
    uint8_t raw[12] = {3,0,1,8};
    // 采用采集服务约定的小端微秒表示。
    // 每次调用推进一次时钟。
    uint64_t pts = US+atomic_fetch_add(&detector_calls,1)*333333;
    for (int i = 4; i < 12; ++i) { raw[i] = (uint8_t)pts; pts >>= 8; }
    memcpy(out,raw,sizeof(raw));
    *written = sizeof(raw);
    // 给测试线程让出调度机会。
    // 避免无硬件等待时产生无界忙循环。
    usleep(1000);
    return 0;
}

// 封面测试只创建最小的 SOF 片段来验证尺寸检查。
// 不能据此推断真实 JPEG 可解码或硬件截图效果。
int __wrap_cubee_capture_snapshot(struct cubee_capture *c, uint64_t *pts, uint8_t **jpeg, size_t *size)
{
    (void)c;
    // 构造宽高均为六十四的基础帧头。
    // 无需保存任何真实图像。
    const uint8_t frame[] = {255,216,255,192,0,11,8,0,64,0,64,1,1,17,0,255,217};
    *pts = US+1000;
    // 返回值遵循媒体服务的堆分配约定。
    // 截图工作线程负责在结束后释放。
    *jpeg = malloc(sizeof(frame));
    assert(*jpeg);
    memcpy(*jpeg,frame,sizeof(frame));
    *size = sizeof(frame);
    return 0;
}

// 从无检测切换到移动检测，先确认失败回滚，再确认成功观察。
// 随后关闭并验证存在区间进入历史事实，待触发信号不得再次起录。
static void cubee_test_detection(void)
{
    struct cubee_recorder *r = cubee_test_writer(true,false);
    // 此场景仅启动检测工作者。
    // 使用真实条件变量验证回执和退出路径。
    atomic_init(&r->stop_detector,false);
    // 使用与生产工作者相同的时钟，避免让单测等待依赖系统时间。
    pthread_condattr_t attr;
    assert(!pthread_condattr_init(&attr));
    assert(!pthread_condattr_setclock(&attr,CLOCK_MONOTONIC));
    assert(!pthread_cond_init(&r->policy_ready,&attr));
    assert(!pthread_condattr_destroy(&attr));
    assert(!pthread_create(&r->detector,NULL,cubee_detector_run,r));
    // 选择自动帧差避免打开板载模型。
    // 单个强移动足以生成一次触发。
    struct cubee_detection_settings s = {.present=true,.enabled=true,.automatic=true,
        .types={"motion"},.sensitivity=50};
    atomic_store(&detector_failure,-EIO);
    // 硬件失败不能对外承诺属性已生效。
    // 读取的仍应是上一次成功的策略。
    assert(cubee_recorder_detection(r,&s) == -EIO);
    assert(!r->opt.policy.enabled);
    // 使用相同属性重试，去掉错误注入。
    // 确认成功来自一次有效观察。
    // 手动副路占用内存时媒体服务返回忙。
    // 旧策略保持不变，下一次请求可以主动唤醒暂停中的检测。
    atomic_store(&detector_failure,-EBUSY);
    assert(cubee_recorder_detection(r,&s) == -EBUSY);
    assert(!r->opt.policy.enabled);
    atomic_store(&detector_failure,0);
    assert(!cubee_recorder_detection(r,&s));
    // 持有时间轴互斥锁再检查采集结果。
    // 工作者可能已经开始第二次采样。
    pthread_mutex_lock(&r->timeline_mutex);
    assert(r->timeline.count && r->timeline.hits[r->timeline.head].mask == 8);
    assert(r->opt.policy.enabled && r->timeline.observed);
    pthread_mutex_unlock(&r->timeline_mutex);
    // 关闭通道应冻结此前的存在证据。
    // 队列中旧命中的许可必须同步撤销。
    s.enabled = false;
    assert(!cubee_recorder_detection(r,&s));
    pthread_mutex_lock(&r->timeline_mutex);
    assert(!r->opt.policy.enabled && r->timeline.marks);
    assert(!r->timeline.hits[r->timeline.head].mask);
    // 停止标志和广播配合解除条件等待。
    // 退出完成前不能销毁同步对象。
    atomic_store(&r->stop_detector,true);
    pthread_cond_broadcast(&r->policy_ready);
    pthread_mutex_unlock(&r->timeline_mutex);
    assert(!pthread_join(r->detector,NULL));
    assert(!pthread_cond_destroy(&r->policy_ready));
    cubee_test_close(r);
    cubee_test_reset();
}

// 封面必须对应真实媒体覆盖，失效身份和未许可的资源引用不能写入。
static void cubee_test_cover(void)
{
    // 测试授权开启截图，使用包装的媒体请求。
    // 不会申请真实摄像头。
    struct cubee_recorder *r = cubee_test_writer(false,false);
    r->opt.cover = r->leased = true;
    r->opt.privacy_epoch = 7;
    int64_t utc = cubee_record_now()/1000*1000;
    cubee_test_frame(r,utc,0,false);
    cubee_test_frame(r,utc,1,false);
    struct cubee_cover c;
    // 正在写入的片段不得进入上传队列。
    // 结束时允许等待异步截图返回。
    assert(cubee_cover_next(&storage,&c) == -ENOENT);
    assert(!cubee_engine_finish(r,"stop"));
    assert(!cubee_cover_next(&storage,&c));
    // 旧图可在本地读取，但不能再以新策略上传。
    assert(c.privacy_epoch==7);
    cubee_cover_policy_begin();
    cubee_cover_policy_end(8);
    cubee_cover_policy_begin();
    assert(!cubee_cover_current(&c));
    cubee_cover_policy_release();
    ++c.privacy_epoch;
    assert(cubee_cover_update(&storage,&c)==-ESTALE);
    --c.privacy_epoch;
    // 已提交任务应能取回原始图片。
    // 读取者负责释放自己的图片副本。
    uint8_t *jpeg;
    assert(!cubee_cover_image(&storage,&c,&jpeg));
    assert(jpeg[0] == 255 && jpeg[1] == 216);
    free(jpeg);
    // 同一文件只接受原始的时间和摘要。
    // 不能诱导上传模块把另一个时钟的图片当作此录像封面。
    uint64_t pts = c.pts;
    c.pts = US-1;
    assert(cubee_cover_image(&storage,&c,&jpeg) == -ESTALE);
    assert(cubee_cover_update(&storage,&c) == -ESTALE);
    c.pts = pts;
    // 资源引用不能携带外部下载地址。
    // 拒绝后保留原任务供完成确认。
    strcpy(c.media_ref,"https://invalid.invalid/x");
    assert(cubee_cover_update(&storage,&c) == -EINVAL);
    c.media_ref[0] = 0;
    // 完成状态持久化后队列应为空。
    // 重复轮询不得再次安排相同上传。
    c.done = true;
    assert(!cubee_cover_update(&storage,&c));
    assert(cubee_cover_next(&storage,&c) == -ENOENT);
    // 已结束封面从工作集退出。媒体回收时必须再次唤醒以清理状态。
    char path[80];
    snprintf(path,sizeof(path),"%s.cover",r->history[0].id);
    assert(!cubee_store_collect(r,0));
    assert(cubee_cover_next(&storage,&c) == -ENOENT);
    struct cubee_file_stamp stamp;
    assert(cubee_directory_stamp(&r->dir,path,&stamp) == -ENOENT);
    cubee_test_close(r);
    cubee_test_reset();
}

// 三个物理成员共 600 个不同身份，恰好超过单个待发文件上限。
// 待发第一项有 16 包，第二项有 3 包，分包总数在各页保持不变。
static void cubee_test_long_event(void)
{
    // 保持事件窗口跨越全部三个文件。
    // 通过显式切段关闭最后一个媒体段。
    struct cubee_recorder *r = cubee_test_writer(true,false);
    r->opt.post_record_sec = 4;
    r->timeline.hits[0] = (struct cubee_hit){US,1};
    r->timeline.count = 1;
    // 写入时间向前偏移，窗口覆盖所有合成样本。
    // 无需等待真实录像时长。
    int64_t utc = cubee_record_now()/1000*1000-3*US;
    for (unsigned i = 0; i < 36; ++i) cubee_test_frame(r,utc,i,false);
    assert(!cubee_store_finish(r,"split"));
    assert(r->size == 3);
    // 只改变测试目录内的正式索引，不修改执行器或设备。
    // 每个检测身份只存在于一个物理段，强制跨文件分配报告包。
    for (unsigned i = 0; i < 3; ++i) {
        struct cubee_index *x;
        // 按正式索引逐个注入检测事实。
        // 一次仅保留一个完整成员在内存中。
        assert(!cubee_index_read(&r->dir,r->history[i].id,&x));
        x->marks = 200;
        // 固定宽度编号令字典顺序与生成顺序一致。
        // 每个成员的身份集合互不重叠。
        for (unsigned j = 0; j < x->marks; ++j) {
            struct cubee_mark *m = &x->mark[j];
            snprintf(m->id,sizeof(m->id),"det-%04u",200*i+j);
            strcpy(m->target,"person");
            // 区间相对当前文件的采集起点。
            // 所有检测必须位于已有媒体范围。
            m->first = j;
            m->last = j+1;
        }
        // 重新提交索引后释放该成员。
        // 报告生成应从磁盘读回新增事实。
        assert(!cubee_index_store(&r->dir,x));
        cubee_index_free(x);
    }
    // 关闭逻辑事件后才能取得待发报告。
    // 多文件使用同一份全局分包总数。
    assert(!cubee_store_close_event(r));
    for (unsigned i = 0; i < 19; ++i) {
        char file[65], *json;
        unsigned part;
        // 每次模拟平台取一包并逐项确认。
        // 不能跳过任何本地待发进度。
        assert(!cubee_recording_report(&storage,file,&part,&json));
        yyjson_doc *doc = yyjson_read(json,strlen(json),0);
        assert(doc);
        // 业务分包序号从零开始。
        // 最后一包只携带剩余二十四条。
        yyjson_val *params = GET(yyjson_doc_get_root(doc),"params");
        assert(yyjson_get_uint(GET(params,"partIndex")) == i);
        assert(yyjson_get_uint(GET(params,"partCount")) == 19);
        assert(yyjson_arr_size(GET(params,"detections")) == (i == 18 ? 24u : 32u));
        // 文档和序列化结果分别释放。
        // 确认写入应独立于这些缓存。
        yyjson_doc_free(doc);
        free(json);
        assert(!cubee_recording_report_mark(&storage,file,part));
    }
    cubee_test_close(r);
    cubee_test_reset();
}

// 模拟原路径重新挂载，旧读者与旧写者均不能将新卡当成原卷。
// 第二轮用同一个临时媒体做损坏注入，校验失败后的重复读取。
static void cubee_test_media_changed(void)
{
    struct cubee_recorder *r = cubee_test_writer(false,false);
    int64_t utc = cubee_record_now()/1000*1000;
    // 每个关键帧构成一个独立分片。
    // 第一片预取后改变挂载编号，下一次实际读取必须重新核验。
    for (unsigned i = 0; i < 3; ++i) cubee_test_frame(r,utc,i,false);
    assert(!cubee_engine_finish(r,"stop"));
    struct cubee_history *h = &r->history[0];
    struct cubee_playback_info info;
    struct cubee_playback_reader *reader;
    struct cubee_playback_frame frame;
    assert(!cubee_recording_open_playback(&storage,h->logical,utc,0,&reader,&info));
    assert(!cubee_recording_next(reader,&frame));
    // 导出会话与回放独立打开目录。
    // 只有换卡前的媒体长度可用于本次申请。
    struct cubee_export_scope scope = {h->logical,"12EF3456",utc,utc+192000,0,h->media.size};
    struct cubee_export_reader *exported;
    uint64_t total = 0;
    assert(!cubee_recording_export(&storage,&scope,&exported,&total));
    atomic_fetch_add(&fixture_mount,1);
    assert(EQ(cubee_recording_next(reader,&frame),"RECORDING_REMOVED"));
    assert(cubee_export_check(exported) == -ENOENT);
    assert(EQ(cubee_recording_delete(&r->opt,r,"12EF3456",h->logical),"STORAGE_UNAVAILABLE"));
    assert(!cubee_export_close(exported));
    assert(!cubee_recording_close_playback(reader));
    // 恢复原始挂载身份后再改动测试文件。
    // 生产目录接口禁止覆盖成品，这里仅在 mkdtemp 内直接模拟介质错误。
    atomic_fetch_sub(&fixture_mount,1);
    char file[64];
    snprintf(file,sizeof(file),"%s.mp4",h->id);
    int fd = openat(r->dir.fd,file,O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    assert(fd >= 0);
    struct cubee_index *x;
    assert(!cubee_index_read(&r->dir,h->id,&x));
    // 改变第二片最后一个字节，不改变文件大小。
    // 即使索引边界有效，读取时也要发现摘要不一致。
    off_t offset = x->parts[1].offset+x->parts[1].length-1;
    uint8_t b;
    assert(pread(fd,&b,1,offset) == 1);
    b ^= 1;
    assert(pwrite(fd,&b,1,offset) == 1 && !close(fd));
    cubee_index_free(x);
    assert(!cubee_recording_open_playback(&storage,h->logical,utc,0,&reader,&info));
    assert(!cubee_recording_next(reader,&frame));
    // 失败后不得复用已经释放的旧分片。
    // 重复调用必须返回一致的终态。
    assert(EQ(cubee_recording_next(reader,&frame),"MEDIA_CORRUPT"));
    assert(EQ(cubee_recording_next(reader,&frame),"MEDIA_CORRUPT"));
    assert(!cubee_recording_close_playback(reader));
    cubee_test_close(r);
    cubee_test_reset();
}

// 长事件超过可用段数时，退役段失去媒体但应保留首次命中。
// 播放只开放仍在目录的成员，报告必须包含历史触发。
static void cubee_test_retired(void)
{
    struct cubee_recorder *r = cubee_test_writer(true,false);
    r->opt.max_segments = 2;
    r->opt.post_record_sec = 6;
    r->detecting = true;
    r->timeline.hits[0] = (struct cubee_hit){US,1};
    r->timeline.count = 1;
    r->timeline.active[1] = (struct cubee_mark){.id="det-retired",.target="person",.first=US,.last=US};
    // 产生四个物理成员，前两个必须进入退役。
    // 窗口尾部仍保持同一个事件身份。
    int64_t utc = cubee_record_now()/1000*1000-3*US;
    for (unsigned i = 0; i < 55; ++i) cubee_test_frame(r,utc,i,false);
    assert(r->retired == 2 && r->retired_bytes);
    char id[37], file[65], *json;
    strcpy(id,r->w.facts->logical);
    assert(!cubee_engine_finish(r,"event_end"));
    assert(!r->retired && !r->retired_bytes && r->size == 2);
    unsigned part;
    assert(!cubee_recording_report(&storage,file,&part,&json));
    assert(strstr(json,"det-retired") && strstr(json,id));
    free(json);
    // 首个成员的时间已无法访问。
    // 当前保留的最老成员仍能作为回放入口。
    assert(cubee_recording_locate(&storage,utc,&json) == -ENOENT);
    struct cubee_playback_info info;
    struct cubee_playback_reader *reader;
    assert(!cubee_recording_open_playback(&storage,id,utc+32*64000,0,&reader,&info));
    assert(!cubee_recording_close_playback(reader));
    cubee_test_close(r);
    cubee_test_reset();
}

// 所有测试共享一个受控临时目录，各场景间清空测试文件。
int main(void)
{
    // 目录随机建立后才允许运行文件用例。
    // 最后由 rmdir 验证没有残留项。
    assert(mkdtemp(root));
    cubee_test_settings();
    cubee_test_media(false,false);
    cubee_test_media(true,true);
    cubee_test_event();
    cubee_test_recovery();
    cubee_test_detection();
    // 四类目标与两种录像模式共用确认逻辑，分别覆盖启用及中途恢复。
    cubee_test_alerts(true,true);
    cubee_test_alerts(true,false);
    cubee_test_alerts(false,true);
    cubee_test_alerts(false,false);
    cubee_test_cover();
    cubee_test_long_event();
    cubee_test_media_changed();
    cubee_test_retired();
    assert(!rmdir(root));
    return 0;
}
