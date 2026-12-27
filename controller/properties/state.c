// .properties 使用原设备的字段，平台下发和断电恢复共用录像设置校验。
#include "state.h"
#include "cubee_zone.h"

// 写属性和重启加载使用同一枚举，显式空值或非字符串不能当成关闭。
static bool cubee_notification_valid(const char *s)
{
    // 平台枚举区分大小写，最长的 textOnly 占八个字节，目标数组另留终止符。
    return s && (!strcmp(s,"off") || !strcmp(s,"textOnly") || !strcmp(s,"rich"));
}

// JSON 子树仅借用到本次调用结束，录像设置只保留值和稳定的模式常量。
static int cubee_settings(yyjson_val *v, struct cubee_properties *p, bool detection)
{
    size_t size;
    // 录像模块入口接收独立的有界 JSON 字节串。
    // 把对应子树交给统一入口，使启动恢复和在线设置遵循相同规则。
    char *s = yyjson_val_write(v,0,&size);
    if (!s) return -EINVAL;
    // 更新检测策略不应改写录像时长或音频开关。
    // 校验结果直接返回给接单者，解析中的中间副本随后释放。
    int rc = detection ? cubee_detection_settings_read(s,size,&p->options.policy) :
                         cubee_recording_settings(s,size,&p->options);
    free(s);
    return rc;
}

// 时间格式与是否叠加时间彼此独立。
// 暂无真实夜视控制，合法取值也不能写入状态冒充生效。
int cubee_properties_patch(struct cubee_properties *p, yyjson_val *payload, enum cubee_change *kind)
{
    // 一条命令只允许一个属性名及对应值，不接受批量修改。
    // 缺少值与显式给出的空值由各属性按自己的类型约束处理。
    if (!CUBEE_KEYS(payload,"identifier","value")) return -EINVAL;
    const char *key = cubee_text(payload,"identifier",128);
    yyjson_val *v = yyjson_obj_get(payload,"value");
    if (!key || !*key || !v) return -EINVAL;
    if (!strcmp(key,"privacyZones") || !strcmp(key,"detectionZones")) {
        // 隐私更新必须隔离旧画面，仅改变检测选区时仍可维持观看。
        bool privacy = key[0]=='p';
        struct cubee_zones next = p->options.zones; // 新属性不可覆盖另一组原有区域。
        int rc = cubee_regions_read(v,&next,privacy);
        if (rc) return rc;
        *kind = cubee_privacy_equal(&p->options.zones,&next) ? CUBEE_REGIONS : CUBEE_PRIVACY;
        // 只有实际遮挡发生变化才需要中断直播并使旧封面过期。
        if (*kind==CUBEE_PRIVACY) {
            // 仅本地使用的封面代际，与同一份策略文件原子落盘。
            if (p->options.privacy_epoch==UINT64_MAX) return -EOVERFLOW;
            ++p->options.privacy_epoch;
        }
        p->options.zones = next;
        return 0;
    }
    if (!strcmp(key,"recordingSettings") || !strcmp(key,"detectionSettings")) {
        // 完整键名确认后才用首字符区分处理线程中的两类操作。
        // 录像设置可能需要重启录制，检测设置优先在线替换。
        *kind = key[0]=='r' ? CUBEE_RECORD : CUBEE_DETECT;
        return cubee_settings(v,p,*kind==CUBEE_DETECT);
    }
    // 隐私许可不做数字到布尔的隐式转换。
    if (!strcmp(key,"cameraEnabled") || !strcmp(key,"microphoneEnabled")) {
        if (!yyjson_is_bool(v)) return -EINVAL;
        *kind = key[0]=='c' ? CUBEE_CAMERA : CUBEE_MIC;
        // 此处只修改候选副本，权限日志由主控按启用或撤销的顺序另行提交。
        if (*kind==CUBEE_CAMERA) p->camera = yyjson_get_bool(v);
        else p->microphone = yyjson_get_bool(v);
        return 0;
    }
    // 时区名称最长为 64 字节，其余短字段先限制在允许的枚举值中。
    // 完成文本验证后才复制到对应固定数组。
    const char *s = cubee_text(payload,"value",64);
    *kind = CUBEE_DISPLAY;
    if (!strcmp(key,"timeZone")) {
        // 设备只认识固件内置的时区标识。
        // 不能将平台输入当作本地文件路径使用。
        if (!cubee_zone_data(s,NULL)) return -EINVAL;
        strcpy(p->zone,s);
        *kind = CUBEE_ZONE;
    } else if (!strcmp(key,"timeFormat")) {
        if (!s || (strcmp(s,"12h") && strcmp(s,"24h"))) return -EINVAL;
        strcpy(p->format,s);
    } else if (!strcmp(key,"osdMode")) {
        if (!s || (strcmp(s,"off") && strcmp(s,"time") && strcmp(s,"timeLogo"))) return -EINVAL;
        strcpy(p->osd,s);
        // 旧文件可能尚无时间格式，首次设置叠加方式时补齐。
        // 已经明确选择的小时制不得被覆盖。
        if (!*p->format) strcpy(p->format,"24h");
    } else if (!strcmp(key,"notificationMode")) {
        if (!cubee_notification_valid(s)) return -EINVAL;
        // 独立提交，不借用显示或录像设置的重启流程。
        *kind = CUBEE_NOTIFICATION;
        strcpy(p->notification,s);
    } else if (!strcmp(key,"nightVisionMode")) {
        if (!s || (strcmp(s,"infrared") && strcmp(s,"off") && strcmp(s,"color"))) return -EINVAL;
        // 识别已知模式后返回能力不足，让平台和错误枚举值区分。
        return -ENOTSUP;
    } else return -ENOTSUP;
    return 0;
}

