// 采集服务独占 MPP，主控只通过私有 Unix socket 访问。
// 所有等待函数返回零或负 errno，硬件控制错误保留媒体服务的原始负码。
#ifndef CUBEE_CAPTURE_H
#define CUBEE_CAPTURE_H

#include "cubee_frame.h"
#include "cubee_zones.h"
#include "cubee_media_config.h"
#include <stdbool.h>

struct cubee_capture;
// 每类使用者最多一份租约；最后一份释放后同步回收媒体子进程。
// VERIFY 只验证首个可解码帧，不创建录像队列。
enum cubee_consumer { CUBEE_RECORDER = 1, CUBEE_VIEWER = 2, CUBEE_VERIFY = 4 };

// 视频序号在单次采集期间递增；时间为 UTC 微秒，帧内采集时钟单独保留。
// 溢出时等待新的恢复点，首个恢复帧携带被丢弃的边界。
struct cubee_capture_frame {
    struct cubee_frame frame;
    uint64_t sequence, overflow_sequence;
    int64_t observed_us, overflow_at_us;
};

// 诊断只记录统计与参数，不输出媒体内容。
struct cubee_media_probe {
    unsigned frames, keyframes, bytes;
    char codec[5], profile[7];
};

// 初始化不启动硬件。配置字符串须在释放之前保持有效。
// prepare 在首帧后执行，可以下发 OSD，不能递归申请租约。
int cubee_capture_new(struct cubee_capture **out, const struct cubee_media_config *cfg,
                      int (*prepare)(void *), void *context);
int cubee_capture_acquire(struct cubee_capture *, enum cubee_consumer);
// 同一身份重复释放不会影响其他租约。
// 最后一次释放同时检查子进程退出状态。
int cubee_capture_release(struct cubee_capture *, enum cubee_consumer);
bool cubee_capture_running(struct cubee_capture *);
int cubee_capture_free(struct cubee_capture **);

// 单个录像线程消费，成功时调用者 free((void *)out->frame.payload)。
// 音频 kind 为 9，视频为 H.264/H.265；超时返回 -ETIMEDOUT。
int cubee_capture_read(struct cubee_capture *, struct cubee_capture_frame *out, unsigned timeout_ms);
void cubee_capture_idr(struct cubee_capture *);
// 直播主码流使用独立队列，不会从录像队列取帧。
// 禁用后立即清空待发视频，重新启用时申请新关键帧。
int cubee_capture_primary(struct cubee_capture *, bool enabled);
int cubee_capture_view(struct cubee_capture *, struct cubee_capture_frame *out, unsigned timeout_ms);
// 只返回当前主路的元数据。
// 没有有效租约时不得借此接口发起采集。
int cubee_capture_format(struct cubee_capture *, struct cubee_frame *metadata);

// 当前观看槽是唯一写者。仅大尺寸副路需暂停检测，等待已提交的采样归还硬件。
// 未预留时的普通切档和重复释放不等待下一次采样。
// 解除后由检测线程根据最新策略重新装载，不触发无授权的检测。
int cubee_capture_hold_detection(struct cubee_capture *, bool hold);

// 写者停稳后装载完整快照。已有采集引用时只能热切换侦测选区。
// 首次租约由启动协议把同一份配置交给子进程。
int cubee_capture_zones(struct cubee_capture *, const struct cubee_zones *);

// 设备操作遵循 CCP1，遵守各自应答上限；截图返回调用者负责 free 的 JPEG。
int cubee_capture_control(struct cubee_capture *, unsigned op, const void *in, size_t len,
                          void *out, size_t capacity, size_t *written);
int cubee_capture_snapshot(struct cubee_capture *, uint64_t *pts, uint8_t **jpeg, size_t *size);
// 麦克风权限同时作用于本地录音和直播监听。恢复权限不自动打开任何输入。
int cubee_capture_microphone(struct cubee_capture *, bool enabled);
int cubee_capture_record_audio(struct cubee_capture *, bool enabled);

// 拉起真实采集服务读取 30 帧，验证第二个关键帧并释放资源。
int cubee_probe_media(const struct cubee_media_config *, struct cubee_media_probe *out);

#endif
