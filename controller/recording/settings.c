// 本地配置和平台可变属性独立验证。平台只能替换允许的业务字段。
#include "private.h"

// 物理文件的分段时长与逻辑事件前后窗口分别限制。
// 禁用状态仍允许预配置下次录制参数。
// 两种模式共享相同的物理段约束。
static bool cubee_policy_valid(const struct cubee_recording_options *o)
{
    return o->mode && (EQ(o->mode,"continuous") || EQ(o->mode,"events")) &&
        o->segment_seconds && o->segment_seconds <= 900 && o->pre_record_sec <= 60 &&
        o->post_record_sec <= 60 && o->retrigger_sec <= 360;
}

// 校验目录、配额和几何规则，尚不打开设备或申请媒体通道。
// 自动挂载信息由存储模块验证。
// 录像模块只限制会影响写入预算的选项。
// 任何非法项都必须在启动线程前拒绝。
int cubee_recording_validate(const struct cubee_recording_options *o)
{
    // 最大文件数包含轮转时的临界状态。
    // 零 max_bytes 保留按容量比例分配的语义。
    // 保护余量始终独立生效。
    if (!o || !cubee_policy_valid(o) || cubee_storage_validate(&o->storage,o->auto_mount) ||
        o->usage_percent < 1 || o->usage_percent > 98 || o->max_segments < 2 ||
        o->max_segments > MAX_HISTORY || o->sync_seconds < 1 || o->sync_seconds > 30 ||
        (o->max_bytes && (o->max_bytes < 4194304 || o->max_bytes > (UINT64_C(1)<<40))) ||
        o->reserve_bytes < 4194304 || o->reserve_bytes > (UINT64_C(16)<<30) ||
        o->detection.count > 4) return -EINVAL;
    // 所有规则在同一个分析通道内共享身份空间。
    // 无法区分的重名规则不能参与事件上报。
    for (unsigned i = 0; i < o->detection.count; ++i) {
        const struct cubee_detection_rule *r = &o->detection.rules[i];
        // 转无符号后负数也会落在范围以外。
        if (!cubee_rule_valid(r->id) || (unsigned)r->x1 > 10000 || (unsigned)r->x2 > 10000 ||
            (unsigned)r->y1 > 10000 || (unsigned)r->y2 > 10000 || !memchr(r->behavior,0,sizeof(r->behavior))) return -EINVAL;
        // 只有四个规则槽，固定次数比较即可。
        for (unsigned j = 0; j < i; ++j)
            if (EQ(r->id,o->detection.rules[j].id)) return -EINVAL;
        // 区域内侧、外侧各保留一百单位滞回带，越线允许任意方向。
        // 线段仅要求两个端点不同。
        // 矩形还要求左上与右下严格有序。
        if (EQ(r->behavior,"lineCrossing")) {
            if (r->x1 == r->x2 && r->y1 == r->y2) return -EINVAL;
        } else if (!EQ(r->behavior,"regionIntrusion") || r->x2-r->x1 <= 200 || r->y2-r->y1 <= 200) return -EINVAL;
    }
    return 0;
}