// 首次装机沿用设备默认策略。有旧文件时必须完整校验，损坏文件不能被覆盖。
// 录制未启用时继续允许单独配置检测策略。
int cubee_properties_load(const char *path, const struct cubee_config *cfg, struct cubee_properties *p)
{
    // 本地录像选项仍提供固定路径、卷身份和资源预算。
    // 用户属性只覆盖可远程修改的字段。
    *p = (struct cubee_properties){.options=cfg->recording,.zone="Asia/Shanghai",
                                  .format="24h",.osd="timeLogo",.notification="off"};
    // 只有具备目标主机白名单才为缩略图上传打开相关选项。
    // 不会从恢复文件里扩大上传范围。
    p->options.cover = cfg->host_count > 0;
    // 旧设备未持久化单独的检测策略时，沿用本地开关和标准目标类型。
    // 读取明确的空数组后不再保留这些默认类型。
    p->options.policy = (struct cubee_detection_settings){.present=true,
        .enabled=p->options.detection.enabled,.sensitivity=50,.types={"person","vehicle","pet"}};
    // 未启用的录像以事件模式和默认片长作为后续设置起点。
    // 保留关闭状态，不能仅凭存在默认参数就启动录像。
    if (!p->options.enabled) {
        p->options.mode = "events";
        p->options.segment_seconds = 600;
    }
    yyjson_doc *doc = NULL;
    // 持久快照上限独立于主配置，避免损坏的文件驱动无界分配。
    // 只有文件不存在表示首次装机，权限及读取错误都向上传递。
    int rc = cubee_json_load(path,16384,&doc);
    if (rc) return rc == -ENOENT ? 0 : rc;
    yyjson_val *obj = yyjson_doc_get_root(doc);
    // 字符串长度分别对应目标固定数组的可用字节。
    // 尚未确认完整内容前只借用原文，不更新已选时区。
    const char *format = cubee_optional(obj,"timeFormat",3);
    const char *zone = cubee_optional(obj,"timeZone",64);
    const char *osd = cubee_optional(obj,"osdMode",8);
    // 只有旧快照缺少字段时才继承关闭默认值。
    const char *mode = yyjson_obj_get(obj,"notificationMode") ? cubee_text(obj,"notificationMode",8) : "off";
    const char *night = cubee_optional(obj,"nightVisionMode",8);
    uint64_t schema = yyjson_get_uint(yyjson_obj_get(obj,"schemaVersion"));
    // 旧版无 osdMode 时按小时制存在与否恢复。
    // 明确的 null 或空字符串不等同于省略。
    if (!CUBEE_KEYS(obj,"schemaVersion","recordingSettings","detectionSettings","timeZone",
                    "timeFormat","osdMode","nightVisionMode","privacyZones","detectionZones","privacyEpoch","notificationMode") ||
        !cubee_notification_valid(mode) ||
        (schema != 1 && schema != 2) ||
        !zone || (*zone && !cubee_zone_data(zone,NULL)) || !format ||
        (*format && strcmp(format,"12h") && strcmp(format,"24h")) || !osd ||
        (yyjson_obj_get(obj,"osdMode") && strcmp(osd,"off") && strcmp(osd,"time") && strcmp(osd,"timeLogo")) ||
        !night || (*night && strcmp(night,"infrared") && strcmp(night,"off"))) rc = -EINVAL;
    // 录像设置在已有文件中必须能够完整解析。
    // 检测设置兼容没有独立字段的旧文件。
    if (!rc) rc = cubee_settings(yyjson_obj_get(obj,"recordingSettings"),p,false);
    yyjson_val *detect = yyjson_obj_get(obj,"detectionSettings");
    if (!rc && detect) rc = cubee_settings(detect,p,true);
    // 旧固件没有区域字段，允许整组缺省。新快照缺任一字段都不能安全放行。
    yyjson_val *privacy = yyjson_obj_get(obj,"privacyZones"), *areas = yyjson_obj_get(obj,"detectionZones");
    yyjson_val *epoch = yyjson_obj_get(obj,"privacyEpoch");
    // 只接受完全不含新字段的旧版文件。即使三个新字段都丢失，
    // 版本二也不能按首次启动处理，否则相机可能从损坏文件恢复成无遮挡状态。
    if (!rc && schema==1 && (privacy || areas || epoch)) rc = -EINVAL;
    if (!rc && schema==2) {
        if (!yyjson_is_uint(epoch)) rc = -EINVAL;
        if (!rc) rc = cubee_regions_read(privacy,&p->options.zones,true);
        if (!rc) rc = cubee_regions_read(areas,&p->options.zones,false);
        if (!rc) p->options.privacy_epoch = yyjson_get_uint(epoch);
        // 零代际只属于从未应用遮挡的旧图片，关闭遮挡也不能回退到零。
        if (!rc && p->options.zones.privacy.enabled && !p->options.privacy_epoch) rc = -EINVAL;
    }
    if (!rc) {
        // 空时区保留启动默认值。
        // 其余值均在释放文档前复制，不能让持久属性指向解析器内部。
        if (*zone) strcpy(p->zone,zone);
        strcpy(p->format,format);
        strcpy(p->osd,*osd ? osd : *format ? "time" : "off");
        strcpy(p->night,night);
        // 加载和写入复用同一字段，后续修改其他属性时须原样带回。
        strcpy(p->notification,mode);
    }
    yyjson_doc_free(doc);
    return rc;
}

