// 回放侧所有时间输出 UTC 毫秒格式，未产生的事实明确输出 null。
#define _POSIX_C_SOURCE 200809L
#include "player.h"
#include <errno.h>
#include <stdio.h>

// 时间字段复制进 JSON 文档，局部缓冲区不跨函数借用。
// 零值仅表示窗口中尚无该时间点。
// 录像起始时间另有校时约束，不与零值冲突。
static bool cubee_stamp(yyjson_mut_doc *d,yyjson_mut_val *s,const char *name,int64_t us)
{
    if (!us) return yyjson_mut_obj_add_null(d,s,name);
    struct tm tm;
    // 按标准库 UTC 转换，不受用户设置的 OSD 时区影响。
    // 保留毫秒精度时直接截取微秒的小数部分。
    time_t sec=(time_t)(us/1000000);
    char buf[25];
    return gmtime_r(&sec,&tm) && strftime(buf,sizeof(buf),"%Y-%m-%dT%H:%M:%S",&tm)==19 &&
        snprintf(buf+19,6,".%03dZ",(int)(us/1000%1000))==5 &&
        yyjson_mut_obj_add_strcpy(d,s,name,buf);
}

// 未播放时不能回显上一代已关闭的音视频 SID。
// 无轨道时仍要输出显式 null。
// 客户端据此解除上一代视频或声音绑定。
static bool cubee_optional(yyjson_mut_doc *d,yyjson_mut_val *s,const char *name,const char *value)
{
    return value && *value ? yyjson_mut_obj_add_str(d,s,name,value) : yyjson_mut_obj_add_null(d,s,name);
}

// 快照只反映已核验的存储信息。暂停保留位置，准备时不宣称已经建轨成功。
// 属性名称保持平台已有约定。
// 本机只开放 local、sd0 和零号通道这一种范围。
static bool cubee_snapshot(struct cubee_player *p,yyjson_mut_doc *d,yyjson_mut_val *payload)
{
    yyjson_mut_val *s=yyjson_mut_obj_add_obj(d,payload,"state");
    // 只有 playing 可以对外暴露轨道身份。
    // 准备和暂停状态不要求收看端继续订阅。
    bool playing=!strcmp(p->phase,"playing");
    if (!s || !yyjson_mut_obj_add_uint(d,s,"generation",p->generation) ||
        !yyjson_mut_obj_add_str(d,s,"phase",p->phase) || !yyjson_mut_obj_add_str(d,s,"source","local") ||
        !yyjson_mut_obj_add_str(d,s,"storageId","sd0") || !yyjson_mut_obj_add_uint(d,s,"channel",0) ||
        !cubee_optional(d,s,"recordingId",p->selection.id) ||
        !cubee_stamp(d,s,"requestedAt",p->requested) || !cubee_stamp(d,s,"positionAt",p->position) ||
        !cubee_stamp(d,s,"windowEndAt",p->info.end_us) || !yyjson_mut_obj_add_uint(d,s,"rate",1) ||
        !yyjson_mut_obj_add_bool(d,s,"audioEnabled",p->selection.audio) ||
        !yyjson_mut_obj_add_str(d,s,"gapPolicy",p->selection.stop_gap ? "stop":"skip") ||
        !cubee_optional(d,s,"videoTrackSid",playing ? cubee_room_video_sid(p->room) : NULL) ||
        !cubee_optional(d,s,"audioTrackSid",playing && p->selection.audio ? cubee_room_audio_sid(p->room):NULL))
        return false;
    // 错误码与正常结束原因单独表达。
    // 自然结束不应触发客户端错误回退。
    if (p->error && !yyjson_mut_obj_add_str(d,s,"errorCode",p->error)) return false;
    if (p->reason && !yyjson_mut_obj_add_str(d,s,"reason",p->reason)) return false;
    if (p->next && !cubee_stamp(d,s,"nextAvailableAt",p->next)) return false;
    // 未完成首个索引时音轨能力未知。
    // 没有音轨的已检查录像则返回明确的 false。
    if (!(p->known ? yyjson_mut_obj_add_bool(d,s,"hasAudio",p->info.has_audio) :
                    yyjson_mut_obj_add_null(d,s,"hasAudio"))) return false;
    // 不存在有效覆盖区间时不输出虚假起止点。
    // 正常覆盖时间以实际关键帧为准。
    if (!p->info.range.start_us) return yyjson_mut_obj_add_null(d,s,"range");
    yyjson_mut_val *range=yyjson_mut_obj_add_obj(d,s,"range");
    return range && cubee_stamp(d,range,"startAt",p->info.range.start_us) &&
        cubee_stamp(d,range,"endAt",p->info.range.end_us);
}

// 能力和本次授权分开报告，音频由媒体服务离线转码。
// 是否可以调用转码器由本机配置决定。
// 是否允许播放本段音频由服务端授权决定。
static bool cubee_capabilities(struct cubee_player *p,yyjson_mut_doc *d,yyjson_mut_val *payload)
{
    yyjson_mut_val *c=yyjson_mut_obj_add_obj(d,payload,"capabilities");
    // 速率支持范围与实际调度器一致。
    // 不会对外声明尚未支持的加速播放。
    yyjson_mut_val *rates=yyjson_mut_obj_add_arr(d,c,"rates");
    return c && rates && yyjson_mut_arr_add_uint(d,rates,1) &&
        yyjson_mut_obj_add_bool(d,c,"video",true) && yyjson_mut_obj_add_bool(d,c,"audio",p->executable && *p->executable) &&
        yyjson_mut_obj_add_bool(d,c,"audioAllowed",p->scope->audio) &&
        yyjson_mut_obj_add_str(d,c,"seekPrecision","keyframe");
}

