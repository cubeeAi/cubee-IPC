// 常驻控制会话。所有 MQTT 调用均在主线程串行执行，后台作业不持有连接。
#include "session.h"
#include "ota/ota.h"
#include "config_probe.h"
#include "cubee_reports.h"
#include "cubee_rtc.h"
#include <poll.h>
#include <sys/random.h>

// 仅信号处理器写入该标志，工作线程退出由各自的取消接口协调。
volatile sig_atomic_t cubee_stop;

// 随机退避独立于系统实时时钟，不用设备号派生恒定启动顺序。
// 只生成毫秒级调度偏移，平台操作身份另用完整随机数。
int cubee_jitter(unsigned min, unsigned max, unsigned *out)
{
    // 先验证闭区间，避免计算区间长度时发生无符号回绕。
    if (min > max || max==UINT32_MAX) return -EINVAL;
    uint32_t n, span = max-min+1;
    // 直接取模会让一部分余数有额外的命中机会。
    // 跳过不足整倍数的前缀，确保各设备均匀散开。
    do {
        ssize_t got;
        // 信号中断并未取得有效随机字节，允许重新读取。
        do got = getrandom(&n,sizeof(n),0); while (got<0 && errno==EINTR);
        // 短读不使用栈上剩余内容。
        if (got != sizeof(n)) return -EIO;
    } while (n < (uint32_t)(-span)%span);
    // 加回下界后仍在调用者指定的毫秒范围内。
    *out = min + n%span;
    return 0;
}

// 退出信号只设置标志位，不能在信号处理器内调用 TLS、日志或媒体函数。
static void cubee_signal_stop(int sig)
{
    (void)sig;
    // 正常清理留给会话循环，让它有机会保存未完成的工作。
    cubee_stop = 1;
}

// 可靠消息完成后再释放原包。不同业务即使发布在同一主题也不共用队头。
static int cubee_confirm(struct cubee_runtime *r, const struct cubee_message *m)
{
    int rc = 0;
    // 发包时随 MQTT 包编号登记了业务来源。
    // 重连不会沿用上一个客户端的在途编号。
    switch (cubee_mqtt_receipt(r->client)) {
    // 操作回执和维护进度分别有自己的持久队头。
    case CUBEE_REPLY: rc = cubee_journal_confirm(r->journal,m); break;
    case CUBEE_MAINTENANCE: rc = cubee_maintenance_confirm(r->jobs,m); break;
    // 重放接单回执只结束本次发送，不能替当前执行阶段推进状态。
    case CUBEE_OTA: rc=cubee_ota_confirm(r); break;
    case CUBEE_OTA_REPLAY: break;
    // 录像上报按当前活动任务确认，不能误清设备版本。
    case CUBEE_ALERT: cubee_alerts_confirm(r->reports); break;
    case CUBEE_REPORT: cubee_reports_confirm(r->reports); break;
    // 版本信息在确认前保留原始序列化结果，不能跨重试更新时间戳。
    case CUBEE_VERSION: free(r->version); r->version = NULL; break;
    case CUBEE_CAPABILITY: free(r->capability); r->capability = NULL; break;
    // 没有专用标记的配置请求仍归查询上下文处理。
    default: return cubee_query_event(r->client,&r->query,m,r->cfg->device_id);
    }
    // 确认已抵达但本地状态提交失败，继续重连会误判进度。
    if (rc) r->fatal = true;
    return rc;
}

// 业务响应可能先于 PUBACK 到达。只按 reqId 匹配并独立更新业务状态。
// 无效 getConfig 不改变已生效的周期，也不延长本次操作的三次尝试。
static int cubee_receive_event(struct cubee_runtime *r,const struct cubee_message *m)
{
    // 解析器只为下行发布保留需要应答的包编号。
    if (!m->packet) return cubee_confirm(r,m);
    // 命令拥有单独的落盘和业务拒绝流程。
    if (m->topic==CUBEE_COMMAND) return cubee_dispatch_command(r,m);
    // 上传授权与配置响应可共用下行主题。
    // 各业务只接收与自己请求身份匹配的消息。
    cubee_reports_response(r->reports,m);
    int rc = cubee_query_event(r->client,&r->query,m,r->cfg->device_id);
    // 当前操作尚未完成时才采纳新周期，避免重复响应改变调度。
    if (r->query.interval && r->attempts) {
        r->interval = r->query.interval;
        r->attempts = 0;
        r->retry = INT64_MAX;
    }
    // 平台字段错误已在查询模块确认接收。
    // 网络故障则向上传递，交由外层关闭连接。
    return rc == -EPROTO || rc == -EACCES || rc == -ERANGE ? 0 : rc;
}

