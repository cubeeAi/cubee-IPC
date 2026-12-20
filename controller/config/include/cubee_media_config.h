// 媒体进程与 RTC 的启动参数分别传递。
// 两者借用配置快照，工作线程退出后主控才能释放快照。
#ifndef CUBEE_MEDIA_CONFIG_H
#define CUBEE_MEDIA_CONFIG_H
#include <stdint.h>

// 只有设备媒体进程拥有硬件通道，主控通过本机套接字传递请求。
struct cubee_media_config {
    // 未配置可执行路径时禁止隐式启动采集。
    const char *executable, *board_config, *socket_path;
    // 限定每个输入消息的最大分配量。
    uint32_t max_payload_bytes;
};

// 设备凭据仅保存环境变量名，入房时才取得临时授权。
// 自定义 CA 路径不改变 TLS 主机名检查。
struct cubee_livekit_config {
    const char *url, *token_env, *talker_identity, *ca_cert_file;
};
#endif
