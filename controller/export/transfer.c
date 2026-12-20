// 数据通道导出按浏览器实际落盘反馈控制发送速度，工作者只缓冲一个待发块。
// 每条流由唯一的读取者负责文件身份检查和关闭。
#include "export_internal.h"

// 读取者转交给当前会话后只能关闭一次。即使关闭失败也不能再次使用。
int cubee_export_release(struct cubee_export *x)
{
    if (x->opening) {
        // 正在检查的大索引可能尚未返回，先收回文件工作者再销毁共享状态。
        int err = pthread_join(x->opener,NULL);
        if (err) return -err;
        x->opening = false;
    }
    // 只要已经取得所有权，即使准备时限刚到也必须归还源。
    // 关闭失败不能结算为成功，即使正常 Trailer 已准备发送。
    struct cubee_export_reader *reader = x->reader;
    x->reader = NULL;
    return reader ? cubee_export_close(reader) : 0;
}

// 终态继续停留 15 秒，供浏览器接收最后事实或重投已经处理的请求。
// 到达交付期限后不再等待远端主动离开。
// 记录第一次终态，等待期可重放成功的 ACK，但不继续分配本地媒体资源。
// 授权截止时间始终优先于普通交付期限。
static void cubee_finish(struct cubee_export *x)
{
    x->terminal = true;
    x->deadline = cubee_export_time(CLOCK_MONOTONIC)+15000000;
}

// 离开文件状态后仍保留 streamId，失败通知可以定位到具体清单项。
// 如果源未打开，仍可能知道当前清单条目和预计流 ID，供 浏览器 定位错误。
// 停止读取者后才发送终态，以免设备报告失败之后还继续发送下一段。
// 持续运行的摄像头录制和检测不依赖这个房间。导出失败只释放本次读取者。
// 只有当前文件索引允许附在失败事实里，已结算项保持原结果。
int cubee_export_fail(struct cubee_export *x, const char *reason)
{
    int rc = cubee_export_release(x);
    cubee_finish(x);
    return cubee_export_event(x,rc ? "MEDIA_ERROR" : reason,0);
}

// 保存数量按文件计，正在传输的文件只按已写入比例贡献当前进度。
// 只有最终 saved 到达后才能报告 100%。进度只在整数百分比变化时发送。
int cubee_export_progress(struct cubee_export *x)
{
    // 用户尚无写入事实时保持准备状态，无需发布 0 或虚构第一个百分比。
    // 源文件尚未打开时当前比例为 0，已确认的段仍可贡献整段比例。
    if (!x->saved_count && !x->written) return 0;
    uint64_t size = x->size ? x->size : 1;
    // 在协议字节预算内用分子分母计算等权进度，避免浮点边界超前显示。
    // 当前已写满仍然最多为 99，只有下一个状态的完整保存确认可产生 100。
    // 迟到回授无法减少当前进度，重复百分比也不应增加会话上的消息压力。
    unsigned n = (unsigned)(100*(x->saved_count*size+x->written)/(x->count*size));
    if (n > 99) n = 99;
    if (!n) n = 1;
    if (n <= x->percent) return 0;
    x->percent = n;
    return cubee_export_event(x,NULL,n);
}

// 索引核验可能需要从卡读取多个成员。它不占用信令线程，也不访问房间。
// 共享的源和大小仅在 join 成功后由导出线程消费。
static void *cubee_open_file(void *ctx)
{
    struct cubee_export *x = ctx;
    // scope 只引用经过授权摘要核对的逻辑身份，文件路径由现有索引层解析。
    // 每段继承会话剩余预算，读取者在跨成员文件时复核卡卷与文件状态。
    // 回调不得接受任意目标路径。错误字符串只使用合同内枚举，可安全传给对端。
    const struct cubee_selection *v = &x->items[x->next-1];
    struct cubee_export_scope scope = {
        .id=v->id,.volume=x->volume,.start_us=v->start_us,.end_us=v->end_us,
        .revision=v->revision,.max_bytes=CUBEE_EXPORT_LIMIT-x->saved_bytes
    };
    // 删除、覆盖与卷变化统一用来源不可用收敛。遥测及回执无需包含真实路径。
    // 源读取者的目录描述符归当前流独占，直到关闭后才启动下一项。
    // open 可以读取索引，但这里只在已通过整份 manifest 验证后调用。
    x->open_rc = cubee_recording_export(&x->storage,&scope,&x->reader,&x->opened_size);
    atomic_store(&x->opened,true);
    return NULL;
}

