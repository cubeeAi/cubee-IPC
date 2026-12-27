// 录像报告工作者独占 TF 文件读取和封面上传，MQTT 连接由控制线程独占。
#ifndef CUBEE_REPORTS_H
#define CUBEE_REPORTS_H
#include "cubee_config.h"
#include "cubee_mqtt.h"
#include "cubee_maintenance.h"

struct cubee_reports;
struct cubee_alerts;
// 队列由属性协调器持有。变更许可时使未上传的旧任务失效。
int cubee_alerts_open(struct cubee_alerts **,struct cubee_capture *,bool images);
void cubee_alerts_close(struct cubee_alerts *);
void cubee_alerts_configure(struct cubee_alerts *,const char *mode,bool camera,uint64_t privacy);
// 检测线程和写者分别借用。仅做有界内存操作，不等待磁盘、硬件或网络。
uint64_t cubee_alerts_policy(void *);
void cubee_alerts_push(void *,const struct cubee_notice *,const char *occurred,const char *recording);
// 独立的 QoS1 在途位置，避免封面授权或历史补发阻塞即时告警。
int cubee_alerts_poll(struct cubee_reports *,struct cubee_mqtt *,unsigned tag);
void cubee_alerts_confirm(struct cubee_reports *);
// 工作对象的生命周期只覆盖一次已连接会话。断线时唤醒等待并释放本地资源。
int cubee_reports_open(struct cubee_reports **out,const struct cubee_config *,struct cubee_maintenance *,
                       struct cubee_alerts *);
// 完成同步退出后清空句柄，重复关闭空对象安全。
void cubee_reports_close(struct cubee_reports **out);
// poll 只提交一条消息。回执按专属传输标记关联，上传授权还需检查业务响应。
int cubee_reports_poll(struct cubee_reports *,struct cubee_mqtt *,unsigned tag);
// 当且仅当本模块标记收到可靠传输确认时调用。
void cubee_reports_confirm(struct cubee_reports *);
// 响应借用至调用返回。
// 仅匹配当前请求的有效消息被复制。
void cubee_reports_response(struct cubee_reports *,const struct cubee_message *);
#endif