// 每条新连接重新订阅和请求配置。未完成请求使用原 ts 和 reqId。
// 一次业务超时不会把仍可用的录像和观看服务强制下线。
static int cubee_session(struct cubee_runtime *r)
{
    unsigned delay;
    // 首次完整上报随机推迟，控制接单不受此时间限制。
    int rc = cubee_jitter(0,60000,&delay);
    if (rc) return rc;
    int64_t now = cubee_monotonic_ms();
    // 以当前 MQTT 本地地址定位实际出口网卡，重拨时重新选择。
    r->network = cubee_network_open(cubee_mqtt_local(r->client));
    // 每个连接独立安排首次完整遥测。
    // 待确认的 OTA 阶段需要在新连接重发。
    if (r->ota) r->ota->sending=false;
    r->first = true;
    r->sent_version = r->sent_capability = false;
    // 传输计数在连接结束后失效。
    // 跨连接保留的是业务请求正文和已尝试次数。
    r->query.pending = 0;
    r->query.interval = 0;
    r->query.confirmed = false;
    // 已完成或已耗尽预算时再生成新的业务身份。
    if (!r->attempts || r->attempts>=3) {
        r->attempts = 0;
        rc = cubee_query_new(&r->query);
        if (rc) return rc;
    }
    // 先安排查询，再等待随机全量时刻。
    r->retry = now;
    r->full = now+delay;
    r->sample = 0;
    // 仅在具备存储维护功能时启动录像事件上报。
    // 上传线程的生存期不超过本次连接。
    if (r->jobs && (rc=cubee_reports_open(&r->reports,r->cfg,r->jobs,cubee_settings_alerts(r->settings)))) return rc;
    while (!cubee_stop) {
        // 同一轮所有截止时间共用一次单调时钟采样。
        now = cubee_monotonic_ms();
        if (now<0) return -EIO;
        // 先收集工作线程结果，避免状态上报抢走可靠回执的发送位置。
        rc = cubee_ota_poll(r);
        if (rc) return rc;
        rc = cubee_dispatch_poll(r);
        if (rc) return rc;
        // 控制回执优先，实时消息先于普通遥测及历史录像发送。
        rc = cubee_alerts_poll(r->reports,r->client,CUBEE_ALERT);
        if (rc) return rc;
        // 发送窗口满时等待 PUBACK，不消耗业务重试额度。
        if (now >= r->retry && cubee_mqtt_room(r->client)) {
            if (r->attempts >= 3) {
                // 到达预算后禁用本连接的主动查询。
                // 下次建立连接允许再次取得最新配置。
                r->retry = INT64_MAX;
                r->attempts = 0;
                fprintf(stderr,"getConfig timeout, keeping current interval\n");
            } else {
                ++r->attempts;
                // 三轮重发必须使用完全相同的请求内容。
                rc = cubee_mqtt_publish(r->client,CUBEE_REQUEST,r->query.data,strlen(r->query.data),1);
                if (rc) return rc;
                // 等待业务响应的期限与传输确认分开计算。
                r->retry = now+5000;
            }
        }
        // 广播变化只触发一次采样，未发生变化时保持原有周期。
        rc = cubee_telemetry(r,now,cubee_network_changed(r->network));
        if (rc) return rc;
        // 上传进度只借用主线程的客户端，不从工作线程进入 MQTT。
        rc = cubee_reports_poll(r->reports,r->client,CUBEE_REPORT);
        if (rc) return rc;
        struct cubee_message m;
        // 观看和异步操作进行中缩短轮询时间。
        // 空闲时放宽等待，避免持续占用单核处理器。
        int wait = r->view || r->transfer || cubee_settings_busy(r->settings) ? 40 : 200;
        rc = cubee_mqtt_read(r->client,&m,wait);
        // 短等待到期只是下一轮调度点，连接保活由传输层管理。
        if (rc == -ETIMEDOUT) continue;
        if (!rc) rc = cubee_receive_event(r,&m);
        if (rc) return rc;
    }
    return 0;
}

// 重连抖动从一至两秒开始，最高两分钟。稳定连接后恢复初始窗口。
// 使用单调时间限制等待，SIGTERM 立即打断长退避。
static int cubee_delay(unsigned min, unsigned max)
{
    unsigned delay;
    int rc = cubee_jitter(min,max,&delay);
    if (rc) return rc;
    // 使用绝对截止时间，重试不会延长本轮等待。
    int64_t end = cubee_monotonic_ms()+delay;
    while (!cubee_stop) {
        // 每次中断后只等待剩余时间，终止标志在循环顶部生效。
        int64_t left = end-cubee_monotonic_ms();
        if (left <= 0) break;
        // 无文件描述符的等待仍可被进程信号唤醒。
        if (poll(NULL,0,(int)left)<0 && errno!=EINTR) return -errno;
    }
    return 0;
}

