// 在临时文件中构造版本清单，覆盖对外上报及早拒绝场景。
#define _POSIX_C_SOURCE 200809L
#include "cubee_inventory.h"
#include "cubee_time.h"
#include "cubee_zone.h"
#include "json_fields.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

// 样例不使用真实用户版本号和设备身份。
static void cubee_case(const char *version, const char *type, bool valid)
{
    char path[] = "/tmp/cubee-inventory-XXXXXX";
    // 每个样例使用独立路径。
    // 并发运行或先前测试失败不应覆盖其他进程的清单。
    int fd = mkstemp(path);
    assert(fd >= 0);
    // 保留真实的硬件和模块层次，只改变本轮需要检查的类型与版本。
    // 中文型号同时覆盖多字节读取。
    assert(dprintf(fd, "{\"hardware\":{\"model\":\"测试机\"},\"modules\":[{"
        "\"moduleCode\":\"MAIN\",\"artifactType\":\"%s\",\"version\":\"%s\"}]}",type,version)>0);
    // 先结束写入，再经正式加载入口读取。
    // 不能直接把内存中的对象交给上报器。
    assert(!close(fd));
    struct cubee_inventory *inv = NULL;
    assert(!cubee_inventory_load(path,&inv) == valid);
    // 在成功和拒绝两条路径都先清除临时输入。
    // 后续序列化不得重新访问该文件。
    assert(!unlink(path));
    if (!valid) return;
    // 清单已从磁盘移除，重连时仍可从已验证的安装身份生成独立消息。
    // 传入固定启动证据，无需读取真实复位寄存器。
    // 绝对秒数选在纪元附近便于精确核对输出。
    struct cubee_boot boot = {"66d0f4df-ab8a-44ea-8000-a00400000000","WATCHDOG_RESET"};
    char *json = NULL;
    assert(!cubee_inventory_report(inv,&boot,123,&json));
    // 先销毁清单再检查上报，验证输出具有独立生命周期。
    // 解析文档建立后即可归还消息缓冲。
    cubee_inventory_free(&inv);
    yyjson_doc *doc = yyjson_read(json,strlen(json),0);
    free(json);
    yyjson_val *info = yyjson_obj_get(yyjson_doc_get_root(doc),"versionInfo");
    // 时间格式必须明确带 UTC 标记。
    // 模块数组位于版本对象内部，不能错误地放在信封顶层。
    assert(yyjson_equals_str(yyjson_obj_get(info,"reportedAt"),"1970-01-01T00:02:03Z"));
    assert(yyjson_arr_size(yyjson_obj_get(info,"modules")) == 1);
    yyjson_doc_free(doc);
}

// 校验时间接口不依赖系统本地时区，越界日期不能自动进位。
int main(void)
{
    cubee_case("1.2.3","FIRMWARE",true);
    // 同一预发布后缀对模型有效，对正式主固件无效。
    // 构建元数据允许保留零填充。
    cubee_case("1.2.3-alpha.1+002","MODEL",true);
    cubee_case("1.2.3-alpha.1","FIRMWARE",false);
    // 纯数字预发布编号和核心次版本均不允许多余的前导零。
    cubee_case("1.2.3-01","MODEL",false);
    cubee_case("1.02.3","MODEL",false);
    // 段数不足和类型未知分别覆盖两种清单拒绝条件。
    cubee_case("2.0","FIRMWARE",false);
    cubee_case("2.0.1","OTHER",false);
    int64_t us;
    // 带正时差的输入需先回到 UTC。
    // 纳秒尾数直接舍弃，不允许四舍五入改变微秒定位。
    assert(!cubee_timestamp("1970-01-01T08:00:00.123456789+08:00",&us) && us == 123456);
    // 负一微秒是合法时间，必须用返回码判断成功。
    assert(!cubee_timestamp("1969-12-31T23:59:59.999999Z",&us) && us == -1);
    // 检查非闰年日期、缺少时区和空小数部分。
    // 即使可由系统时间库自动修正也不能接受。
    assert(cubee_timestamp("2025-02-29T00:00:00Z",&us));
    assert(cubee_timestamp("2024-02-29T00:00:00",&us));
    assert(cubee_timestamp("2024-02-29T00:00:00.Z",&us));
    assert(cubee_monotonic_ms() >= 0);
    // 换算纽约跨夏令时的相邻两秒，并核实上海的 12 小时制显示。
    // 这组测试只检查发给媒体服务的负载，不替代真实画面验收。
    uint8_t out[32];
    assert(cubee_osd("Asia/Shanghai","timeLogo",true,0,out) == 23);
    assert(out[0]==2 && !strcmp((char *)out+1,"1970-01-01 08:00:00 AM"));
    assert(cubee_osd("America/New_York","time",false,1710053999,out)==20);
    assert(!strcmp((char *)out+1,"2024-03-10 01:59:59"));
    assert(cubee_osd("America/New_York","time",false,1710054000,out)==20);
    assert(!strcmp((char *)out+1,"2024-03-10 03:00:00"));
    // 关闭指令不携带时间正文。
    // 类似文件路径的输入不可越过打包的时区名称表。
    assert(cubee_osd("Etc/UTC","off",false,0,out)==1 && out[0]==0);
    assert(cubee_osd("../bad","time",true,0,out)<0);
    return 0;
}
