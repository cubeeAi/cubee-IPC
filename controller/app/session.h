// 主控只在一个线程中推进 MQTT。媒体、设置和录像各自持有工作线程。
#ifndef CUBEE_SESSION_H
#define CUBEE_SESSION_H
#include "query.h"
#include "cubee_settings.h"
#include "cubee_inventory.h"
#include "cubee_network.h"
#include "cubee_view.h"
#include "cubee_time.h"
#include <signal.h>

// 可靠发布标记只在当前连接有效，不作为平台消息字段传输。
enum cubee_sender {
    CUBEE_REPLY = 1, CUBEE_MAINTENANCE, CUBEE_VERSION, CUBEE_CAPABILITY, CUBEE_REPORT,
    CUBEE_OTA, CUBEE_OTA_REPLAY, CUBEE_ALERT
};

struct cubee_export;
struct cubee_reports;
// 会话重建只替换传输相关成员。
// 持久化队列与本地采集由进程持有。
struct cubee_runtime {
    // 配置从命令行借用，直到常驻循环全部退出。
    const struct cubee_config *cfg;
    struct cubee_broker broker;
    // 安装清单与启动原因均在首个连接前加载。
    // 它们不因网络重连而改变。
    struct cubee_inventory *inventory;
    struct cubee_boot boot;
    // 日志持有请求身份和需要重发的业务回执。
    struct cubee_journal *journal;
    struct cubee_settings *settings;
    // 任务队列借自设置协调器，不单独释放。
    struct cubee_maintenance *jobs;
    // 直播与回放共用一个观看位置。
    // 文件导出单独跟踪退出状态。
    struct cubee_view *view;
    struct cubee_export *transfer;
    // 升级记录随进程生存，网络连接只借用发送权。
    struct cubee_ota *ota;
    // 上传组件与连接同寿命，离线结果由录像目录保存。
    struct cubee_reports *reports;
    // 配置请求跨连接保留，同一操作始终使用相同请求身份和签发时间。
    struct cubee_query query;
    // 尝试次数只统计已进入发布分支的请求。
    // 业务配置周期单位为秒。
    unsigned attempts, interval;
    // 单调时钟毫秒分别控制重试、全量和差异采样。
    int64_t retry, full, sample;
    // fatal 阻止损坏的本地状态进入无限重连。
    bool fatal, first;
    // 已经生成的上报包等待确认，重连后优先补发。
    char *version, *capability;
    // 实时时戳用于校验上报是否已超过补发期限。
    time_t queued;
    bool sent_version, sent_capability;
    // 连接和网络观察器在重连时成对销毁。
    struct cubee_mqtt *client;
    struct cubee_network *network;
    // 上个成功发送的快照供差量比较，不能跨连接使用。
    yyjson_doc *previous;
};

// 进程停止信号只置位，硬件和日志仍由主线程顺序释放。
extern volatile sig_atomic_t cubee_stop;
int cubee_control_run(const struct cubee_config *cfg);
// 随机数上下界均包含在内，失败不写输出参数。
int cubee_jitter(unsigned min, unsigned max, unsigned *value);
int cubee_telemetry(struct cubee_runtime *,int64_t now,bool changed);
int cubee_dispatch_command(struct cubee_runtime *,const struct cubee_message *);
int cubee_dispatch_poll(struct cubee_runtime *);
// 断开后取消观看与导出，等待线程归还引用。
int cubee_dispatch_stop(struct cubee_runtime *);
#endif