// 布尔值为 false 和时间为零时仍需包含相应字段，保证整组替换可逆。
// 本地存储目录、自动挂载身份、模型路径都不属于平台属性。
static bool cubee_write_options(yyjson_mut_doc *d, yyjson_mut_val *obj, const struct cubee_recording_options *o)
{
    // 录像以单对象编码，检测始终编码成数组。
    // 两个字段必须同时存在才能被后续恢复完整识别。
    yyjson_mut_val *r = yyjson_mut_obj_add_obj(d,obj,"recordingSettings");
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(d,obj,"detectionSettings");
    // 可见的录音开关表示用户设置，实际音轨还受麦克风许可约束。
    // 事件前后窗口及再次触发间隔都以秒为单位。
    if (!list || !r || !yyjson_mut_obj_add_str(d,r,"mode",o->mode) ||
        !yyjson_mut_obj_add_bool(d,r,"enabled",o->enabled) ||
        !yyjson_mut_obj_add_bool(d,r,"audioEnabled",o->audio) ||
        !yyjson_mut_obj_add_uint(d,r,"clipDurationSec",o->segment_seconds) ||
        !yyjson_mut_obj_add_uint(d,r,"preRecordSec",o->pre_record_sec) ||
        !yyjson_mut_obj_add_uint(d,r,"postRecordSec",o->post_record_sec) ||
        !yyjson_mut_obj_add_uint(d,r,"retriggerSec",o->retrigger_sec) ||
        !yyjson_mut_obj_add_bool(d,r,"stopWhenInactive",o->stop_when_inactive)) return false;
    // 空数组表示清除全部检测设置，应与通道 0 的关闭状态区分。
    const struct cubee_detection_settings *s = &o->policy;
    if (!s->present) return true;
    // 当前设备只有检测通道 0。
    // 存在策略但 enabled 为假时仍要携带灵敏度及检测类型，以便再次启用。
    yyjson_mut_val *row = yyjson_mut_arr_add_obj(d,list);
    yyjson_mut_val *types = yyjson_mut_obj_add_arr(d,row,"types");
    if (!types || !yyjson_mut_obj_add_uint(d,row,"channel",0) ||
        !yyjson_mut_obj_add_bool(d,row,"enabled",s->enabled) ||
        !yyjson_mut_obj_add_uint(d,row,"sensitivity",s->sensitivity) ||
        !yyjson_mut_obj_add_bool(d,row,"autoSensitivity",s->automatic)) return false;
    // 按原顺序输出已选目标类型，首个空槽就是列表末尾。
    // 不能把固定数组的空余位置作为空类别发送。
    for (int i = 0; i < 4 && *s->types[i]; ++i)
        if (!yyjson_mut_arr_add_str(d,types,s->types[i])) return false;
    return true;
}

