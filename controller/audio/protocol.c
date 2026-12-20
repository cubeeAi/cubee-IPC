// viewer 身份先由房间名册核对，JSON 只表达业务请求，不提供授权。
#define _POSIX_C_SOURCE 200809L
#include "voice.h"
#include <errno.h>
#include <stdio.h>
#include <time.h>

// 使用 UTC 秒和小数部分，避免把 RTC 时间戳误作业务过期时间。
// 请求过期值由平台协议给出。
// 时钟异常不能伪造一个有效的当前时间。
double cubee_voice_now(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_REALTIME,&t)) return -1;
    return t.tv_sec+t.tv_nsec/1e9;
}

// 单包最大 1024 字节，递归深度限制同时适用于未知扩展字段。
// 同级出现相同键时拒绝整个包，不依赖解析器选择第一个或最后一个值。
// 单个 JSON 对象内多个同名字段可能在不同客户端得到不同解释。
// 逐个比较首次访问的字段指针，禁止重复解释。
static bool cubee_unique(yyjson_val *v,unsigned depth)
{
    if (!v || depth>12) return false;
    yyjson_val *k,*x;
    size_t i,n;
    // 完整键长度必须与 C 字符串一致。
    // 拒绝用转义零字节隐藏键名后缀。
    yyjson_obj_foreach(v,i,n,k,x) {
        if (strlen(yyjson_get_str(k))!=yyjson_get_len(k) ||
            yyjson_obj_get(v,yyjson_get_str(k))!=x || !cubee_unique(x,depth+1)) return false;
    }
    // 数组内部仍可能包含对象。
    // 不能只校验控制信封而忽略嵌套对象。
    yyjson_arr_foreach(v,i,n,x) if (!cubee_unique(x,depth+1)) return false;
    return true;
}

// 外层结构无法确认时不回显未知内容。已确认身份才允许返回语义错误。
// 输出结构由调用者清零。
// 成功后所有保留字段均为独立副本。
// 对应文档在本次调用结束时释放。
const char *cubee_voice_decode(struct cubee_voice *v,struct cubee_voice_request *r)
{
    const struct cubee_user_data *msg=&v->input;
    // 话音和画质使用同一消息主题。
    // 其他类型的 DataPacket 不得被误解释为音频控制。
    if (!msg->size || msg->size>1024 || strcmp(msg->topic,CUBEE_VOICE_TOPIC)) return NULL;
    // 按接收时的真实长度读取 JSON。
    // 不会把未使用的接收区当作消息尾部。
    yyjson_doc *doc=yyjson_read((const char *)msg->body,msg->size,0);
    yyjson_val *root=yyjson_doc_get_root(doc);
    // 业务请求号要能直接用于 ackOf。
    // 限制按 UTF-8 字节数计算。
    const char *id=cubee_text(root,"reqId",39), *kind=cubee_text(root,"type",31);
    const char *code=NULL;
    // 先验证协议版本和消息流向。
    // 只有明确由 viewer 发往 device 的请求才会改变设备状态。
    if (!cubee_unique(root,0) || !id || !*id || !kind ||
        yyjson_get_uint(yyjson_obj_get(root,"schemaVersion"))!=1 ||
        !yyjson_equals_str(yyjson_obj_get(root,"topic"),CUBEE_VOICE_TOPIC) ||
        !yyjson_equals_str(yyjson_obj_get(root,"source"),"viewer") ||
        !yyjson_equals_str(yyjson_obj_get(root,"target"),"device")) goto done;
    strcpy(r->id,id);
    strcpy(r->kind,kind);
    // 身份来自经过 SFU 核对的消息元数据。
    // JSON 内不包含可替代发送者认证的凭据。
    strcpy(r->sender,msg->sender);
    // 设备标识和会话标识缺一不可。
    // 匹配失败要与业务字段错误使用不同响应。
    code="SESSION_MISMATCH";
    if (!yyjson_equals_str(yyjson_obj_get(root,"sessionId"),v->session) ||
        !yyjson_equals_str(yyjson_obj_get(root,"deviceId"),v->device)) goto done;
    // 只允许可由 JavaScript 精确表达的非零序号。
    r->seq=yyjson_get_uint(yyjson_obj_get(root,"seq"));
    // 控制时间使用秒，可以带小数。
    // 不能接受把字符串自动转换为浮点时刻。
    r->ts=yyjson_get_num(yyjson_obj_get(root,"ts"));
    r->expires=yyjson_get_num(yyjson_obj_get(root,"expiresAt"));
    // 正常请求有效五秒。
    // 比较时只允许微秒以内的浮点表示误差。
    double ttl=r->expires-r->ts;
    yyjson_val *p=yyjson_obj_get(root,"payload");
    code="BAD_PAYLOAD";
    // 序号上限与 JavaScript 可精确表示的整数范围一致。
    // 要求载荷显式为对象，空数组不是空配置。
    if (!r->seq || r->seq>9007199254740991ULL || r->ts<=0 || r->expires>253402300799.0 ||
        ttl<4.999999 || ttl>5.000001 || !yyjson_is_obj(p)) goto done;
    // 未知画质名交给业务层返回不支持。
    // 空字符串属于请求缺少必要参数。
    if (!strcmp(kind,"live.quality.set")) {
        const char *quality=cubee_text(p,"quality",99);
        if (!quality || !*quality) goto done;
        strcpy(r->value,quality);
    } else if (!strcmp(kind,"audio.talk.set") || !strcmp(kind,"audio.mic.set")) {
        // 开关必须为布尔类型。
        // 零、一和字符串都不能隐式获得开启权限。
        yyjson_val *enabled=yyjson_obj_get(p,"enabled");
        if (!yyjson_is_bool(enabled)) goto done;
        r->enabled=yyjson_get_bool(enabled);
        if (!strcmp(kind,"audio.talk.set") && (r->enabled || yyjson_obj_get(p,"trackSid"))) {
            // 开启对讲必须明确绑定音轨。
            // 停止不要求携带 SID，以便音轨离场后仍能关闭扬声器。
            const char *sid=cubee_text(p,"trackSid",99);
            if (!sid || !*sid) goto done;
            strcpy(r->value,sid);
        }
    } else if (strcmp(kind,"audio.state.get")) {
        // 未知操作仍可返回协议级拒绝。
        // 不能使用默认动作触发实际设备。
        code="UNSUPPORTED_TYPE";
        goto done;
    }
    code="";
done:
    yyjson_doc_free(doc);
    return code;
}

