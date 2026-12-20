// 只接受由已绑定观看者发送的回放控制。每次窗口变更都必须带上一代编号。
#define _GNU_SOURCE
#include "player.h"
#include <errno.h>
#include <stdio.h>
#include <mbedtls/sha256.h>

// UTC 只允许平台固定格式，排除设备未对时时间，避免本机时区改变请求语义。
// 将分解后的结果重新格式化，可拒绝时间库自动修正的非法日期。
// 只允许 UTC 后缀 Z。
// 时区偏移和额外的小数位都不属于回放业务格式。
int64_t cubee_playback_utc(const char *s)
{
    if (!s || strlen(s)!=24 || s[19]!='.' || s[23]!='Z' || strspn(s+20,"0123456789")!=3)
        return 0;
    struct tm tm={0};
    // 解析器返回的结束位置必须恰好指向毫秒分隔符。
    // 缺失任何时间段都必须拒绝。
    if (strptime(s,"%Y-%m-%dT%H:%M:%S",&tm)!=s+19) return 0;
    // 转换与操作系统当前显示时区无关。
    // 支持范围从 2020 年起，到 2100 年之前。
    time_t sec=timegm(&tm);
    char check[21];
    if (sec<1577836800 || (int64_t)sec>=4102444800LL ||
        strftime(check,sizeof(check),"%Y-%m-%dT%H:%M:%S",&tm)!=19 || strncmp(check,s,19)) return 0;
    // 先扩展再乘微秒单位。
    // 避免在 ARMv7 上发生中间结果截断。
    return (int64_t)sec*1000000+strtol(s+20,NULL,10)*1000;
}

// JSON 层完成 UTF-8 校验，身份上限按字符数和字节数分别检查。
// 输入使用 JSON 文档提供的有效 UTF-8。
// UTF-8 续字节不单独计字符。
bool cubee_playback_id(const char *id)
{
    if (!id || !*id || strlen(id)>256) return false;
    unsigned n=0;
    for (const unsigned char *p=(const unsigned char *)id;*p;++p) n+=(*p&192)!=128;
    return n<=64;
}

// 打开和拖动时只接收调用方显式选择的 UTC 窗口。
// 暂停保留当前位置，恢复从最近可用的恢复点重新读。
// 构造副本后再提交目标。
// 任一字段非法均不能改变正在播放的位置和代号。
static const char *cubee_target(struct cubee_player *p,const char *kind,yyjson_val *args,
                                struct cubee_selection *t)
{
    *t=p->selection;
    // 停止不要求之前已打开文件。
    // 即使本机读者已经回收，也允许重复关闭。
    if (!strcmp(kind,"playback.stop")) {
        *t=(struct cubee_selection){0};
        return NULL;
    }
    // 只有显式布尔值可改变播放意图。
    // 拖动时强制提供该值，避免暂停状态被意外恢复。
    yyjson_val *play=yyjson_obj_get(args,"play");
    if (play && !yyjson_is_bool(play)) return "BAD_PAYLOAD";
    if (!strcmp(kind,"playback.open")) {
        // 录像 ID 仍是目录内部的逻辑标识。
        // 客户端不能提供任意文件路径决定读取内容。
        const char *id=cubee_text(args,"recordingId",256);
        const char *end=cubee_text(args,"endAt",24),*gap=cubee_text(args,"gapPolicy",16);
        *t=(struct cubee_selection){.at=cubee_playback_utc(cubee_text(args,"positionAt",24)),
                                    .play=!play || yyjson_get_bool(play)};
        if (!cubee_playback_id(id) || !t->at || (!end && yyjson_obj_get(args,"endAt")) ||
            (!gap && yyjson_obj_get(args,"gapPolicy"))) return "BAD_PAYLOAD";
        strcpy(t->id,id);
        // 结束时刻是排他边界。
        // 空窗口以及倒序时间区间均不允许进入目录查找。
        if (end && *end && (t->end=cubee_playback_utc(end))<=t->at) return "BAD_PAYLOAD";
        yyjson_val *rate=yyjson_obj_get(args,"rate"),*audio=yyjson_obj_get(args,"audioEnabled");
        // 非整数速率是格式错误。
        // 合法但不支持的整数倍速有独立的拒绝码。
        if (rate && !yyjson_is_int(rate)) return "BAD_PAYLOAD";
        if (rate && yyjson_get_int(rate)!=1) return "RATE_UNSUPPORTED";
        if (audio && !yyjson_is_bool(audio)) return "BAD_PAYLOAD";
        // 历史录音与实时麦克风权限独立。
        // 这里分别判断授权和本机处理能力。
        t->audio=yyjson_get_bool(audio);
        if (t->audio && !p->scope->audio) return "AUDIO_NOT_ALLOWED";
        if (t->audio && (!p->executable || !*p->executable)) return "UNSUPPORTED_AUDIO";
        // 省略间隙策略沿用跳过。
        // 未知策略不允许静默降级。
        if (gap && *gap && strcmp(gap,"skip") && strcmp(gap,"stop")) return "BAD_PAYLOAD";
        t->stop_gap=gap && !strcmp(gap,"stop");
        return NULL;
    }
    // 定位、暂停和恢复必须已有目标。
    // 与停止不同，无法从空闲状态推断当前文件。
    if (!*t->id) return "INVALID_STATE";
    if (!strcmp(kind,"playback.seek")) {
        t->at=cubee_playback_utc(cubee_text(args,"positionAt",24));
        if (!play || !t->at) return "BAD_PAYLOAD";
        t->play=yyjson_get_bool(play);
    } else {
        // 恢复仅适用于暂停或重复播放状态。
        // 结束之后需要重新选择位置。
        t->play=!strcmp(kind,"playback.resume");
        if (t->play && strcmp(p->phase,"playing") && strcmp(p->phase,"paused"))
            return "INVALID_STATE";
        // 暂停保留最后已发送的时间点。
        // 不能依据当前系统时钟推算文件位置。
        if (p->position) t->at=p->position;
    }
    return NULL;
}