// 从已经确认的恢复位置继续。条目序号从 1 开始，包含跳过的已保存条目。
int cubee_export_advance(struct cubee_export *x)
{
    // 从上次已完成位置继续寻找未保存项，一次有效保存只推进一个当前条目。
    // 已确认恢复项可能出现在列表任意位置。这里按原序跳过，不对清单重排。
    // 没有待发送项可能来自本次完整保存，亦可能来自所有文件已存在。
    // 两种情况下都在清单 ACK 或保存 ACK 之后宣布 100，不再创建任何读者。
    // 未活动的下一段不会被预读，全部项确认完成后直接等待 浏览器 退房。
    while (x->next < x->count && x->items[x->next].saved) ++x->next;
    if (x->next == x->count) {
        cubee_finish(x);
        return cubee_export_event(x,NULL,100);
    }
    ++x->next;
    // 源文件需要的输入现在已经不可变，创建快照交给唯一文件工作者。
    // SDK 流 ID 绑定会话与条目，浏览器 必须用同一个值关联后续 credit 和 saved。
    // 尚有未保存项却已用完总预算时明确失败，不能用零字节头假装文件已导出。
    // 保留本段标识供失败事件关联，但并不启动工作者或打开文件。
    int n = snprintf(x->stream,sizeof(x->stream),"%s:%u",x->session,x->next);
    if (n <= 0 || (size_t)n >= sizeof(x->stream)) return -EINVAL;
    if (x->saved_bytes >= CUBEE_EXPORT_LIMIT) return cubee_export_fail(x,"TOO_LARGE");
    // 切换文件时不可继承前一项的流控额度、序号或者保存确认状态。
    x->size = x->sent = x->written = x->index = 0;
    x->trailer = false;
    x->deadline = cubee_export_time(CLOCK_MONOTONIC)+30000000;
    atomic_init(&x->opened,false);
    int rc = pthread_create(&x->opener,NULL,cubee_open_file,x);
    if (rc) return cubee_export_fail(x,"MEDIA_ERROR");
    x->opening = true;
    return cubee_export_progress(x);
}

// 首包必须声明读取者实际返回的总长度；清单额度已扣除之前确认的大小。
static int cubee_open_ready(struct cubee_export *x)
{
    if (!atomic_load(&x->opened)) return 0;
    int rc = pthread_join(x->opener,NULL);
    if (rc) return -rc;
    x->opening = false;
    // 读取者返回的容量超限与源文件不可用分别报告。
    // 其他设备错误只公开通用原因。
    if (x->open_rc) return cubee_export_fail(x,x->open_rc == -EFBIG ? "TOO_LARGE" :
                                           x->open_rc == -ENOENT ? "SOURCE_UNAVAILABLE" : "MEDIA_ERROR");
    if (!x->reader) return cubee_export_fail(x,"INTERNAL_ERROR");
    if (!x->opened_size || x->opened_size > CUBEE_EXPORT_LIMIT-x->saved_bytes)
        return cubee_export_fail(x,"TOO_LARGE");
    // 设备以源文件实际大小确认预算，浏览器 给出的窗口不是授权字节预算。
    // 单段的实际 MP4 字节数受清单剩余额度约束，包含事件跨物理文件后的输出。
    x->size = x->opened_size;
    if (cubee_stream_header(x)) return cubee_export_fail(x,"MEDIA_ERROR");
    x->deadline = cubee_export_time(CLOCK_MONOTONIC)+18000000;
    return 0;
}

// 读取者可能恰好停在一个物理媒体片段的末尾。
// 多次读取只填充当前有额度的块，不能把提前 EOF 当作传输完成。
static int cubee_send_chunk(struct cubee_export *x, size_t n)
{
    size_t offset = 0;
    while (offset < n) {
        if (atomic_load(&x->stop)) return -ECANCELED;
        // 精确长度是开流前的事实，读取不足或超限都不能按正常 EOF 结算。
        // 仅在读取错误时再次复核源身份，用来源不可用区分当前卷或文件的变化。
        ssize_t got = cubee_export_read(x->reader,x->data+offset,n-offset);
        if (got <= 0 || (size_t)got > n-offset)
            return cubee_export_fail(x,cubee_export_check(x->reader) ? "SOURCE_UNAVAILABLE" : "MEDIA_ERROR");
        offset += (size_t)got;
    }
    // 介质读操作可能跨越本次会话的授权截止。
    // 超时后不能继续向接收端交付这一块。
    int64_t now = cubee_export_time(CLOCK_REALTIME);
    if (now <= 0 || now >= x->active_us || atomic_load(&x->stop)) return -ECANCELED;
    if (cubee_stream_chunk(x,n)) return cubee_export_fail(x,"MEDIA_ERROR");
    x->sent += n;
    ++x->index;
    x->deadline = cubee_export_time(CLOCK_MONOTONIC)+18000000;
    return 0;
}

// 每轮最多发送一个 12 KiB 的可靠包。额度耗尽时返回房间循环处理信用或取消。
// 末包后再次确认文件身份，避免把已替换的录像错误报告为成功。
int cubee_export_step(struct cubee_export *x)
{
    if (x->opening) return cubee_open_ready(x);
    if (x->trailer || x->terminal) return 0;
    if (x->sent < x->size) {
        uint64_t available = x->written+x->window-x->sent;
        if (!available) return 0;
        if (available > CUBEE_EXPORT_CHUNK) available = CUBEE_EXPORT_CHUNK;
        if (available > x->size-x->sent) available = x->size-x->sent;
        return cubee_send_chunk(x,(size_t)available);
    }
    // 全部媒体已提交也可能被循环覆盖。结束流之前对冻结的源做最后复核。
    // 如果复核失败，控制通道报告实际错误，浏览器不会收到正常的 Trailer。
    if (cubee_export_check(x->reader)) return cubee_export_fail(x,"SOURCE_UNAVAILABLE");
    if (cubee_stream_trailer(x) || cubee_export_release(x)) return cubee_export_fail(x,"MEDIA_ERROR");
    // 同一线程在关闭读取者之后才处理 saved，提前到达的数据由有界房间队列保存。
    // 最后一批写入和浏览器本地完成各可能占用一个 30 秒空闲窗口，保存请求另有 5 秒预算。
    // 从正常结束并归还文件后起算，仍受整个会话有效期约束。
    x->trailer = true;
    x->deadline = cubee_export_time(CLOCK_MONOTONIC)+65000000;
    return 0;
}