// 控制、进度与间隙通知采用相同的单调输出序号。
// 只缓存 ACK，状态通知不消耗请求重放容量。
// 消息只发往当前被授权的观看者。
// 设备生成的 reqId 只在当前进程内关联诊断。
// ackOf 引用原控制命令，不能与输出序号混用。
int cubee_play_emit(struct cubee_player *p,const char *kind,const char *id,
                    const char *code,bool caps,struct cubee_saved *save)
{
    // 客户端使用 JavaScript 数值。
    // 超过精确整数边界会破坏幂等判断。
    if (++p->outgoing>9007199254740991ULL) return -EOVERFLOW;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    if (!d) return -ENOMEM;
    char req[40];
    snprintf(req,sizeof(req),"pb-%llx",(unsigned long long)p->outgoing);
    yyjson_mut_val *root=yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,root);
    yyjson_mut_val *payload=yyjson_mut_obj_add_obj(d,root,"payload");
    bool valid=payload && yyjson_mut_obj_add_uint(d,root,"schemaVersion",1) &&
        yyjson_mut_obj_add_str(d,root,"topic",CUBEE_PLAY_TOPIC) && yyjson_mut_obj_add_str(d,root,"type",kind) &&
        yyjson_mut_obj_add_str(d,root,"reqId",req) && yyjson_mut_obj_add_str(d,root,"sessionId",p->session) &&
        yyjson_mut_obj_add_str(d,root,"deviceId",p->device) && yyjson_mut_obj_add_str(d,root,"source","device") &&
        yyjson_mut_obj_add_str(d,root,"target","viewer") && yyjson_mut_obj_add_uint(d,root,"seq",p->outgoing) &&
        yyjson_mut_obj_add_real(d,root,"ts",cubee_play_time(CLOCK_REALTIME)/1e6);
    // 初始快照和请求回执都带外层代号。
    // 普通变化只需携带完整状态。
    // 原动作的 SUPERSEDED 与客户端当前快照可以属于不同代。
    // 外层关联旧操作，state 始终反映此刻可见的最新一代。
    if (id || caps || strcmp(kind,"playback.state")) {
        uint64_t generation=save && save->generation ? save->generation : p->generation;
        valid=valid && yyjson_mut_obj_add_uint(d,payload,"generation",generation);
    }
    // 已接单和已完成各有独立业务意义。
    // 只有这两种成功结果允许客户端继续本次操作。
    if (id) valid=valid && yyjson_mut_obj_add_str(d,root,"ackOf",id) &&
        yyjson_mut_obj_add_bool(d,payload,"ok",!strcmp(code,"COMPLETED") || !strcmp(code,"ACCEPTED")) &&
        yyjson_mut_obj_add_str(d,payload,"code",code);
    // 进度只携带当前代号和实际送达的录像位置。
    // 间隙通知还要说明跳转起点和目标。
    if (!strcmp(kind,"playback.progress")) valid=valid && cubee_stamp(d,payload,"positionAt",p->position);
    else if (!strcmp(kind,"playback.discontinuity")) valid=valid &&
        cubee_stamp(d,payload,"fromAt",p->previous_end) && cubee_stamp(d,payload,"toAt",p->frame.at_us) &&
        yyjson_mut_obj_add_str(d,payload,"reason","gap");
    else valid=valid && cubee_snapshot(p,d,payload) && (!caps || cubee_capabilities(p,d,payload));
    size_t n=0;
    // 序列化完成后才能释放临时文档。
    // 发送与幂等缓存共享同一份结果，不能再次生成时间字段。
    char *wire=valid ? yyjson_mut_write(d,0,&n) : NULL;
    yyjson_mut_doc_free(d);
    if (!wire) return -ENOMEM;
    int rc=n>4096 ? -EMSGSIZE : cubee_room_data(p->room,p->scope->viewer,CUBEE_PLAY_TOPIC,(uint8_t *)wire,n);
    // 进度每秒更新，避免持续记录；控制阶段只打印本地枚举和返回值。
    if (strcmp(kind,"playback.progress"))
        fprintf(stderr,"playback tx kind=%s phase=%s result=%s size=%zu send=%d\n",kind,p->phase,
                code ? code : (p->error ? p->error : "-"),n,rc);
    // 已完成回复可以按时间淘汰。
    // 仍在准备中的 ACCEPTED 必须保留，直到真实终态覆盖。
    if (!rc && save) {
        free(save->wire);
        save->wire=wire;
        // 缓存淘汰按单调时钟计算。
        // 系统对时不会导致近期回复提前失效。
        if (strcmp(code,"ACCEPTED")) save->completed=cubee_play_time(CLOCK_MONOTONIC);
    } else free(wire);
    return rc;
}
