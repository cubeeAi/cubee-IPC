// 直播命令协调器。只在控制线程调用，单一观看槽与回放容量由调用方共享。
// 传输工作者拥有房间和视频缓冲，控制线程拥有日志和 MQTT 会话。
#ifndef CUBEE_VIEW_H
#define CUBEE_VIEW_H

#include "cubee_journal.h"
#include "cubee_media.h"

struct cubee_room;
struct cubee_capture;
struct cubee_storage_options;

struct cubee_view;

// options 中的字符串及媒体上下文由控制线程持有到观看完全关闭。
// 本地媒体路径、相机状态和音频授权均不能由远程命令选择。
struct cubee_view_options {
    const char *device, *ca, *socket_path;
    enum cubee_live_quality quality;
    uint32_t duration_us;
    // busy 表示其他业务正占用观看槽或正在切换媒体属性。
    // 麦克风授权必须独立传入，不随摄像头开关自动扩大。
    bool busy, audio;
    // 已保存的开启意愿不能代替自检成功。自检失败时只阻止实时采集。
    bool camera_unavailable;
    // 工作线程可在信令和视频之后处理本次已获授权的音频和控制。
    // 不持有房间，不能等待磁盘、MQTT 或硬件，非零返回值终止观看。
    int (*service)(void *context, struct cubee_room *room, bool video_sent);
    void *context;
    // 正常设备会话持有采集租约；独立集成测试只接入现有副路。
    struct cubee_capture *capture;
    // 回放不启动摄像头，按卡片身份和录像目录打开已授权片段。
    const struct cubee_storage_options *storage;
    const char *executable;
};

// cubee_view_command 接单与处理重投，返回零表示对应回执已经持久化。
// -ENOMSG 留给其他业务。-EEXIST 表示身份冲突，-ENOSPC 表示容量不足。
// 接单成功后由控制线程确认 MQTT 下行，再通过日志有序发送业务结果。
int cubee_view_command(struct cubee_view **slot, struct cubee_journal *journal,
                        const struct cubee_view_options *options, const struct cubee_message *msg);

// cubee_view_poll 在主循环中推进状态，首次可靠回执送达才开始建轨。
// 每次调用不等待媒体帧。结束时先关闭媒体和房间，再提交终态、释放槽位。
int cubee_view_poll(struct cubee_view **slot, struct cubee_journal *journal);

// 控制连接断开或撤回权限时立即请求停止，再持续调用 poll 直至槽为空。
// 撤销异步生效，不能将发出停止请求等同于底层通道已释放。
// 用于互斥检查，空槽及普通直播均返回 false。
bool cubee_view_playback(struct cubee_view *slot);
void cubee_view_cancel(struct cubee_view *slot);
// 更新实时观看的暂停请求，返回仍可能持有相机的状态，回放始终为假。
bool cubee_view_hold(struct cubee_view *slot, bool hold);
// 仅在控制日志失败或进程退出时使用，未完成命令保留在持久化日志供恢复。
int cubee_view_discard(struct cubee_view **slot);

#endif
