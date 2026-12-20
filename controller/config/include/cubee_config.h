// 设备启动配置在进程内只读，字符串共享解析文档的生命周期。
#ifndef CUBEE_CONFIG_H
#define CUBEE_CONFIG_H
#include "cubee_media_config.h"
#include "cubee_recording.h"

// cubee_config 由加载器整体分配，内部指针禁止浅复制后独立持有。
// 缺省字符串为空串，业务按实际模式决定哪些参数必填。
struct cubee_config {
    const char *device_id, *installed_inventory_file, *control_state_file;
    // MQTT 与 LiveKit 信任文件彼此独立。
    struct {const char *broker, *secret_env, *ca_cert_file;} mqtt;
    struct cubee_livekit_config livekit;
    struct cubee_media_config media;
    const char *application_root;
    // 本地录像能力是否配置与实际运行开关分开处理。
    // 平台可以在已配置的设备上调整启用状态。
    bool has_recording;
    struct cubee_recording_options recording;
    struct cubee_mount_identity identity;
    // 只允许已列举的精确桶域名，空数组关闭抓图上传。
    unsigned host_count;
    const char *allowed_hosts[4];
    // 仅加载器持有 JSON 文档，调用方不依赖特定解析库。
    void *document;
};

// 一次加载只消费一个不超过 64 KiB 的 JSON 对象。
// 返回负 errno，不在错误信息中携带用户配置或鉴权材料。
int cubee_config_load(const char *path, struct cubee_config **out);
void cubee_config_free(struct cubee_config **config);
#endif
