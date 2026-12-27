// 模拟首次启动、断电恢复和旧版字段缺省，不触碰实机属性。
#define _POSIX_C_SOURCE 200809L
#include "../state.h"
#include <assert.h>
#include <unistd.h>

// 平台下发只能修改白名单中的单个属性。
static int cubee_apply(struct cubee_properties *p, const char *json)
{
    // 测试保留与真实 MQTT 消息相同的字段类型和嵌套层次。
    // 调用结束立即释放文档，后续断言只能使用属性自己的副本。
    yyjson_doc *doc = yyjson_read(json,strlen(json),0);
    enum cubee_change kind;
    int rc = cubee_properties_patch(p,yyjson_doc_get_root(doc),&kind);
    yyjson_doc_free(doc);
    return rc;
}

// 使用进程独占的临时目录，验证相对路径写入与启动恢复。
// 测试结束后只删除本次创建的两个文件和目录。
int main(void)
{
    char dir[] = "/tmp/cubee-properties-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    // 空本地配置模拟没有用户设置的首次启动。
    // 默认时区和画面显示方式应来自本机定义。
    struct cubee_config cfg = {0};
    struct cubee_properties p, loaded; // 两个实例不共享解码后的列表。
    assert(!cubee_properties_load("state",&cfg,&p));
    assert(!strcmp(p.osd,"timeLogo") && !strcmp(p.zone,"Asia/Shanghai"));
    // 未配置时关闭；枚举大小写错误、空值及错误类型都不能覆写已确认值。
    assert(!strcmp(p.notification,"off"));
    assert(!cubee_apply(&p,"{\"identifier\":\"notificationMode\",\"value\":\"rich\"}"));
    assert(cubee_apply(&p,"{\"identifier\":\"notificationMode\",\"value\":\"Rich\"}")==-EINVAL);
    assert(cubee_apply(&p,"{\"identifier\":\"notificationMode\",\"value\":null}")==-EINVAL);
    assert(!strcmp(p.notification,"rich"));
    // 从真实序列化结果移除可选字段，模拟旧版属性文件，其他隐私字段仍需校验。
    char *old = cubee_properties_json(&p,false);
    char *field = old ? strstr(old,",\"notificationMode\":\"rich\"") : NULL;
    assert(field);
    // 连同前导逗号移除完整字段，避免把 JSON 语法错误当成缺省值测试。
    const char *tail = field+strlen(",\"notificationMode\":\"rich\"");
    memmove(field,tail,strlen(tail)+1);
    // 覆盖的是本次测试的私有文件，后续正常保存应当能把旧格式升级。
    FILE *legacy = fopen("state","wb");
    assert(legacy && fputs(old,legacy)>=0 && !fclose(legacy));
    free(old);
    assert(!cubee_properties_load("state",&cfg,&loaded) && !strcmp(loaded.notification,"off"));
    // 真实时区文件仅写入测试目录。路径穿越不能作为 IANA 标识。
    assert(!cubee_zone_install("zone",p.zone));
    assert(cubee_apply(&p,"{\"identifier\":\"timeZone\",\"value\":\"../etc\"}")==-EINVAL);
    // 暂未支持的硬件操作必须和非法参数区分。
    // 空值不能隐式关闭摄像头。
    assert(cubee_apply(&p,"{\"identifier\":\"nightVisionMode\",\"value\":\"off\"}")==-ENOTSUP);
    assert(cubee_apply(&p,"{\"identifier\":\"cameraEnabled\",\"value\":null}")==-EINVAL);
    // 连续设置不同显示属性，检查后一次修改不会清除前一项。
    // 关闭叠加显示后也应保留时间格式。
    assert(!cubee_apply(&p,"{\"identifier\":\"osdMode\",\"value\":\"off\"}"));
    assert(!cubee_apply(&p,"{\"identifier\":\"timeFormat\",\"value\":\"12h\"}"));
    assert(!cubee_apply(&p,"{\"identifier\":\"detectionSettings\",\"value\":[]}"));
    // 同时保留两份选区。框边界属于隐私，侦测三角形边界仍可命中。
    assert(!cubee_apply(&p,"{\"identifier\":\"privacyZones\",\"value\":[{\"channel\":0,"
        "\"enabled\":true,\"regions\":[{\"x1\":1,\"y1\":2,\"x2\":100,\"y2\":100}]}]}"));
    assert(!cubee_apply(&p,"{\"identifier\":\"detectionZones\",\"value\":[{\"channel\":0,"
        "\"enabled\":true,\"regions\":[{\"points\":[{\"x\":0,\"y\":0},{\"x\":10000,\"y\":0},"
        "{\"x\":0,\"y\":10000}]}]}]}"));
    assert(!cubee_zone_contains(&p.options.zones,100,100)); // 两个区域重叠，矩形右下角仍不可触发。
    assert(cubee_zone_contains(&p.options.zones,5000,5000)); // 三角形斜边允许命中。
    assert(!cubee_zone_contains(&p.options.zones,5001,5000)); // 沿横轴越界一个单位。
    // 任一无效字段、退化或自交均不能部分覆盖现行策略。
    assert(cubee_apply(&p,"{\"identifier\":\"privacyZones\",\"value\":[{\"channel\":0,"
        "\"enabled\":true,\"regions\":[]}]}")==-EINVAL);
    assert(cubee_apply(&p,"{\"identifier\":\"privacyZones\",\"value\":[{\"channel\":0,"
        "\"enabled\":false,\"regions\":[{\"x1\":1.5,\"y1\":0,\"x2\":999,\"y2\":100}]}]}")==-EINVAL);
    assert(cubee_apply(&p,"{\"identifier\":\"privacyZones\",\"value\":[{\"channel\":0,"
        "\"enabled\":true,\"regions\":[{\"x1\":1,\"y1\":0,\"x2\":1,\"y2\":100}]}]}")==-EINVAL);
    assert(cubee_apply(&p,"{\"identifier\":\"detectionZones\",\"value\":[{\"channel\":0,"
        "\"enabled\":true,\"regions\":[{\"points\":[{\"x\":0,\"y\":0},{\"x\":30,\"y\":20},"
        "{\"x\":0,\"y\":20},{\"x\":20,\"y\":0}]}]}]}")==-EINVAL);
    // 空通道数组是清除操作，未知通道与重复通道均不能等价于清除。
    assert(cubee_apply(&p,"{\"identifier\":\"privacyZones\",\"value\":[{\"channel\":1,"
        "\"enabled\":false,\"regions\":[]}]}")==-ENOTSUP);
    assert(cubee_apply(&p,"{\"identifier\":\"privacyZones\",\"value\":[{\"channel\":0,"
        "\"enabled\":false,\"regions\":[]},{\"channel\":0,\"enabled\":false,\"regions\":[]}]}")==-EINVAL);
    // 前面被拒绝的所有写入都不能改变已确认状态。
    assert(p.options.privacy_epoch==1 && p.options.zones.privacy.enabled && p.options.zones.detection.enabled);
    // 写入和重新载入使用不同实例，防止旧内存残留掩盖缺字段。
    // 未下发录像策略的设备不应在重启时自动获得一份策略。
    assert(!cubee_properties_save("state",&p));
    assert(!cubee_properties_load("state",&cfg,&loaded));
    // 代际只在本地持久化，不随物模型上报给平台。
    assert(loaded.options.privacy_epoch==1 && !cubee_zone_contains(&loaded.options.zones,1,2));
    assert(!strcmp(loaded.osd,"off") && !strcmp(loaded.format,"12h") && !loaded.options.policy.present);
    // 明确的空检测数组不能被默认人员规则覆盖。
    char *a = cubee_properties_json(&p,true), *b = cubee_properties_json(&loaded,true);
    // 对外上报的字段也必须在重启前后一致。
    // 这样可以检查本地字段转换是否改变远程可见的值。
    assert(a && b && !strcmp(a,b) && !strstr(a,"privacyEpoch"));
    // 清空隐私后恢复原有侦测范围，同时使前一代封面失效。
    assert(!cubee_apply(&loaded,"{\"identifier\":\"privacyZones\",\"value\":[]}"));
    assert(loaded.options.privacy_epoch==2 && cubee_zone_contains(&loaded.options.zones,1,2));
    // 损坏的本地快照必须拒绝。只改字段名，保留其他有效字段和文件长度。
    char *local = cubee_properties_json(&p,false); // 使用当前版本实际写盘格式。
    assert(local && strstr(local,"privacyZones"));
    *strstr(local,"privacyZones") = 'X';
    FILE *file = fopen("state","wb");
    assert(file && fwrite(local,1,strlen(local),file)==strlen(local) && !fclose(file));
    free(local);
    // 失败时不允许上层打开媒体服务。
    assert(cubee_properties_load("state",&cfg,&loaded)==-EINVAL);
    free(a);
    free(b);
    assert(!unlink("zone") && !unlink("state"));
    // 先离开测试目录再回收目录本身。
    assert(!chdir("/") && !rmdir(dir));
    return 0;
}
