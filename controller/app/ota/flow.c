// MQTT 会话只处理短消息和状态提交；大文件读写全部交由单个安装线程。
#include "ota.h"
#include "../config_probe.h"
#include <unistd.h>

// 新的观看、导出与维护操作不得在待切换时取得硬件。
bool cubee_ota_busy(const struct cubee_runtime *r)
{
    return r->ota && r->ota->state.stage!=CUBEE_DONE;
}

// 断线只清除发送标记。进程退出才取消后台下载并回收线程。
void cubee_ota_close(struct cubee_runtime *r)
{
    struct cubee_ota *a=r->ota;
    if (!a) return;
    atomic_store(&a->cancel,true);
    if (a->running) pthread_join(a->thread,NULL);
    free(a);
    r->ota=NULL;
}

// 只按已冻结的包和任务身份重放 ACK。临时地址变更不能引起第二次安装。
static bool cubee_same(const struct cubee_ota_record *s, yyjson_val *p)
{
    yyjson_val *list=yyjson_obj_get(p,"modules"), *m=yyjson_arr_get_first(list);
#define MATCH(o,k,v) yyjson_equals_str(yyjson_obj_get(o,k),v)
    return yyjson_arr_size(list)==1 && MATCH(p,"productKey",CUBEE_PRODUCT) &&
        MATCH(p,"taskId",s->task) && MATCH(p,"deviceTaskId",s->device_task) &&
        yyjson_get_uint(yyjson_obj_get(p,"attempt"))==s->attempt &&
        MATCH(m,"packageId",s->package) && MATCH(m,"sha256",s->hash) &&
        MATCH(m,"moduleCode","MAIN") && MATCH(m,"artifactType","FIRMWARE") &&
        MATCH(m,"fromVersion",s->source) && MATCH(m,"targetVersion",s->target) &&
        MATCH(m,"operationType",s->operation);
#undef MATCH
}

// 收件确认晚于执行记录落盘。实际下载还需等待平台收到业务 ACK 的 PUBACK。
int cubee_ota_command(struct cubee_runtime *r, yyjson_val *root,const struct cubee_command *cmd)
{
    struct cubee_ota *a=r->ota;
    if (!a) return -ENOMSG;
    struct cubee_ota_record *s=&a->state;
    yyjson_val *p=yyjson_obj_get(root,"payload");
    bool repeated=s->attempt && (!strcmp(cmd->id,s->req) ||
        (yyjson_equals_str(yyjson_obj_get(p,"deviceTaskId"),s->device_task) &&
         yyjson_get_uint(yyjson_obj_get(p,"attempt"))==s->attempt));
    const char *reason=NULL;
    if (repeated) {
        if (!cubee_same(s,p) || !yyjson_equals_str(yyjson_obj_get(p,"reqId"),cmd->id))
            reason="BAD_PAYLOAD";
        else if (!strcmp(cmd->id,s->req)) {
            // 原确认在途时不重复排队。单独重发的确认不能推进已有阶段。
            if (s->stage!=CUBEE_ACCEPTED) a->replay=true;
            return 0;
        } else if (s->stage!=CUBEE_ACCEPTED || a->sending) reason="BUSY";
    } else if (cubee_ota_busy(r) || r->view || r->transfer || cubee_settings_busy(r->settings) ||
               (r->jobs && cubee_maintenance_formatting(r->jobs))) reason="BUSY";
    else if (cmd->issued>(uint64_t)time(NULL)+300 || cmd->issued+86400<(uint64_t)time(NULL) ||
        (s->attempt && yyjson_equals_str(yyjson_obj_get(p,"deviceTaskId"),s->device_task) &&
         yyjson_get_uint(yyjson_obj_get(p,"attempt"))<s->attempt)) reason="SAFETY_LIMIT";
    struct cubee_ota_record next={0};
    if (!reason) reason=cubee_ota_validate(a,root,&next);
    if (reason) {
        fprintf(stderr,"OTA rejected %s\n",reason);
        return cubee_reject(r->client,&r->query,root,cmd->id,reason);
    }
    // 不记录临时地址或完整下行。此后所有重发沿用同一接单时间。
    *s=next;
    a->replay=false;
    return cubee_ota_save(a,CUBEE_ACCEPTED);
}

// 业务失败只能发 FAILED，已经接单后不追加拒绝 ACK。
static int cubee_failed(struct cubee_ota *a,const char *reason)
{
    strcpy(a->state.error,reason);
    return cubee_ota_save(a,CUBEE_FAILED);
}

