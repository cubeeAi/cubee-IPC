// 普通属性使用增量 QoS0，安装信息和导出能力独立等待 QoS1 回执。
#include "session.h"
#include "ota/ota.h"

// 把已编码的单个子对象加入快照，复制之后即释放来源。
// 属性对象不跨越下一次采样，不能借用设备线程正在更新的内存。
static bool cubee_field_json(yyjson_mut_doc *d, const char *key, char *data)
{
    // 可选信息暂时无法采集时不发布占位对象。
    if (!data) return true;
    // 输入是内部生成的完整 JSON，解析后副本不依赖原字符串。
    yyjson_doc *doc = yyjson_read(data,strlen(data),0);
    free(data);
    // 深拷贝到本轮可变文档。
    // 失败时调用者整体放弃本次快照。
    bool ok = doc && yyjson_mut_obj_add_val(d,yyjson_mut_doc_get_root(d),key,
        yyjson_val_mut_copy(d,yyjson_doc_get_root(doc)));
    // 子对象不能延长临时解析树的生存期。
    yyjson_doc_free(doc);
    return ok;
}

// 最多保留一份完整快照用于比较。缺失的网卡或容量不会被补成零。
static yyjson_doc *cubee_snapshot(struct cubee_runtime *r)
{
    // 设备设置是快照的基础，网络和存储另行拼接。
    char *s = cubee_settings_json(r->settings);
    if (!s) return NULL;
    // 生成字符串的所有权转到本函数，解析失败同样释放。
    yyjson_doc *base = yyjson_read(s,strlen(s),0);
    free(s);
    if (!base) return NULL;
    // 修改可变副本即可，基础设置无需保留第二份缓存。
    yyjson_mut_doc *d = yyjson_doc_mut_copy(base,NULL);
    yyjson_doc_free(base);
    if (!d) return NULL;
    // 网络观察器按当前路由选取接口。
    // 容量取自后台结果，主循环不会在此扫描录像目录。
    bool ok = cubee_field_json(d,"networkInfo",cubee_network_snapshot(r->network)) &&
              cubee_field_json(d,"storageInfo",cubee_settings_storage_json(r->settings));
    // 比较阶段只读快照，统一转为不可变文档。
    yyjson_doc *doc = ok ? yyjson_mut_doc_imut_copy(d,NULL) : NULL;
    yyjson_mut_doc_free(d);
    return doc;
}

// 全量定时器与即时网络通知共享上一次成功发布的快照。
// 有变化时只发送差异字段，初始快照不触发额外的启动流量。
static int cubee_ordinary(struct cubee_runtime *r, bool full)
{
    // 构造失败不能覆盖上次已经发布的基准。
    yyjson_doc *next = cubee_snapshot(r);
    if (!next) return -ENOMEM;
    // 输出文档只包含本轮需要发送的顶层字段。
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    if (!d) { yyjson_doc_free(next); return -ENOMEM; }
    yyjson_mut_val *out = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,out);
    size_t i,n;
    // 首次采样没有历史数据时仅建立基准，等待全量定时器。
    yyjson_val *key,*value,*prior = yyjson_doc_get_root(r->previous);
    bool ok = out != NULL;
    // 按属性名比较值，避免因 JSON 序列化顺序变化重复上报。
    yyjson_obj_foreach(yyjson_doc_get_root(next),i,n,key,value) {
        const char *name = yyjson_get_str(key);
        // 复合属性以整个子对象作为更新单元。
        if (!full && (!prior || yyjson_equals(value,yyjson_obj_get(prior,name)))) continue;
        // 名称借用自当前快照，必须在释放快照之前完成编码。
        ok = ok && yyjson_mut_obj_add_val(d,out,name,yyjson_val_mut_copy(d,value));
    }
    // 静态能力只随全量消息出现，不能制造无效差异。
    if (full) {
        // 纯 MQTT 设备没有属性协调器，仍沿用原有关闭值。相机由快照提供真实模式。
        if (!r->settings) ok = ok && yyjson_mut_obj_add_str(d,out,"notificationMode","off");
        // 只有实际配置了存储的设备才宣告导出协议版本。
        if (cubee_settings_storage(r->settings))
            ok = ok && yyjson_mut_obj_add_uint(d,out,"recordingExportVersion",1);
    }
    int rc = ok ? 0 : -ENOMEM;
    // 先判空再加入时间戳，否则每次采样都会产生新流量。
    if (!rc && yyjson_mut_obj_size(out)) {
        // 设备协议使用秒级实时时钟，调度使用独立的单调时间。
        ok = yyjson_mut_obj_add_uint(d,out,"schemaVersion",1) &&
             yyjson_mut_obj_add_int(d,out,"ts",time(NULL));
        size_t len = 0;
        // 序列化长度由写入器返回，不带结尾空字符。
        char *data = ok ? yyjson_mut_write(d,0,&len) : NULL;
        // 普通遥测无需在持久日志中占据可靠发布位置。
        rc = data ? cubee_mqtt_publish(r->client,CUBEE_TELEMETRY,data,len,0) : -ENOMEM;
        free(data);
    }
    yyjson_mut_doc_free(d);
    // 失败保留旧基准，下次采样可继续比较。
    if (rc) yyjson_doc_free(next);
    else {
        // 同值时也只保留当前完整快照，内存不会随采样次数累加。
        yyjson_doc_free(r->previous);
        r->previous = next;
    }
    return rc;
}

