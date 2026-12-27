// 控制状态、媒体执行和后台观察的私有同步边界。
#ifndef CUBEE_PROPERTIES_PRIVATE_H
#define CUBEE_PROPERTIES_PRIVATE_H
#include "state.h"
#include "cubee_settings.h"
#include <pthread.h>
#include <stdatomic.h>

// 每个协调器对应一份设备配置与单个持久控制日志。
// 配置、日志和系统时区路径由主控持有，其余后台资源在关闭时集中回收。
struct cubee_settings {
    const struct cubee_config *cfg;
    struct cubee_journal *journal;
    struct cubee_maintenance *jobs;
    struct cubee_capture *capture;
    // 告警跨连接排队，晚于录像器退出、先于采集服务释放。
    struct cubee_alerts *alerts;
    const char *localtime;
    // 根据同一控制状态路径派生，分别供属性快照和卡维护任务使用。
    char *path, *deletions;
    // 主线程独占接单信息，等待上一个操作完成后才接受下一项。
    char id[257];
    // current 用于上报和生成下一份候选值。
    // candidate 在工作线程开始到回收之间保持只读。
    struct cubee_properties current, candidate;
    enum cubee_change kind;
    bool running, storage;
    pthread_t action;
    // 工作线程先写 result 再发布完成标志。
    // 主线程只在确认完成后读取结果并更新日志。
    atomic_bool complete;
    // 从接单到持久化终态之间，存储观察者不得按旧策略重新启动录像。
    // failure 只归主控线程使用，发生不可恢复错误后拒绝重复执行同一操作。
    atomic_bool changing;
    int failure;
    int result;
    // 卡维护线程可暂停和恢复录像，和属性执行者共享同一把写锁。
    // SCCB 或媒体操作不持有 MQTT 线程需要的锁。
    pthread_mutex_t writer;
    // active 用于从失败操作或维护暂停中恢复。
    // 录像器需要稳定的运行选项和最近一次格式化后的卷身份。
    struct cubee_properties active;
    struct cubee_recording_options runtime;
    struct cubee_mount_identity identity;
    struct cubee_recorder *recorder;
    // 首帧准备回调也需要读取显示状态，因此不能借用 writer。
    pthread_mutex_t display;
    // 时钟与首帧回调共享已生效的显示参数，不读取待提交的候选配置。
    struct cubee_properties visible;
    pthread_t clock, monitor;
    // 这些标志只记录已经成功创建、退出时需要等待的线程。
    bool ticking, watching;
    atomic_bool stopping;
    // 当前卡状态仅在采样完成后替换。主线程不等待读盘或启动检查。
    pthread_mutex_t status;
    // 完整序列化的卡状态由采样线程整体替换，读者在锁内复制。
    char *card;
};

// 录像启停和检测替换必须持有 writer。调用控制日志的入口限于主线程。
int cubee_recorder_apply(struct cubee_settings *, const struct cubee_properties *);
// 首帧操作与后台刷新使用独立的 display 锁，避免和录制启动互相等待。
int cubee_display_prepare(void *ctx);
void *cubee_display_thread(void *ctx);
// 首次存储探测和插卡恢复共用同一入口，录像器与任务表都由协调器持有。
void cubee_settings_sample(struct cubee_settings *);
void cubee_recorder_resume(struct cubee_settings *);
void *cubee_storage_thread(void *ctx);
void *cubee_property_thread(void *ctx);
#endif
