// 属性快照是值类型，字符串只借用进程级配置和静态常量。
// 工作线程修改副本，只有持久化完成才能交付给控制线程。
#ifndef CUBEE_PROPERTY_STATE_H
#define CUBEE_PROPERTY_STATE_H
#include "cubee_config.h"
#include "json_load.h"

// 接单时复制已确认的属性，在副本上检验输入和执行变更。
// 时间与显示选项使用内嵌数组，不借用消息文档。
struct cubee_properties {
    struct cubee_recording_options options;
    char zone[65], format[4], osd[9], night[9];
    // 随属性快照原子提交，关通知不改变录像和检测许可。
    char notification[9];
    // 许可单独保存在控制日志中，不能重复写入属性文件。
    bool camera, microphone;
};

// 每类变更具有独立的硬件操作和回滚范围。
enum cubee_change {
    CUBEE_ZONE, CUBEE_DISPLAY, CUBEE_DETECT, CUBEE_RECORD, CUBEE_CAMERA, CUBEE_MIC,
    CUBEE_PRIVACY, CUBEE_REGIONS, CUBEE_NOTIFICATION
};

// 单通道数组按整份替换。解析返回后不保留消息中的任何指针。
int cubee_regions_read(yyjson_val *, struct cubee_zones *, bool privacy);
bool cubee_regions_write(yyjson_mut_doc *, yyjson_mut_val *, const struct cubee_zones *, bool privacy);

// 启动读取和原子保存只操作设备配置指定的属性文件。
int cubee_properties_load(const char *path, const struct cubee_config *, struct cubee_properties *);
int cubee_properties_save(const char *path, const struct cubee_properties *);
// 时区文件独立提交，调用方在后续操作失败时负责恢复。
int cubee_zone_install(const char *path, const char *name);
// -ENOTSUP 区分暂未开放的硬件能力与消息错误。
int cubee_properties_patch(struct cubee_properties *, yyjson_val *payload, enum cubee_change *kind);
// 编码结果由调用者释放，不包含本地硬件路径、挂载身份及凭据。
char *cubee_properties_json(const struct cubee_properties *, bool telemetry);
#endif