// 两条可靠上报构成有界的启动批次。未确认的原包跨连接保存，不能无限重排。
static int cubee_version(struct cubee_runtime *r)
{
    int rc = 0;
    // 同批任一可靠包仍在等待确认时不能抢先生成第二批。
    if (!r->version && !r->capability) {
        // 同批次的版本与能力上报共用生成时间。
        r->queued = time(NULL);
        // 安装清单中的组件版本和启动证据由专用模块校验。
        rc = cubee_inventory_report(r->inventory,&r->boot,r->queued,&r->version);
        // 可靠能力报文独立于全量属性，供平台发现文件传输协议。
        if (!rc && cubee_settings_storage(r->settings) &&
            asprintf(&r->capability,"{\"schemaVersion\":1,\"ts\":%lld,\"recordingExportVersion\":1}",
                     (long long)r->queued)<0) rc = -ENOMEM;
    }
    return rc;
}

// 首次全量上报后，按平台周期的 80% 至 120% 随机分散设备流量。
// 以单调时钟调度，校时不会导致短时间内重复发送全量属性。
int cubee_telemetry(struct cubee_runtime *r,int64_t now,bool changed)
{
    int rc = 0;
    // 全量发布优先于同一时刻的网卡变化事件。
    bool full = now >= r->full;
    // 每次连接最多触发一次批次准备。
    // 未确认的原包保留在进程上下文中。
    if (full && r->first && !cubee_ota_busy(r)) {
        rc = cubee_version(r);
        if (rc) return rc;
        r->first = false;
    }
    // 在途标志只用于本次连接，确认前不可释放序列化数据。
    if (r->version && !r->sent_version && cubee_mqtt_room(r->client)) {
        rc = cubee_mqtt_send(r->client,CUBEE_TELEMETRY,r->version,strlen(r->version),CUBEE_VERSION);
        if (rc) return rc;
        // 发送失败不会记为已发，下一次连接可以补送。
        r->sent_version = true;
    }
    // 两种消息共享发送窗口，但使用不同的确认标记。
    if (r->capability && !r->sent_capability && cubee_mqtt_room(r->client)) {
        rc = cubee_mqtt_send(r->client,CUBEE_TELEMETRY,r->capability,strlen(r->capability),CUBEE_CAPABILITY);
        if (rc) return rc;
        r->sent_capability = true;
    }
    // 网络事件主动打破采样间隔，正常轮询只需比较截止时间。
    if (!full && !changed && now < r->sample) return 0;
    // 普通上报和可靠批次相互独立。
    rc = cubee_ordinary(r,full);
    if (rc) return rc;
    // 属性改变立即触发采样，存储后台快照每十五秒刷新一次。
    r->sample = now+15000;
    // 变化上报不改变全量周期，避免频繁状态变化推迟心跳。
    if (full) {
        unsigned delay;
        // 把平台秒数换成毫秒上下界，随机一次即可决定下一轮。
        rc = cubee_jitter(r->interval*800,r->interval*1200,&delay);
        // 生成截止时间失败需返回上层，不使用未初始化的延迟。
        if (!rc) r->full = now+delay;
    }
    return rc;
}
