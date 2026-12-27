// 设置协调器只关联一个媒体服务。调用者拥有控制日志和 MQTT。
#ifndef CUBEE_SETTINGS_H
#define CUBEE_SETTINGS_H
#include "cubee_config.h"
#include "cubee_capture.h"
#include "cubee_maintenance.h"

// 整个控制会话只创建一次，网络重连期间本地录制继续运行。
// localtime 是设备固定系统路径，测试使用临时目录。
struct cubee_settings;
// 连接层只借用告警队列，关闭会话不会重建检测身份。
struct cubee_alerts;
struct cubee_alerts *cubee_settings_alerts(struct cubee_settings *);
int cubee_settings_open(struct cubee_settings **out, const struct cubee_config *cfg,
                        struct cubee_journal *journal, const char *localtime);
// 关闭会等待后台工作退出，回收录像器后释放采集服务。
// 调用者须先归还所有观看租约。
int cubee_settings_close(struct cubee_settings **settings);

// 借用至 close。已配置录像目录且合法时才允许回放和导出。
struct cubee_capture *cubee_settings_capture(struct cubee_settings *);
struct cubee_maintenance *cubee_settings_jobs(struct cubee_settings *);
const struct cubee_storage_options *cubee_settings_storage(struct cubee_settings *);

// 主线程接单，业务 ACK 确认后由工作线程执行。
// 关闭摄像头时，主线程先取消观看，再等待退出后释放硬件。
int cubee_settings_command(struct cubee_settings *,const struct cubee_message *);
// 调用方传入仍在使用摄像头的观看状态。
// 正在等待回执或线程完成时保留请求，由主循环继续推进。
int cubee_settings_poll(struct cubee_settings *,bool live_active);
bool cubee_settings_stopping(struct cubee_settings *);
// 仅隐私代际切换时暂停直播，历史回放不占用相机。
bool cubee_settings_privacy_changing(struct cubee_settings *);
// 正在等待业务接单确认的请求也占用唯一的属性执行位置。
bool cubee_settings_busy(struct cubee_settings *);
// 只读已提交的策略，不触发硬件查询。
// 此偏好仅用于起播，不限制本次会话的手动切档。
bool cubee_settings_prefer_primary(const struct cubee_settings *);
bool cubee_settings_enabled(struct cubee_settings *);
// 两种上报结果均由调用者释放，存储快照首次采样前可能为空。
char *cubee_settings_json(struct cubee_settings *);
char *cubee_settings_storage_json(struct cubee_settings *);
#endif