// AEC 需要独立的硬件验证；全双工能力不代表消回声已实现。
// 每个状态字段都取自当前会话事实。
// 总权限、监听和对讲分别呈现。
static bool cubee_voice_fields(struct cubee_voice *v,yyjson_mut_doc *d,yyjson_mut_val *p,bool caps)
{
    yyjson_mut_val *state=yyjson_mut_obj_add_obj(d,p,"state");
    // 设备没有监听能力时优先报告不支持。
    // 具备能力但被本地授权关闭时报告禁用。
    const char *mic=!(v->caps&1) ? "unsupported" : !v->microphone ? "disabled" :
                    v->listen && !v->mic_pending ? "publishing" : "idle";
    // 正在准备的对讲不能提前报告 ready。
    // 真实播放事件到达后才转为 playing。
    const char *talk=!(v->caps&2) ? "unsupported" : (!v->talk || v->talk_pending) ? "idle" :
                     v->playing ? "playing" : "ready";
    if (!state || !yyjson_mut_obj_add_bool(d,state,"microphoneEnabled",v->microphone) ||
        !yyjson_mut_obj_add_bool(d,state,"listenEnabled",v->listen && !v->mic_pending) ||
        !yyjson_mut_obj_add_str(d,state,"micState",mic) ||
        !yyjson_mut_obj_add_bool(d,state,"talkEnabled",v->talk && !v->talk_pending) ||
        !yyjson_mut_obj_add_str(d,state,"talkState",talk) ||
        (v->talk && !v->talk_pending && !yyjson_mut_obj_add_str(d,state,"talkTrackSid",v->sid)) ||
        (v->error && !yyjson_mut_obj_add_str(d,state,"errorCode",v->error))) return false;
    // 常规开关回执不附带重复能力。
    // 完整能力只在成功查询中出现。
    if (!caps) return true;
    yyjson_mut_val *c=yyjson_mut_obj_add_obj(d,p,"capabilities");
    return c && yyjson_mut_obj_add_bool(d,c,"listen",v->caps&1) &&
        yyjson_mut_obj_add_bool(d,c,"talk",v->caps&2) && yyjson_mut_obj_add_bool(d,c,"aec",false) &&
        ((v->caps&3)==3 ? yyjson_mut_obj_add_str(d,c,"duplexMode",v->caps&4 ? "FULL_DUPLEX" : "HALF_DUPLEX")
                         : yyjson_mut_obj_add_null(d,c,"duplexMode"));
}

// 画质回执始终带上当前生效的尺寸和轨道，不将用户请求当作成功事实。
// 实际码流身份与当前质量状态同时返回。
// 客户端可以据此忽略切换之前的过时回执。
static bool cubee_quality_fields(yyjson_mut_doc *d,yyjson_mut_val *p,const struct cubee_quality_state *q)
{
    yyjson_mut_val *s=yyjson_mut_obj_add_obj(d,p,"state");
    return s && yyjson_mut_obj_add_str(d,s,"quality",q->quality) &&
        yyjson_mut_obj_add_uint(d,s,"width",q->width) && yyjson_mut_obj_add_uint(d,s,"height",q->height) &&
        yyjson_mut_obj_add_uint(d,s,"fps",q->fps) && yyjson_mut_obj_add_str(d,s,"videoTrackSid",q->sid) &&
        yyjson_mut_obj_add_str(d,s,"videoCodec",q->codec) && yyjson_mut_obj_add_uint(d,s,"generation",q->generation);
}