// 已安装版本与启动记录必须在首次联网前通过实际报文尺寸检查。
// 纯 MQTT 设备不创建媒体服务或修改系统时区。
static int cubee_run_loop(struct cubee_runtime *r)
{
    const struct cubee_config *c = r->cfg;
    // 库存信息来自安装清单，构建版本不能代替实装版本。
    int rc = cubee_inventory_load(c->installed_inventory_file,&r->inventory);
    if (!rc) rc=cubee_ota_open(r);
    // MAIN 的每次真实启动向内核申请一个 UUID，进程内重连始终复用。
    // 不能用整机 boot_id 代替，否则回滚恢复同一版本时平台会去重该快照。
    if (!rc) rc = cubee_boot_read("/proc/sys/kernel/random/uuid","/sys/class/watchdog",&r->boot);
    char *sample = NULL;
    // 试编码检查组合后的载荷，避免上线后才发现上报超过限制。
    if (!rc) rc = cubee_inventory_report(r->inventory,&r->boot,time(NULL),&sample);
    free(sample);
    if (!rc) rc = cubee_broker_config(c,&r->broker);
    if (rc) return rc;
    // 摄像头状态涉及隐私，恢复日志必须先于打开媒体服务。
    if (*c->media.executable) {
        rc = cubee_journal_open(&r->journal,c->control_state_file);
        // 清算上一次被中断的任务，不自动重复其硬件操作。
        if (!rc) rc = cubee_journal_recover(r->journal);
        if (!rc) rc = cubee_settings_open(&r->settings,c,r->journal,"/etc/localtime");
        if (rc) return rc;
        // 允许使用相机时，媒体探测失败的候选应用不能提交为已确认。
        // 隐私关闭时遵循已保存的用户选择，不额外打开硬件。
        if (r->ota && r->ota->state.stage==CUBEE_TRIAL &&
            cubee_camera_allowed(r->journal) && !cubee_settings_enabled(r->settings)) return -EIO;
        // 维护对象借自设置模块，在录像关闭后一起释放。
        r->jobs = cubee_settings_jobs(r->settings);
    }
    // 默认周期只覆盖平台尚未提供有效值的时间段。
    r->interval = 60;
    unsigned attempt = 0;
    // 冷启动抖动安排在本地录像初始化之后，离线也能继续采集。
    rc = cubee_ota_busy(r) ? cubee_delay(3000,5000) : cubee_delay(0,30000);
    while (!rc && !cubee_stop) {
        // 过期可靠上报不能通过重写时间戳伪装为新消息。
        if ((r->version || r->capability) && time(NULL)-r->queued>86400) return -ESTALE;
        int failed = cubee_mqtt_open(&r->client,&r->broker);
        // 退避恢复只计入连接建立后的稳定时长。
        int64_t connected = cubee_monotonic_ms();
        if (!failed) failed = cubee_session(r);
        // 先停止接收，再回收持有本轮地址和连接状态的对象。
        cubee_mqtt_close(&r->client);
        cubee_reports_close(&r->reports);
        cubee_network_close(&r->network);
        // 不能沿用上一连接的差量基准，新订阅需要独立的完整状态。
        yyjson_doc_free(r->previous);
        r->previous = NULL;
        // 释放授权房间时保留仍在工作的本地录像器。
        rc = cubee_dispatch_stop(r);
        if (rc || cubee_stop) break;
        // 本地致命错误和凭据错误需要运维介入，不能无限空转。
        if (r->fatal || failed==-EACCES || failed==-EINVAL || failed==-ENOMEM) return failed;
        if (cubee_monotonic_ms()-connected >= 120000) attempt = 0;
        // 先限制指数再移位，持续离线也不会溢出。
        unsigned window = attempt>=6 ? 120000 : (2000u<<attempt++);
        // 只打印错误码，不向日志传递含签名的连接配置。
        fprintf(stderr,"MQTT reconnect (%d)\n",failed);
        rc = cubee_delay(window/2,window);
    }
    return rc;
}

// 显式配对全局网络初始化与释放。释放顺序保证最后一个上传和房间已退出。
int cubee_control_run(const struct cubee_config *cfg)
{
    // 信号安装先于创建网络线程，避免退出时跳过资源回收。
    struct sigaction act = {.sa_handler=cubee_signal_stop};
    sigemptyset(&act.sa_mask);
    if (sigaction(SIGTERM,&act,NULL) || sigaction(SIGINT,&act,NULL) ||
        signal(SIGPIPE,SIG_IGN)==SIG_ERR) return -errno;
    // 运行上下文包含有界的拒绝缓存，单独在堆上分配。
    struct cubee_runtime *r = calloc(1,sizeof(*r));
    if (!r) return -ENOMEM;
    r->cfg = cfg;
    // MQTT 与媒体共享进程级网络依赖，最后一名使用者退出后才能关闭。
    int rc = cubee_rtc_init();
    if (!rc) {
        rc = cubee_run_loop(r);
        cubee_ota_close(r);
        // 设置模块停止录像和后台维护，期间仍可访问命令日志。
        int stopped = cubee_settings_close(&r->settings);
        // 优先返回最早的错误，正常退出仍报告清理失败。
        if (!rc) rc = stopped;
        cubee_journal_close(&r->journal);
        cubee_inventory_free(&r->inventory);
        // 未收到确认的版本包不再由下一次进程启动复用。
        free(r->version);
        free(r->capability);
        // 网络库关闭错误同样需要由服务监督器观察。
        stopped = cubee_rtc_shutdown();
        if (!rc) rc = stopped;
    }
    free(r);
    return rc;
}
