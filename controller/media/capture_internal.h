// 采集线程、音频复用与设备控制共享的私有状态。
#ifndef CUBEE_CAPTURE_INTERNAL_H
#define CUBEE_CAPTURE_INTERNAL_H

#include "cubee_capture.h"
#include "cubee_video.h"
#include <pthread.h>
#include <stdatomic.h>

// 视频按最大 30fps 限制四秒；AAC 队列独立计数。
// 直播仅使用前 24 个槽，所有队列按实际长度分配载荷。
// 队列只申请描述符。
// 实际载荷按需复制并计入 bytes。
struct cubee_queue {
    struct cubee_capture_frame frames[120];
    size_t bytes;
    // 采用固定长度循环队列。
    // 空队列不保留载荷所有权。
    unsigned head, count;
    uint64_t overflow;
    int64_t at;
    // enabled 决定是否存在订阅。
    // waiting 只在视频方向阻止无恢复参数的增量帧。
    bool enabled, waiting;
};

struct cubee_sound;
// 该对象只对应一个板型和一个媒体子进程。
// 多个业务通过租约共享它。
struct cubee_capture {
    struct cubee_media_config cfg;
    // operation 串行化策略替换和第一份租约，创建线程读取期间不会修改。
    struct cubee_zones zones;
    int (*prepare)(void *);
    void *context;
    // operation 串行处理租约和子进程，线程不会反向申请。
    // 数据锁仅保护媒体格式、故障状态和队列操作。
    pthread_mutex_t operation, lock;
    pthread_cond_t changed;
    int pid, fd, failure;
    // 消费者位图由 operation 独占。
    // 申请成功后方可置位。
    unsigned owners;
    // worker 表示读线程需要 join。
    // ready 表示首帧已通过检查。
    // 两者不能相互替代。
    bool worker, ready;
    // 读线程不获取操作锁。
    // 原子位用于通知停止及合并关键帧请求。
    atomic_bool stop, idr;
    pthread_t reader;
    // 仅缓存协商元数据。
    // payload 和 payload_size 始终为空。
    struct cubee_frame format;
    struct cubee_video_info video;
    struct cubee_queue record, view, aac;
    // 声音命令与视频读线程独立。只允许持有声音锁时替换端点。
    pthread_mutex_t sound_lock;
    // 只有检测请求与副路预留共享这把锁，不能占用视频数据锁等待 SDK。
    // detection_held 只阻止启动检测，录像和截图仍可访问同一媒体服务。
    pthread_mutex_t detection_lock;
    // 在等待当前硬件调用退出前就要挡住下一次采样，避免连续取帧饿死切档线程。
    atomic_bool detection_held;
    struct cubee_sound *sound;
    // 本机总权限独立于端点存活状态。
    // 重新打开声音端点后仍须遵守。
    bool allowed;
};

// 辅助函数使用单调时间，不受设备对时影响。
int64_t cubee_clock_us(clockid_t clock);
struct timespec cubee_after_ms(unsigned ms);
int cubee_local_connect(const char *path, const char *suffix);
int cubee_local_io(int fd, void *buffer, size_t bytes, bool send_data, int64_t deadline);

// 清空队列必须持有数据锁，AAC 投递则由函数内部加锁。
void cubee_dispatch_locked(struct cubee_capture *, const struct cubee_capture_frame *);
void cubee_drain(struct cubee_queue *);
void cubee_capture_aac(struct cubee_capture *, const struct cubee_frame *);
void cubee_sound_close(struct cubee_capture *);

// 所有线协议字段按小端逐字节组装，避免 ARM 未对齐访问。
static inline uint32_t cubee_get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}

static inline void cubee_put32(uint8_t *p, uint32_t v)
{
    for (unsigned i=0; i<4; ++i) p[i] = (uint8_t)(v >> (8*i));
}
#endif