// 八个字段整组提交，任何错误都不修改旧配置。
// 模式指向进程内常量，不借用 JSON 文本。
// 解析上限与 MQTT 业务载荷一致。
// 调用者提供已有配置，保留挂载、容量和本地安装规则。
int cubee_recording_settings(const char *json, size_t size, struct cubee_recording_options *out)
{
    if (!out || !json || !size || size > 16384) return -EINVAL;
    yyjson_doc *doc = yyjson_read(json,size,0);
    if (!doc) return -EINVAL;
    // 整份副本只在校验通过后发布。
    // 任何中途错误都不能留下半组窗口配置。
    struct cubee_recording_options o = *out;
    yyjson_val *v = yyjson_doc_get_root(doc);
    const char *mode = cubee_text(v,"mode",10);
    o.mode = mode && EQ(mode,"events") ? "events" : mode && EQ(mode,"continuous") ? "continuous" : NULL;
    // 必须同时给齐八个字段。
    // 拒绝重复键，避免不同解码器选用不同值。
    // 没有权限修改本地路径和设备名称。
    bool ok = FIELDS(v,"enabled","mode","audioEnabled","clipDurationSec","preRecordSec",
        "postRecordSec","retriggerSec","stopWhenInactive") && cubee_bool(v,"enabled",&o.enabled,false) &&
        cubee_bool(v,"audioEnabled",&o.audio,false) &&
        cubee_bool(v,"stopWhenInactive",&o.stop_when_inactive,false) &&
        cubee_unsigned(v,"clipDurationSec",900,&o.segment_seconds,false) &&
        cubee_unsigned(v,"preRecordSec",60,&o.pre_record_sec,false) &&
        cubee_unsigned(v,"postRecordSec",60,&o.post_record_sec,false) &&
        cubee_unsigned(v,"retriggerSec",360,&o.retrigger_sec,false) && cubee_policy_valid(&o);
    yyjson_doc_free(doc);
    if (ok) *out = o;
    return ok ? 0 : -EINVAL;
}

// 保留合法目标的顺序和重复项，执行时才合并成硬件位掩码。
// 仅允许完整通道对象。
// 可选的自动灵敏度默认关闭。
static bool cubee_channel(yyjson_val *v, unsigned *channel, struct cubee_detection_settings *s)
{
    // 空数组表示主动清空所有类型。
    // 类型名只包含协议枚举的 ASCII 名称。
    yyjson_val *types = GET(v,"types");
    if (!FIELDS(v,"channel","enabled","types","sensitivity","autoSensitivity") ||
        !cubee_unsigned(v,"channel",15,channel,false) || !cubee_bool(v,"enabled",&s->enabled,false) ||
        !cubee_unsigned(v,"sensitivity",100,&s->sensitivity,true) ||
        !cubee_bool(v,"autoSensitivity",&s->automatic,true) ||
        !yyjson_is_arr(types) || yyjson_arr_size(types) > 4) return false;
    size_t i, n;
    yyjson_val *t;
    // 已确认数组至多四个元素。
    // 按完整字符串比较可拦截隐藏空字符。
    yyjson_arr_foreach(types,i,n,t) {
        if (!yyjson_equals_str(t,"person") && !yyjson_equals_str(t,"vehicle") &&
            !yyjson_equals_str(t,"pet") && !yyjson_equals_str(t,"motion")) return false;
        strcpy(s->types[i],yyjson_get_str(t));
    }
    return true;
}

// 空数组显式清除检测选择。异板通道须通过完整结构校验后才报不支持。
// 单通道设备仍需解析平台的多通道格式。
// 收到其他合法通道时报告能力差异。
// 非法字段优先返回参数错误。
int cubee_detection_settings_read(const char *json, size_t size, struct cubee_detection_settings *out)
{
    if (!out || !json || !size || size > 16384) return -EINVAL;
    yyjson_doc *doc = yyjson_read(json,size,0);
    if (!doc) return -EINVAL;
    yyjson_val *rows = yyjson_doc_get_root(doc), *row;
    struct cubee_detection_settings next = {0};
    // 一个比特表示一个已出现的逻辑通道。
    // 重复通道没有确定的合并语义。
    unsigned seen = 0;
    int rc = yyjson_is_arr(rows) && yyjson_arr_size(rows) <= 16 ? 0 : -EINVAL;
    size_t i, n;
    if (!rc) yyjson_arr_foreach(rows,i,n,row) {
        // 每行重新设置默认灵敏度。
        // 后一通道不得继承前一通道的值。
        unsigned ch = 0;
        struct cubee_detection_settings s = {.present=true,.sensitivity=50};
        if (!cubee_channel(row,&ch,&s) || (seen & (1u << ch))) { rc = -EINVAL; break; }
        seen |= 1u << ch;
        if (!ch) next = s;
    }
    yyjson_doc_free(doc);
    // 只允许空表或零号通道。
    // 未接受的候选不改变设备现有规则。
    if (!rc && seen > 1) return -ENOTSUP;
    if (!rc) *out = next;
    return rc;
}
