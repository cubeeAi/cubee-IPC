// 媒体 HAL 隔离设备 SDK 与本地帧传输服务。
// 一个后端独占同一采集、编码及播放通道。
// 错误使用显式非零返回值，预留能力返回未实现。
#ifndef CUBEE_MEDIA_H
#define CUBEE_MEDIA_H

#include "cubee_frame.h"

// cubee_media_options 借用调用者提供的配置与 socket 路径。
// 路径至少在 backend_open 调用期间保持有效。
struct cubee_media_options {
    // board_config_path 描述本板已确认的 sensor 与输出模式。
    const char *board_config_path;
    // socket_path 用于同机进程通信，不是公网监听地址。
    const char *socket_path;
};

// cubee_media_backend 将私有资源及生命周期操作交给上层。
// open 成功后，上层必须先 stop 再 destroy。
struct cubee_media_backend {
    // control 仅由属性服务线程调用；未实现返回 -ENOSYS。
    int (*control)(void *context,unsigned operation,const unsigned char *input,size_t length,
        unsigned char *output,size_t capacity,size_t *written);

    // context 由具体后端分配，只有 destroy 可以释放。
    void *context;
    // start 注册同步帧回调并启动采集；成功不等于首帧已到达。
    int (*start)(void *context, cubee_frame_callback on_frame, void *user);
    // play_opus 只接受标准 Opus 帧；未实现时明确失败。
    int (*play_opus)(void *context, const struct cubee_frame *frame);
    // request_keyframe 提交 IDR 请求，不应阻塞控制回调。
    int (*request_keyframe)(void *context);
    // stop 结束生产并等待回调退出，之后不再借用回调数据。
    void (*stop)(void *context);
    // destroy 逆序释放已获取资源，须兼容部分初始化失败。
    void (*destroy)(void *context);
};

/* Returns zero only after real resources have been acquired successfully. */
// cubee_media_backend_open 验证适配配置并取得真实硬件资源。
// 返回零后 backend 的操作表与 context 归调用方管理。
// 错误时不得返回一个看似可用的模拟设备。
int cubee_media_backend_open(const struct cubee_media_options *options,
                             struct cubee_media_backend *backend);

#endif
