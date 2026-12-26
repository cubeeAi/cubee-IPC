// 下行消息只在控制线程解码、接单和确认。
// 每个业务执行器都有独立的所有权，拒绝命令时不能改变硬件状态。
#include "session.h"
#include "ota/ota.h"
#include "cubee_export.h"
#include <unistd.h>

// 存储维护、观看、导出和可变属性各自负责重放及接单。
// 未获授权的 mediaConnection 不可用于普通属性或停止命令。
static int cubee_route(struct cubee_runtime *r, const struct cubee_message *m,
                       const struct cubee_command *cmd, yyjson_val *root)
{
    const char *t = cmd->kind;
    // 仅 MQTT 的部署没有媒体协调器。
    // 此时平台仍应收到可关联的拒绝回执。
    if (!r->settings) return -ENOMSG;
    // OTA 接单与观看互斥。已接单时仍需处理同任务重投。
    if (!strcmp(t,"ota.switch")) return cubee_ota_command(r,root,cmd);
    if (cubee_ota_busy(r)) return -EBUSY;
    // 格式化会独占介质，回放和导出不得继续打开片段。
    bool format = r->jobs && cubee_maintenance_formatting(r->jobs);
    // 属性工作线程可能正在更新摄像头或录像开关。
    bool changing = cubee_settings_busy(r->settings);
    // 直播只借用采集器，不与回放一样持有历史文件。
    bool playback = cubee_view_playback(r->view);
    // 目录配置由设置模块持有，生命周期覆盖整个观看任务。
    const struct cubee_storage_options *storage = cubee_settings_storage(r->settings);
    // 维护命令先经持久化队列判断是否已执行。
    // 进行中的文件访问作为忙状态传入，不影响旧结果重放。
    if (!strcmp(t,"formatStorage") || !strcmp(t,"deleteRecording")) {
        if (!r->jobs) return -ENOMSG;
        return cubee_maintenance_command(r->jobs,cmd,m,changing || r->transfer || playback);
    }
    // 导出使用平台给定的临时连接。
    // 传输完成或取消后由轮询入口收回工作线程。
    if (!strcmp(t,"startRecordingExport"))
        return cubee_export_command(&r->transfer,r->journal,m,r->cfg->device_id,
            r->cfg->livekit.ca_cert_file,storage,format);
    // 授权字段只对需要新建房间的消息有效。
    // 禁止停止命令用附带的连接替换既有授权。
    if (strcmp(t,"startLive") && strcmp(t,"startPlayback") && yyjson_obj_get(root,"mediaConnection"))
        return -EBADMSG;
    // 属性控制会自行保存命令及接单状态。
    if (!strcmp(t,"writeProperty")) return cubee_settings_command(r->settings,m);
    // 工作线程会复制选项，底层采集仍由协调器统一管理。
    struct cubee_view_options options = {
        .device=r->cfg->device_id, .ca=r->cfg->livekit.ca_cert_file,
        .socket_path=r->cfg->media.socket_path, .executable=r->cfg->media.executable,
        // 开启检测时优先复用录像主码流，避免另外分配缩放和编码缓冲。
        // 是否支持 H.265 与主码流的实际格式仍由直播线程核对。
        .quality=cubee_settings_prefer_primary(r->settings) ? CUBEE_LIVE_UHD : CUBEE_LIVE_STANDARD,
        // 回放的音轨还需受本次授权和历史片段实际轨道约束。
        .duration_us=33333, .audio=true,
        .capture=cubee_settings_capture(r->settings), .storage=storage,
        // 保存的许可与本次媒体自检必须同时满足，回放不占用相机。
        .camera_unavailable=!cubee_settings_enabled(r->settings),
        .busy=changing || (format && !strcmp(t,"startPlayback"))
    };
    return cubee_view_command(&r->view,r->journal,&options,m);
}

// 输入不符合信封约束时只确认丢弃。业务拒绝带原始 reqId 并使用 QoS1。
// 磁盘无法提交时不确认下行，防止应用把一次未执行的动作永久丢失。
int cubee_dispatch_command(struct cubee_runtime *r, const struct cubee_message *m)
{
    // 先校验消息类型、请求身份及外层协议版本。
    struct cubee_command cmd;
    int rc = cubee_command_read(&cmd,m);
    // 无法取得可信身份时不构造业务回应。
    // 传输确认用于避免反复接收同一条坏消息。
    if (rc == -EPROTO || rc == -EINVAL) return cubee_mqtt_accept(r->client,m->packet);
    if (rc) return rc;
    // 按 MQTT 原始长度解析，不能依赖载荷存在终止符。
    yyjson_doc *doc = yyjson_read((const char *)m->payload,m->size,0);
    if (!doc) return -ENOMEM;
    yyjson_val *root = yyjson_doc_get_root(doc);
    // 路由调用结束前所有命令字段仍指向当前报文。
    rc = cubee_route(r,m,&cmd,root);
    // 将不支持、身份冲突和资源占用区分处理。
    // 协议错误不会导致设备掉线或重复申请媒体。
    if (rc == -ENOMSG || rc == -EBUSY || rc == -ENOSPC || rc == -EEXIST || rc == -EBADMSG) {
        const char *code = rc == -ENOMSG ? NULL :
                           rc == -EEXIST || rc == -EBADMSG ? "BAD_PAYLOAD" : "BUSY";
        // 复用同一请求的拒绝结果，避免重试生成新的业务时间。
        rc = cubee_reject(r->client,&r->query,root,cmd.id,code);
    } else if (rc) r->fatal = true;
    // 释放解析树后只能使用已复制的任务参数。
    yyjson_doc_free(doc);
    // 可靠下行的传输确认晚于本地接单或明确拒绝。
    return rc ? rc : cubee_mqtt_accept(r->client,m->packet);
}