// 单一在途标志意味着每个阶段至多有一个匹配的 PUBACK。
// 重发 ACK 单独使用发送标记，不参与这个状态机。
int cubee_ota_confirm(struct cubee_runtime *r)
{
    struct cubee_ota *a=r->ota;
    if (!a || !a->sending) return -EPROTO;
    a->sending=false;
    unsigned stage=a->state.stage;
    if (stage==CUBEE_SUCCESS || stage==CUBEE_RESTORED || stage==CUBEE_FAILED) {
        // 终态已交付后再生成本次启动的完整版本快照。
        // 同进程下载失败时，前一个启动批次也可能已经确认。
        // 仅在对应缓存已释放时开放新的发送位置，不能重复占用在途窗口。
        if (!r->version) r->sent_version=false;
        if (!r->capability) r->sent_capability=false;
        r->first=true;
        r->full=0;
        return cubee_ota_save(a,CUBEE_DONE);
    }
    if (stage==CUBEE_REVERT) return cubee_ota_save(a,CUBEE_RESTORED);
    if (stage==CUBEE_ACCEPTED) return cubee_ota_save(a,CUBEE_DOWNLOAD);
    if (time(NULL)>=a->state.expires) return cubee_failed(a,"TIMEOUT");
    if (stage==CUBEE_REBOOT) {
        // 监督器等当前主控完整退出以后再启动候选程序。
        int rc=cubee_ota_save(a,CUBEE_ARMED);
        if (!rc) cubee_stop=1;
        return rc;
    }
    // 重启中断下载后没有原临时凭证，不向磁盘保存 URL 或猜测续传地址。
    if (!*a->url) return cubee_failed(a,"INTERRUPTED");
    atomic_store(&a->result,0);
    if (pthread_create(&a->thread,NULL,cubee_ota_worker,a)) return cubee_failed(a,"WORKER_FAILED");
    a->running=true;
    return 0;
}

// 所有外部标识已限定长度及字符集，设备号由配置加载器校验。
// 严格区分执行中的阶段和本地看护状态，后者不进入协议。
static int cubee_progress(struct cubee_ota *a,char *buf,size_t size)
{
    static const char *const names[]={"","DOWNLOADING","VERIFYING","INSTALLING","REBOOTING",
        "SUCCESS","FAILED","ROLLBACKING","ROLLED_BACK"};
    static const unsigned progress[]={0,5,55,75,90,100,100,95,100};
    struct cubee_ota_record *s=&a->state;
    char date[32],id[100],error[48]="null";
    time_t t=(time_t)s->reported;
    struct tm utc;
    if (!gmtime_r(&t,&utc) || !strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%SZ",&utc)) return -EIO;
    snprintf(id,sizeof(id),"ota-report-%s-%u-%u",s->device_task,s->attempt,s->seq);
    if (*s->error) snprintf(error,sizeof(error),"\"%s\"",s->error);
    // 报告时间和 ID 使用记录值，刷新连接不增加序号。
    return snprintf(buf,size,
        "{\"eventId\":\"otaProgress\",\"messageId\":\"%s\",\"eventType\":\"info\","
        "\"timestamp\":%lld000,\"params\":{\"schemaVersion\":1,\"reportId\":\"%s\","
        "\"eventSeq\":%u,\"reqId\":\"%s\",\"productKey\":\"" CUBEE_PRODUCT "\","
        "\"taskId\":\"%s\",\"deviceTaskId\":\"%s\",\"deviceId\":\"%s\","
        "\"attempt\":%u,\"reportedAt\":\"%s\",\"modules\":[{\"moduleCode\":\"MAIN\","
        "\"packageId\":\"%s\",\"artifactType\":\"FIRMWARE\",\"status\":\"%s\","
        "\"progress\":%u,\"installedVersion\":\"%s\",\"errorCode\":%s,\"errorMessage\":%s}]}}",
        id,(long long)t,id,s->seq,s->req,s->task,s->device_task,a->cfg->device_id,s->attempt,
        date,s->package,names[s->stage],progress[s->stage],a->version,error,error);
}

// 只有主线程写状态；工作线程发布结果之后由本函数回收。
int cubee_ota_poll(struct cubee_runtime *r)
{
    struct cubee_ota *a=r->ota;
    if (!a) return 0;
    struct cubee_ota_record *s=&a->state;
    if (a->running && atomic_load(&a->result)) {
        if (pthread_join(a->thread,NULL)) return -EIO;
        a->running=false;
        if (atomic_load(&a->result)<0)
            return cubee_failed(a,s->stage==CUBEE_DOWNLOAD?"DOWNLOAD_FAILED":
                s->stage==CUBEE_OTA_VERIFY?"VERIFY_FAILED":"INSTALL_FAILED");
        return cubee_ota_save(a,s->stage+1);
    }
    if (s->stage==CUBEE_TRIAL || s->stage==CUBEE_REVERT) {
        // 设置和录像已成功初始化，且必须收到本次连接的有效 getConfig 响应。
        if (!r->query.interval) return 0;
        if (s->stage==CUBEE_TRIAL) {
            if (time(NULL)>=s->expires) return -ETIMEDOUT;
            s->active=cubee_candidate(s->active);
            return cubee_ota_save(a,CUBEE_SUCCESS);
        }
    }
    if (a->sending || !cubee_mqtt_room(r->client)) return 0;
    if (!a->replay && (a->running || s->stage>=CUBEE_ARMED)) return 0;
    char wire[1536];
    bool ack=a->replay || s->stage==CUBEE_ACCEPTED;
    int n=ack ? snprintf(wire,sizeof(wire),
        "{\"schemaVersion\":1,\"reqId\":\"%s\",\"ok\":true,\"code\":\"ACCEPTED\","
        "\"message\":\"accepted\",\"ts\":%lld}",s->req,(long long)s->accepted)
        : cubee_progress(a,wire,sizeof(wire));
    if (n<=0 || (size_t)n>=sizeof(wire)) return -EMSGSIZE;
    int rc=cubee_mqtt_send(r->client,ack?CUBEE_ACK:CUBEE_EVENT,wire,(size_t)n,
        a->replay?CUBEE_OTA_REPLAY:CUBEE_OTA);
    if (!rc) {
        a->sending=!a->replay;
        a->replay=false;
    }
    return rc;
}
