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
    struct cubee_properties p, loaded;
    assert(!cubee_properties_load("state",&cfg,&p));
    assert(!strcmp(p.osd,"timeLogo") && !strcmp(p.zone,"Asia/Shanghai"));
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
    // 写入和重新载入使用不同实例，防止旧内存残留掩盖缺字段。
    // 未下发录像策略的设备不应在重启时自动获得一份策略。
    assert(!cubee_properties_save("state",&p));
    assert(!cubee_properties_load("state",&cfg,&loaded));
    assert(!strcmp(loaded.osd,"off") && !strcmp(loaded.format,"12h") && !loaded.options.policy.present);
    // 明确的空检测数组不能被默认人员规则覆盖。
    char *a = cubee_properties_json(&p,true), *b = cubee_properties_json(&loaded,true);
    // 对外上报的字段也必须在重启前后一致。
    // 这样可以检查本地字段转换是否改变远程可见的值。
    assert(a && b && !strcmp(a,b));
    free(a);
    free(b);
    assert(!unlink("zone") && !unlink("state"));
    // 先离开测试目录再回收目录本身。
    assert(!chdir("/") && !rmdir(dir));
    return 0;
}
