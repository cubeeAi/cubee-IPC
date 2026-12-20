// 一个工作线程一次只处理一条录像报告或一个封面任务。
#ifndef CUBEE_REPORTS_PRIVATE_H
#define CUBEE_REPORTS_PRIVATE_H
#include "cubee_reports.h"
#include "cubee_time.h"
#include "json_load.h"
#include <pthread.h>
#include <stdatomic.h>

struct cubee_reports {
    // 配置和维护对象由当前会话持有，必须晚于工作线程销毁。
    const struct cubee_config *cfg;
    struct cubee_maintenance *jobs;
    pthread_t thread;
    // 条件变量和控制线程共享此锁。
    // 网络慢路径不在锁内进行。
    pthread_mutex_t lock;
    pthread_cond_t changed;
    // 传输进度回调只读原子状态，不会递归取得交接锁。
    atomic_bool stop;
    // 仅在 lock 内交接 MQTT 正文和确认。工作者在送达前保持正文有效。
    const char *wire;
    // 空身份表示普通事件，不等待业务响应。
    char id[65];
    // sent 对应本地发送成功，confirmed 对应当前连接上的 PUBACK。
    bool sent, confirmed;
    // 响应一旦交付，负责释放文档的所有权转移至申请线程。
    yyjson_doc *grant;
};

// id 非空时额外等待媒体上传授权，响应文档转移给调用者。
// 只向当前设备的 event 或 request 主题发送，禁止指定任意目的地。
int cubee_submit(struct cubee_reports *,const char *wire,const char *id,yyjson_doc **reply);
// JPEG 由调用者管理，上传结束前必须保持不变。
int cubee_upload(struct cubee_reports *r, struct cubee_cover *c, uint8_t *jpeg);
// 构建结果只修改内存，持久化由调用线程执行。
int cubee_cover_result(struct cubee_cover *,const char *reason);
// 授权判定无需联网，失败不会向 URL 发出探测。
int cubee_grant_check(yyjson_val *g,const struct cubee_config *cfg,size_t size);
#endif