// 出站队列保留一条在途消息，磁盘进度只在匹配的 PUBACK 到达后提交。
// 独立的标记可以区分同一 ACK 主题上的维护、观看及即时拒绝。
static int cubee_flush(struct cubee_runtime *r, bool maintenance)
{
    // 发送窗口满时保留队头，等下一轮处理。
    if (!cubee_mqtt_room(r->client) || (maintenance && !r->jobs)) return 0;
    char *wire = NULL;
    size_t n = 0;
    bool event = false;
    // 维护队列可返回进度事件，普通动作只产生业务回执。
    int rc = maintenance ? cubee_maintenance_next(r->jobs,&wire,&n,&event) :
                           cubee_journal_next(r->journal,&wire,&n);
    // 空队列和队头已在途都不应重发。
    if (!rc || rc == -EALREADY) return 0;
    if (rc != 1) {
        // 读取持久记录失败时先退出，由下一次启动恢复。
        r->fatal = true;
        return rc;
    }
    // MQTT 发送函数同步消费正文。
    // 只有对应业务的发布确认可以推进队头。
    rc = cubee_mqtt_send(r->client,event ? CUBEE_EVENT : CUBEE_ACK,wire,n,
                         maintenance ? CUBEE_MAINTENANCE : CUBEE_REPLY);
    free(wire);
    return rc;
}

// 关闭相机不打断历史录像播放。主线程等观看归还采集租约后再回收录像器。
int cubee_dispatch_poll(struct cubee_runtime *r)
{
    // 属性关闭与观看回收共用轮询节奏，不在 MQTT 回调中阻塞。
    if (!r->settings) return 0;
    if (cubee_settings_stopping(r->settings) && !cubee_view_playback(r->view))
        cubee_view_cancel(r->view);
    bool busy = cubee_settings_busy(r->settings);
    int rc = cubee_view_poll(&r->view,r->journal);
    if (!rc) rc = cubee_export_poll(&r->transfer,r->journal);
    // 设置完成后让下轮遥测立即比较新状态。
    // 只在观看工作者确认已撤下旧轨道并交还相机后推进隐私事务。
    // 即使写入失败也等待控制线程完成回滚，致命错误直接收回会话。
    if (!rc) {
        bool hold = cubee_settings_privacy_changing(r->settings);
        bool active = cubee_view_hold(r->view,hold);
        rc = cubee_settings_poll(r->settings,active);
    }
    if (busy && !cubee_settings_busy(r->settings)) r->sample = 0;
    if (rc) {
        r->fatal = true;
        return rc;
    }
    // 先提交控制结果，再尝试发布维护进度。
    rc = cubee_flush(r,false);
    if (!rc) rc = cubee_flush(r,true);
    return rc;
}

// 断线后严格收回房间和文件访问权。等待期间仍处理已投递的异步完成。
// 本地录像与控制连接解耦，重新建立 MQTT 连接时不能重新开一份录制。
// 取消操作可重复调用，允许连接建立失败时共用清理路径。
int cubee_dispatch_stop(struct cubee_runtime *r)
{
    cubee_view_cancel(r->view);
    cubee_export_cancel(r->transfer);
    int rc = 0;
    // 两个线程需分别回收，任意一方失败不能遗漏另一方。
    while (r->view || r->transfer) {
        int a = cubee_view_poll(&r->view,r->journal);
        int b = cubee_export_poll(&r->transfer,r->journal);
        if (a || b) {
            rc = a ? a : b;
            if (a && r->view) cubee_view_discard(&r->view);
        }
        // 只在仍有任务时让出执行时间，不再分配新任务。
        if (r->view || r->transfer) usleep(10000);
    }
    // 连接销毁时重置在途标记，保留未确认的磁盘记录。
    cubee_journal_disconnect(r->journal);
    if (r->jobs) cubee_maintenance_disconnect(r->jobs);
    return rc;
}