// 每个有效动作只推进一次 generation。心跳与查询不改变播放历史。
// 先验证载荷，再决定是否需要核对上一代编号。
// 查询和保活在所有状态下都可执行。
static int cubee_request(struct cubee_player *p,const char *id,const char *kind,
                         yyjson_val *args,struct cubee_saved *save)
{
    const char *code=NULL;
    bool query=!strcmp(kind,"playback.state.get");
    bool ping=!strcmp(kind,"playback.ping");
    bool pause=!strcmp(kind,"playback.pause"),resume=!strcmp(kind,"playback.resume");
    bool stop=!strcmp(kind,"playback.stop");
    struct cubee_selection t={0};
    yyjson_val *gen=yyjson_obj_get(args,"expectedGeneration");
    if (!yyjson_is_obj(args)) code="BAD_PAYLOAD";
    // 已定义的可选字段允许缺省。
    // 显式 null 不能悄悄被解释为默认值。
    static const char *const fields[]={"expectedGeneration","recordingId","positionAt","endAt",
                                       "play","rate","audioEnabled","gapPolicy"};
    for (unsigned i=0;i<8;++i)
        if (yyjson_is_null(yyjson_obj_get(args,fields[i]))) code="BAD_PAYLOAD";
    // 查询能力不会改变播放选择。
    // 只有查询状态返回完整能力表。
    if (!code && (query || ping)) {
        p->heartbeat=cubee_play_time(CLOCK_MONOTONIC);
        return cubee_play_emit(p,"ack",id,"COMPLETED",query,save);
    }
    // 未知控制类型不能进入媒体状态机。
    // 避免新协议客户端触发意外的旧设备动作。
    if (!code && !(stop || pause || resume || !strcmp(kind,"playback.open") ||
        !strcmp(kind,"playback.seek"))) code="UNSUPPORTED_TYPE";
    // generation 可以为初始零值，但必须显式出现。
    // 超过精确整数范围时无法安全比较。
    if (!code && (!yyjson_is_uint(gen) || yyjson_get_uint(gen)>9007199254740991ULL)) code="BAD_PAYLOAD";
    // 目标解析以前先检查版本，避免过时请求对当前播放生效。
    // 过期代号也不应续租观看。
    if (!code && yyjson_get_uint(gen)!=p->generation) code="STALE_GENERATION";
    if (!code) code=cubee_target(p,kind,args,&t);
    if (code) return cubee_play_emit(p,"ack",id,code,false,save);
    p->heartbeat=cubee_play_time(CLOCK_MONOTONIC);
    // 请求与当前事实一致时直接完成。
    // 不要中断播放再重开同一文件。
    if ((pause && !strcmp(p->phase,"paused")) || (resume && !strcmp(p->phase,"playing")) ||
        (stop && !strcmp(p->phase,"idle")))
        return cubee_play_emit(p,"ack",id,"COMPLETED",false,save);
    // 拒绝超过编号容量的操作。
    // 不可回绕到零冒充新建会话。
    if (p->generation>=9007199254740991ULL)
        return cubee_play_emit(p,"ack",id,"RESOURCE_LIMIT",false,save);
    return cubee_play_select(p,kind,id,save,t);
}

