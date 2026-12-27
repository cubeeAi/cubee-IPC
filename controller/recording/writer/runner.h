// 录制由一个写者和一个检测采集者协作，关闭时先等待检测退出再结束写者。
// 写者持有唯一目录锁，外部删除通过 store_mutex 与其串行。
#ifndef CUBEE_RUNNER_H
#define CUBEE_RUNNER_H
#include "mp4.h"
#include "report.h"
#include "cubee_capture.h"
#include <pthread.h>
#include <stdatomic.h>

#include "history.h"

// 检测命中与录像时间轴使用相同的单调 PTS，队列过载淘汰最早命中。
// 每条命中聚合同一观察中的所有已许可类别。
// 仅含新证据时才写入队列。
struct cubee_hit { uint64_t pts; unsigned mask; };
struct cubee_timeline {
    struct cubee_hit hits[32];
    // 仅首次确认排队，和用于延长事件窗口的重复命中分开。
    // 最多暂存四轮全类别命中，写者收到相应视频帧后立即取走。
    struct cubee_notice notices[16];
    unsigned waiting;
    // head 指向下一条未消费的命中。
    // seq 是本轮分析创建过的身份计数，不因事实被收走而回退。
    unsigned head, count, marks, seq;
    // 随机前缀隔离跨启动的检测身份。
    char prefix[17];
    // observed 保存最近一次有效采集时钟。
    // sealed 之前的迟到结果不能再写入已完成的媒体。
    uint64_t observed, sealed;
    // active 由类别编号寻址，零号保留。
    // mark 只收集已结束或瞬时发生的行为。
    struct cubee_mark mark[256], active[5];
};

// 跨物理文件的事件窗口。预录队列最多 120 个完整 GOP 和 4 MiB。
// 首次触发即落盘，尚未取得可用关键帧时也能保存检测事实。
struct cubee_window {
    struct cubee_gop *pre[120];
    // 总字节数包括音频载荷。
    // 淘汰时先扣减已登记的字节再释放内存。
    unsigned count, bytes;
    // floor 防止上个事件的媒体再次进入前录。
    // earliest 是当前命中允许使用的首个采集时刻。
    uint64_t floor, earliest, trigger, elapsed, last[4], deadline;
    struct cubee_index *facts;
    // 第一次真正写入 GOP 时置位，区别于仅有触发标记的窗口。
    bool started;
};

// 媒体队列由采集者持有，写者仅保存当前 GOP 和有限时长的 AAC。
// 检测工作线程不取得写锁，主循环只在提取事实时短暂使用 timeline_mutex。
struct cubee_recorder {
    struct cubee_recording_options opt;
    struct cubee_capture *capture;
    struct cubee_directory dir;
    // lock 的文件锁由写者独占。
    // fd 只在活动物理段存在时有效。
    int lock, fd, status;
    // 外部删除与写盘使用 store_mutex。
    // 控制请求和检测时间轴使用 timeline_mutex，不在其中执行文件 I/O。
    pthread_mutex_t store_mutex, timeline_mutex;
    pthread_t writer, detector;
    // 介质重试只停止检测工作者，整个任务的停止位由所有线程共享。
    atomic_bool stop, stop_detector;
    // leased 只在取得媒体引用后置位。
    // 错误清理不能误释放其他消费者持有的引用。
    bool detecting, event, leased;
    struct cubee_timeline timeline;
    // 属性线程提交候选策略后在条件变量上等待一次实际采集结果。
    // 版本号防止已超时的请求重新应用到更新后的分析策略。
    pthread_cond_t policy_ready;
    struct cubee_detection_settings candidate;
    uint64_t revision;
    bool pending;
    int policy_result;
    // 一次性就绪结果与首个故障均在时间轴锁下发布。
    // 工作线程后续介质重试不能覆盖配置事务应看到的首个结果。
    atomic_bool ready;
    int ready_result;
    struct cubee_window w;
    struct cubee_history *history;
    size_t size, cap;
    unsigned changes, retired;
    uint64_t retired_bytes;
    // quota 为卡容量比例与显式字节限额中的较小值。
    uint64_t quota, used;
    // 本轮检查点时间用于安排同步，不参与样本时钟映射。
    int64_t checkpoint;
    struct cubee_index *x;
    // 当前组只由写者改变。
    // 提交或转入预录队列后立即清空此指针。
    struct cubee_gop *g;
    uint8_t *init, *jpeg;
    unsigned init_len;
    size_t jpeg_size;
    // 截图请求独立于写盘，由写者负责接管或释放其一次性结果。
    uint64_t jpeg_pts, cover_epoch;
    unsigned cover_attempts;
    pthread_t snapshot;
    atomic_bool snapshot_done;
    bool snapshot_started;
    int snapshot_result;
    char cover_id[37];
    // anchor 与 utc 组成同一个校时锚点，跳变后重新建立映射。
    uint64_t anchor, previous, sequence;
    int64_t utc;
    unsigned duration;
    // AAC 样本时间间隔固定，队首可从队尾时间与槽数反推。
    struct cubee_sample audio[64];
    uint64_t audio_last;
    unsigned audio_n;
};

// 下列接口由持有写锁的工作线程调用，错误时停止写入，保留恢复证据。
int cubee_store_recover(struct cubee_recorder *);
int cubee_store_finish(struct cubee_recorder *, const char *reason);
int cubee_store_group(struct cubee_recorder *, const struct cubee_gop *);
int cubee_store_close_event(struct cubee_recorder *);
int cubee_store_trigger(struct cubee_recorder *, uint64_t pts, int64_t utc);
int cubee_store_history(struct cubee_recorder *, const struct cubee_history *);
int cubee_store_remember(struct cubee_recorder *, const struct cubee_index *);
int cubee_store_collect(struct cubee_recorder *, unsigned index);
// retire 为真时保留事件事实，由逻辑事件结束时统一释放。
int cubee_store_cleanup(struct cubee_directory *, const char *id, bool retire);
// 只登记已提交或已撤销的本地文件名，网络线程稍后自行重读状态。
void cubee_cover_touch(const struct cubee_directory *, const char *id);
int cubee_cover_schedule(struct cubee_recorder *, uint64_t start);
int cubee_cover_wait(struct cubee_recorder *, bool wait);
int cubee_store_cover(struct cubee_recorder *, const struct cubee_index *);
int cubee_retired_recover(struct cubee_recorder *);
int cubee_store_recover_trigger(struct cubee_recorder *);

// 检测采集线程拥有控制通道的分析租约，完成后无论成功与否都主动释放。
void *cubee_detector_run(void *);
// 输入为已完成区域和跨帧过滤的类别位图，来自同一有效观察。
void cubee_timeline_confirm(struct cubee_recorder *,uint64_t pts,unsigned mask);
void cubee_timeline_collect(struct cubee_recorder *, struct cubee_index *, bool seal);
// 一次只借用一帧数据。
// 失败后必须关闭本轮写者再重新恢复。
int cubee_engine_push(struct cubee_recorder *, const struct cubee_capture_frame *);
int cubee_engine_finish(struct cubee_recorder *, const char *);
void cubee_engine_clear(struct cubee_recorder *);
#endif