// 权限由控制日志持有，遥测可以反映当前设备实际运行状态。
// 编码后不保留对属性对象的引用，可交给上报线程。
char *cubee_properties_json(const struct cubee_properties *p, bool telemetry)
{
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    if (!d) return NULL;
    yyjson_mut_val *obj = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,obj);
    // 兼容旧设备尚未设置时间格式或夜视模式的状态。
    // 对未提供的可选字符串省略字段，避免凭空产生一个枚举值。
    bool ok = cubee_write_options(d,obj,&p->options) &&
        cubee_regions_write(d,obj,&p->options.zones,true) &&
        cubee_regions_write(d,obj,&p->options.zones,false) &&
        yyjson_mut_obj_add_str(d,obj,"timeZone",p->zone) &&
        yyjson_mut_obj_add_str(d,obj,"osdMode",p->osd) &&
        // 持久化和遥测在此共用一处取值，增量比较也能看到模式变化。
        yyjson_mut_obj_add_str(d,obj,"notificationMode",p->notification) &&
        (!*p->format || yyjson_mut_obj_add_str(d,obj,"timeFormat",p->format)) &&
        (!*p->night || yyjson_mut_obj_add_str(d,obj,"nightVisionMode",p->night));
    // 上报真实隐私开关，持久文件只记录自身的版本。
    // 分离这两组字段，恢复文件就不会覆盖控制日志中较新的隐私许可。
    if (telemetry) ok = ok && yyjson_mut_obj_add_bool(d,obj,"cameraEnabled",p->camera) &&
                              yyjson_mut_obj_add_bool(d,obj,"microphoneEnabled",p->microphone);
    // 本地快照单独升级，平台 MQTT 的 schemaVersion 保持不变。
    else ok = ok && yyjson_mut_obj_add_uint(d,obj,"schemaVersion",2) &&
                     yyjson_mut_obj_add_uint(d,obj,"privacyEpoch",p->options.privacy_epoch);
    // 任何子字段失败都禁止返回部分编码。
    // 最终字符串独立分配，临时文档在这里统一销毁。
    char *data = ok ? yyjson_mut_write(d,0,NULL) : NULL;
    yyjson_mut_doc_free(d);
    return data;
}
