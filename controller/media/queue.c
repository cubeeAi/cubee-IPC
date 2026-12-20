// 录像线程和观看线程各自消费自己的队列，任何一路阻塞都不会暂停主码流。
#define _POSIX_C_SOURCE 200809L
#include "capture_internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

// pop 后 payload 归调用者，旧槽只保存不可访问的历史元数据。
// 队首按照保留槽位循环推进。
// 出队只调整计数，不移动整组描述符。
static struct cubee_capture_frame cubee_pop(struct cubee_queue *q)
{
    struct cubee_capture_frame fr = q->frames[q->head];
    q->head = (q->head+1)%120;
    q->count--;
    q->bytes -= fr.frame.payload_size;
    return fr;
}

// 关闭和丢帧共用回收路径，保留发生溢出的时间以便上层修正索引。
// 该函数可处理空队列。
// 每个未交付载荷只在这里释放一次。
void cubee_drain(struct cubee_queue *q)
{
    while (q->count) free((void *)cubee_pop(q).frame.payload);
    q->waiting=true;
}

// 视频的首帧和溢出后的第一帧必须是完整的 IDR。
// 记录溢出时刻，以便录像引擎区分断流和正常片段交接。
// 调用者必须持有数据锁。
// 视频使用两个不同的帧数预算，共享相同的字节上限。
static void cubee_enqueue(struct cubee_capture *c, struct cubee_queue *q,
                          const struct cubee_capture_frame *f, unsigned limit)
{
    // 输入帧标志已经由读取端验证。
    // 这里不再重复扫描 Annex B。
    bool key = f->frame.flags==CUBEE_FRAME_FLAG_KEYFRAME;
    if (!q->enabled || (q->waiting && !key)) return;
    // 按帧数和字节数分别限流。
    // 防止关键帧较大时仅按帧数控制造成内存峰值。
    if (q->count>=limit || q->bytes+f->frame.payload_size>2*1024*1024) {
        // 溢出点记录触发本次清空的帧。
        // 它不一定是稍后实际写入片段的恢复帧。
        q->at = f->observed_us;
        q->overflow = f->sequence;
        cubee_drain(q);
        cubee_capture_idr(c);
        // 触发清空的帧恰好是 IDR 时可以直接保留。
        // 普通帧只能等待下一次恢复。
        if (!key) return;
    }
    // 所有复制在已检查帧长后发生，操作完成前不发布尾部索引。
    uint8_t *data = malloc(f->frame.payload_size);
    // 不能在分配失败时把旧指针作为新数据交付。
    // 故障会由采集工作线程向上报告。
    if (!data) {
        c->failure = -ENOMEM;
        return;
    }
    // 所有槽位按实际数组容量循环。
    // 队列深度限制只决定是否接纳新帧。
    struct cubee_capture_frame *slot = &q->frames[(q->head+q->count)%120];
    *slot = *f;
    slot->frame.payload = memcpy(data,f->frame.payload,f->frame.payload_size);
    // 只把间隙标记交给第一帧。
    // 后续连续帧不能重复触发同一恢复逻辑。
    slot->overflow_at_us = q->at;
    slot->overflow_sequence = q->overflow;
    q->at = q->overflow = 0;
    q->bytes += f->frame.payload_size;
    q->count++;
    // AAC 以独立 ADTS 帧交付，不需要等待视频关键帧。
    // 原始 ADTS 内容由录像器再次核实。
    q->waiting=false;
}

// 由主读线程持有 lock 调用，两个消费者的丢帧策略相互独立。
// 直播队列最多保留二十四帧。
// 本地录像允许更长的写盘抖动。
// 通知时两个消费者已经获得一致的帧元数据。
void cubee_dispatch_locked(struct cubee_capture *c, const struct cubee_capture_frame *f)
{
    cubee_enqueue(c,&c->record,f,120);
    cubee_enqueue(c,&c->view,f,24);
    pthread_cond_broadcast(&c->changed);
}

