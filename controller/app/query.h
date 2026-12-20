// 诊断与常驻控制共用平台请求身份和响应校验逻辑。
#ifndef CUBEE_QUERY_H
#define CUBEE_QUERY_H
#include "cubee_mqtt.h"
#include "json_load.h"
#include <time.h>
// 诊断中拒绝其他命令，沿用原有幂等缓存上限。
// 请求身份相同的拒绝结果必须包含同一个时间戳和错误码。
struct cubee_rejection {
    // 保留请求原始标识及终止符。
    // 不以消息到达顺序替代业务身份。
    char id[257];
    // 错误码引用本地静态常量。
    // 不会把命令正文回显到控制通道。
    const char *code;
    // 缓存首次判定时间。
    // 重复请求不能制造新的业务结果。
    time_t when;
};

// 不跨连接复用任何控制状态。配置请求和下行拒绝的 PUBACK 独立计数。
// 只有 getConfig 成功且所有已发可靠消息都已确认，才能结束诊断。
struct cubee_query {
    // 缓存只对诊断拒绝生效。
    // 真实设备动作需要独立的持久幂等日志。
    struct cubee_rejection cache[128];
    unsigned next, pending, interval;
    // req 由三十二个十六进制字符组成。
    // 预留终止位由零初始化提供。
    char req[33], data[180];
    // confirmed 只代表 MQTT 传输。
    // interval 非零表示平台校验成功。
    bool confirmed;
};


int cubee_query_new(struct cubee_query *);
int cubee_query_event(struct cubee_mqtt *,struct cubee_query *,const struct cubee_message *,const char *);
int cubee_reject(struct cubee_mqtt *,struct cubee_query *,yyjson_val *,const char *,const char *);
#endif