// 幂等键由已授权的唯一接收者和请求号构成，指纹使用原始 JSON。
// 即使同名重发的字段顺序发生变化，也必须按旧端行为拒绝。
// 只有当前设备和观看会话的请求才能取得对应回复。
// 不能利用其他房间的身份重放历史数据。
static int cubee_handle(struct cubee_player *p,yyjson_val *root)
{
    const char *id=cubee_text(root,"reqId",39),*kind=cubee_text(root,"type",64);
    if (!id || !*id || !kind || !yyjson_equals_str(yyjson_obj_get(root,"sessionId"),p->session) ||
        !yyjson_equals_str(yyjson_obj_get(root,"deviceId"),p->device) ||
        !yyjson_equals_str(yyjson_obj_get(root,"source"),"viewer") ||
        !yyjson_equals_str(yyjson_obj_get(root,"target"),"device")) return 0;
    // 摘要只用于原有业务要求的重放冲突检查。
    // 不会对未授权的输入产生可查询状态。
    uint8_t digest[32];
    if (mbedtls_sha256(p->input.body,p->input.size,digest,0)) return -EIO;
    struct cubee_saved *save=NULL;
    int64_t now=cubee_play_time(CLOCK_MONOTONIC);
    // 始终先查找精确命中，再考虑过期记录复用。
    // 不能在遍历中覆盖尚未匹配的历史命令。
    for (unsigned i=0;i<62;++i) {
        struct cubee_saved *x=&p->cache[i];
        // 同一标识的变更重发返回拒绝。
        // 原来的结果仍需保留给合法重试。
        if (x->wire && !strcmp(x->id,id)) {
            if (memcmp(x->digest,digest,32)) return cubee_play_emit(p,"ack",id,"BAD_PAYLOAD",false,NULL);
            return cubee_room_data(p->room,p->scope->viewer,CUBEE_PLAY_TOPIC,(uint8_t *)x->wire,strlen(x->wire));
        }
        if (!x->wire || (x->completed && now-x->completed>=60000000)) save=x;
    }
    // 信封版本与回放主题必须同时匹配。
    // 使用错误版本时不推进序号水位。
    if (yyjson_get_uint(yyjson_obj_get(root,"schemaVersion"))!=1 ||
        !yyjson_equals_str(yyjson_obj_get(root,"topic"),CUBEE_PLAY_TOPIC))
        return cubee_play_emit(p,"ack",id,"UNSUPPORTED_VERSION",false,NULL);
    uint64_t seq=yyjson_get_uint(yyjson_obj_get(root,"seq"));
    if (!seq || seq>9007199254740991ULL || seq<=p->watermark)
        return cubee_play_emit(p,"ack",id,"STALE_SEQ",false,NULL);
    // 进入时间验证前已经接受新序号。
    // 即使请求随后过期也不能重放更低的编号。
    p->watermark=seq;
    double ts=yyjson_get_num(yyjson_obj_get(root,"ts"));
    double expiry=yyjson_get_num(yyjson_obj_get(root,"expiresAt"));
    // 窗口以秒为单位比较。
    // 过期时间同时受本地当前时间和业务授权截止时间限制。
    double seconds=cubee_play_time(CLOCK_REALTIME)/1e6;
    if (ts>=expiry || expiry-ts>10 || expiry<=seconds || expiry>p->scope->until_us/1e6 || expiry>seconds+10)
        return cubee_play_emit(p,"ack",id,"EXPIRED",false,NULL);
    // 所有槽位都在使用时明确报告忙。
    // 不能把尚未完成的开窗命令直接淘汰。
    if (!save) return cubee_play_emit(p,"ack",id,"BUSY",false,NULL);
    free(save->wire);
    save->wire=NULL;
    save->completed=0;
    save->generation=0;
    strcpy(save->id,id);
    // 只有准备进入实际业务处理时才登记。
    // 后续准备、完成或失败共享这个缓存条目。
    memcpy(save->digest,digest,32);
    return cubee_request(p,id,kind,yyjson_obj_get(root,"payload"),save);
}

// 只接受已授权观看者和独立回放主题，避免跨房间或语音命令误用。
// 单条消息的正文不跨本次处理借用。
// 来自其他参与者的数据直接丢弃。
static int cubee_received(struct cubee_player *p)
{
    int rc;
    // 仅输出消息长度、身份和主题是否匹配。禁止记录实际会话、身份或正文。
    fprintf(stderr,"playback rx size=%zu viewer=%d topic=%d\n",p->input.size,
            !strcmp(p->input.sender,p->scope->viewer),!strcmp(p->input.topic,CUBEE_PLAY_TOPIC));
    // 回放控制的包预算与直播语音不同。
    // 设备不能在这两个协议之间隐式转换请求。
    if (strcmp(p->input.sender,p->scope->viewer) || strcmp(p->input.topic,CUBEE_PLAY_TOPIC) ||
        !p->input.size || p->input.size>4096) return 0;
    yyjson_doc *doc=yyjson_read((const char *)p->input.body,p->input.size,0);
    rc=cubee_handle(p,yyjson_doc_get_root(doc));
    yyjson_doc_free(doc);
    return rc;
}

// 单轮读取受可靠队列容量限制。先处理已经到达的选择，再考虑提交上一轮的首帧。
// 连续拖动只保留最新有效操作，错误、重投和状态查询不占用准备槽。
int cubee_play_control(struct cubee_player *p)
{
    for (unsigned i=0;i<32;++i) {
        int rc=cubee_room_receive(p->room,&p->input);
        if (rc!=1) return rc;
        rc=cubee_received(p);
        if (rc) return rc;
    }
    return 0;
}