// AAC 允许丢弃最老数据。录像按 PTS 判断间隙，不将丢音伪装成连续采样。
// 录音和视频可以独立断开。
// 没有活动录像租约时直接忽略音频，避免在无消费者时累积。
void cubee_capture_aac(struct cubee_capture *c, const struct cubee_frame *f)
{
    pthread_mutex_lock(&c->lock);
    struct cubee_queue *q = &c->aac;
    if (q->enabled && c->record.enabled) {
        // 十六帧 AAC 覆盖约一秒。
        // 只丢弃最老音频，不触发视频恢复。
        if (q->count>=16) free((void *)cubee_pop(q).frame.payload);
        struct cubee_capture_frame entry = {.frame=*f,.observed_us=cubee_clock_us(CLOCK_REALTIME)};
        q->waiting=false;
        cubee_enqueue(c,q,&entry,16);
        pthread_cond_broadcast(&c->changed);
    }
    pthread_mutex_unlock(&c->lock);
}

// 限时等待使用单调时钟。音视频共享唤醒，但不共享容量。
// 录音按采集时间与主流交织，不能将较新的 AAC 误送入旧 GOP。
// 返回零时由使用者释放帧。
// 订阅取消、故障和普通超时使用不同的错误码。
// 失败不修改输出参数。
static int cubee_dequeue(struct cubee_capture *c, bool recorder, struct cubee_capture_frame *out,
                         unsigned timeout_ms)
{
    if (!c || !out) return -EINVAL;
    struct timespec end = cubee_after_ms(timeout_ms);
    pthread_mutex_lock(&c->lock);
    struct cubee_queue *q = recorder ? &c->record : &c->view;
    int rc = 0;
    // 有界循环只在条件变量唤醒后重查状态。
    // 等待期限不会因其他消费者取得数据而重置。
    while (!rc && !c->failure && q->enabled) {
        // 相同采集时间优先交付声音。
        // 视频 GOP 结算时可以使用覆盖起点的音频。
        if (recorder && c->aac.count && (!q->count ||
            c->aac.frames[c->aac.head].frame.timestamp_us<=q->frames[q->head].frame.timestamp_us)) {
            q=&c->aac;
            break;
        }
        if (q->count) break;
        // 条件等待释放同一把锁。
        // 生产者无须等待消费线程完成本地磁盘写入。
        rc = -pthread_cond_timedwait(&c->changed,&c->lock,&end);
    }
    // 断流后不能继续交付积压数据。
    // 这样旧媒体世代不会越过故障恢复边界。
    if (c->failure) rc = c->failure;
    if (!q->enabled) rc = -EPIPE;
    if (!rc) *out = cubee_pop(q);
    pthread_mutex_unlock(&c->lock);
    return rc;
}

// 录像读取使用较长等待时间，超时不改变订阅。
int cubee_capture_read(struct cubee_capture *c, struct cubee_capture_frame *out, unsigned ms)
{
    return cubee_dequeue(c,true,out,ms);
}

// 观看用短超时轮询以便同线程及时处理信令。
int cubee_capture_view(struct cubee_capture *c, struct cubee_capture_frame *out, unsigned ms)
{
    return cubee_dequeue(c,false,out,ms);
}

// 只有当前观看租约可以订阅主流。切换前清空历史帧，恢复时重新等待 IDR。
// 调用由直播业务线程串行执行。
// 占用锁顺序与租约申请一致。
int cubee_capture_primary(struct cubee_capture *c, bool enabled)
{
    if (!c) return -EINVAL;
    pthread_mutex_lock(&c->operation);
    // 禁止未订阅者打开主流队列。
    // 避免纯录像场景白白保留直播副本。
    if (!(c->owners&CUBEE_VIEWER)) {
        pthread_mutex_unlock(&c->operation);
        return -EPERM;
    }
    pthread_mutex_lock(&c->lock);
    // 即使档位未变化，建轨结束后也会主动刷新。
    // 只有新鲜的恢复帧才能进入已启动的房间。
    cubee_drain(&c->view);
    c->view.enabled=enabled;
    if (enabled) cubee_capture_idr(c);
    pthread_cond_broadcast(&c->changed);
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_unlock(&c->operation);
    return 0;
}
