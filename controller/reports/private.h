// 一个工作线程一次只处理一条录像报告或一个封面任务。
#ifndef CUBEE_REPORTS_PRIVATE_H
#define CUBEE_REPORTS_PRIVATE_H
#include "cubee_reports.h"
#include "cubee_time.h"
#include "json_load.h"
#include <pthread.h>
#include <stdatomic.h>

// 同一时间最多保留一轮四类目标的图片。每个槽只由其当前阶段的工作者操作。
enum cubee_picture_state { CUBEE_EMPTY, CUBEE_CAPTURE_PENDING, CUBEE_CAPTURE_BUSY,
                           CUBEE_UPLOAD_PENDING, CUBEE_UPLOAD_BUSY, CUBEE_RESULT };
struct cubee_picture {
    enum cubee_picture_state state;
    bool interrupted; // 断线时标记仍处于阻塞硬件调用中的图片。
    // 只保留设备内部分配的检测身份，不接受网络提供的文件名或业务标识。
    struct cubee_notice notice;
    uint64_t privacy;
    // 推迟告警时复制录像写者的短期借用参数，不能保留指向栈或索引的指针。
    char occurred[25], recording[65];
    int64_t timestamp; // 重连或等待上传均不改变首次命中的告警时间。
    bool uploaded; // 仅 PUT 成功且资源引用已写入结果后，才可上报图文。
    // 拍摄线程转交后由上传线程释放，断线时统一回收尚未处理的缓冲。
    uint8_t *jpeg;
    size_t size;
    // 结果冻结后只有 MQTT 线程可以在确认后回收该槽。
    char result[2049];
};

struct cubee_reports {
    // 配置和维护对象由当前会话持有，必须晚于工作线程销毁。
    const struct cubee_config *cfg;
    struct cubee_maintenance *jobs;
    pthread_t thread;
    // 告警队列借自协调器，连接断开只清理在途标记。
    struct cubee_alerts *alerts;
    bool alert_sent, images_pending;
    struct cubee_picture *result_sent;
    // 仅报告工作者设置此指针，供当前 PUT 的进度回调检查许可。
    struct cubee_picture *uploading;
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
// 挂接与摘除都在报告线程不再使用当前连接时执行。
void cubee_alerts_attach(struct cubee_reports *);
void cubee_alerts_detach(struct cubee_reports *);
// 仅上传工作者消费就绪图像。每个任务都必须产生可独立重发的结果。
void cubee_alerts_upload(struct cubee_reports *);
// 主控在检查发送窗口前通知后台有新图，不阻塞告警生产者。
void cubee_alerts_wake(struct cubee_reports *);
int cubee_picture_upload(struct cubee_reports *,struct cubee_picture *);
int cubee_picture_result(struct cubee_picture *,const char *reason,const char *ref);
#endif