// ACK 与状态通知共享同一序号。通知不带 reqId 与 ackOf。
// 只保存通过幂等检查的请求，重复投递使用原始字节。
// 回复由接收控制的同一线程编码。
// 没有后台任务在发送后继续引用文档内存。
int cubee_voice_ack(struct cubee_voice *v,const struct cubee_voice_request *r,const char *code,
                    const struct cubee_quality_state *quality,struct cubee_voice_reply *save)
{
    struct cubee_controls *ctl=quality ? &v->quality : &v->audio;
    // 输出序号由设备单独维护。
    // 业务关联使用原始请求号，不能用递增序号替代。
    uint64_t seq=++ctl->response;
    char id[40];
    snprintf(id,sizeof(id),"%s-%llu",quality ? "live" : "ack",(unsigned long long)seq);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    if (!d) return -ENOMEM;
    yyjson_mut_val *root=yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,root);
    yyjson_mut_val *p=yyjson_mut_obj_add_obj(d,root,"payload");
    // 已接受只表示进入硬件执行阶段。
    // 完成才说明操作达到了可报告的终态。
    bool ok=!strcmp(code,"COMPLETED") || !strcmp(code,"ACCEPTED");
    bool valid=root && p && yyjson_mut_obj_add_uint(d,root,"schemaVersion",1) &&
        yyjson_mut_obj_add_str(d,root,"topic",CUBEE_VOICE_TOPIC) &&
        yyjson_mut_obj_add_str(d,root,"source","device") && yyjson_mut_obj_add_str(d,root,"target","viewer") &&
        yyjson_mut_obj_add_str(d,root,"type",r ? "ack" : "audio.state") &&
        yyjson_mut_obj_add_str(d,root,"deviceId",v->device) && yyjson_mut_obj_add_str(d,root,"sessionId",v->session) &&
        yyjson_mut_obj_add_uint(d,root,"seq",seq) && yyjson_mut_obj_add_real(d,root,"ts",cubee_voice_now()) &&
        (!r || (yyjson_mut_obj_add_str(d,root,"reqId",id) && yyjson_mut_obj_add_str(d,root,"ackOf",r->id) &&
            yyjson_mut_obj_add_bool(d,p,"ok",ok) && yyjson_mut_obj_add_str(d,p,"code",code))) &&
        ((r && !quality && !strcmp(r->kind,"live.quality.set")) || (quality ? cubee_quality_fields(d,p,quality) :
            cubee_voice_fields(v,d,p,ok && r && !strcmp(r->kind,"audio.state.get"))));
    // 编码后再次检查整条 UTF-8 消息的总预算。
    // 不能把截断的 JSON 作为成功回复。
    size_t size=0;
    char *wire=valid ? yyjson_mut_write(d,0,&size) : NULL;
    yyjson_mut_doc_free(d);
    if (!wire) return -ENOMEM;
    int rc=size>1024 ? -EMSGSIZE : 0;
    // 请求回执只定向发送给本次实际发起人。
    // 主动状态通知则送往已登记且仍在场的观看者。
    if (!rc && r) rc=cubee_room_send(v->room,r->sender,(uint8_t *)wire,size);
    if (!r) {
        for (int i=0;!rc && i<8;++i)
            if (cubee_room_present(v->room,ctl->viewer[i]))
                rc=cubee_room_send(v->room,ctl->viewer[i],(uint8_t *)wire,size);
    }
    // 缓存中始终只有最后一次成功提交的字节。
    // 终态替换 ACCEPTED 时释放旧副本。
    // 只记录本机生成的结果与发送状态，不回显控制正文或发送者身份。
    if (quality) fprintf(stderr,"quality ack result=%s size=%zu generation=%llu width=%u height=%u fps=%u send=%d\n",
                         code,size,(unsigned long long)quality->generation,quality->width,quality->height,quality->fps,rc);
    else if (r) fprintf(stderr,"voice ack result=%s size=%zu send=%d\n",code,size,rc);
    if (save && !rc) {
        free(save->wire);
        save->wire=wire;
    } else free(wire);
    return rc;
}

// 事实变化时向已经查询过本会话音频的观看者报告新快照。
int cubee_voice_state(struct cubee_voice *v)
{
    return cubee_voice_ack(v,NULL,"",NULL,NULL);
}
