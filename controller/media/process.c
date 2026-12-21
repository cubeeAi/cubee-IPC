// 媒体进程仅由租约管理者启动和回收，任何故障都要求原有消费者先退出。
#define _GNU_SOURCE
#include "capture_internal.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// 多个消费者同时请求时合并为一次写入。
// 请求由采集线程发送，不从网络回调写套接字。
// 请求是电平触发的。
// 未启动时的重复请求也只占一个原子位。
// 每次启动还会主动补发一次。
void cubee_capture_idr(struct cubee_capture *c)
{
    if (c) atomic_store(&c->idr,true);
}

// 校验主码流固定分辨率、时钟和恢复参数，格式变化要求重启采集。
// 只有完整关键帧到达后才向等待租约的线程报告就绪。
// 主路只接受板型已经支持的两种采集尺寸。
// 副路允许的档位在独立端点核对。
// 短于一秒的可变帧时长不代表编码重配。
static int cubee_frame_ready(struct cubee_capture *c, struct cubee_capture_frame *f)
{
    struct cubee_frame *v = &f->frame;
    struct cubee_video_info info;
    if (!((v->width==1280 && v->height==720) || (v->width==2560 && v->height==1440)) ||
        v->duration_us>1000000 || cubee_inspect_video(v,&info)) return -EPROTO;
    // 墙钟只供录像索引使用。
    // 不能用墙钟回拨判断采集时间是否倒退。
    f->observed_us = cubee_clock_us(CLOCK_REALTIME);
    if (f->observed_us<0) return -EIO;
    pthread_mutex_lock(&c->lock);
    // 首个 P 帧没有独立恢复条件，不能用来声明相机正常。
    // SPS 中的 profile 随首个 IDR 一起锁定。
    if (!c->ready && v->flags) {
        c->format = *v;
        // 保留元数据即可。
        // 读线程下一次接收会覆盖旧帧。
        c->format.payload=NULL;
        c->format.payload_size=0;
        c->video=info;
        c->ready=true;
    }
    if (c->ready) {
        // 同一路的编码和分辨率是文件和 RTP 协商的共同前提。
        // 格式变更后原有解码参数失效。
        // 终止采集可以阻止后续帧混入旧轨道。
        if (c->format.width!=v->width || c->format.height!=v->height || c->format.kind!=v->kind)
            c->failure=-EPROTO;
        else cubee_dispatch_locked(c,f);
    }
    // 入队也可能因为内存不足而失败。
    // 统一沿采集错误路径通知消费者。
    int rc = c->failure;
    pthread_mutex_unlock(&c->lock);
    return rc;
}

// 所有读操作使用同一块临时 AU 缓冲。消费者只能得到独立副本。
// 写入预算 200ms，读超时两秒。断流必须终止当前采集世代。
// 连接只由一个读取者推进。
// 控制线程可以 shutdown 唤醒读者。
// 描述符本身要等 join 后才能释放。
static void *cubee_reader(void *context)
{
    struct cubee_capture *c=context;
    // 主路 IDR 控制使用空载荷 CIPC 帧。
    // 版本和操作类型以外的字节必须保持零值。
    uint8_t request[32]={'C','I','P','C',1,CUBEE_FRAME_REQUEST_KEYFRAME};
    // 配置可以进一步收紧读取限制。
    // 实时队列不能因为通用协议允许较大的载荷而突破主流上限。
    size_t cap = c->cfg.max_payload_bytes;
    if (!cap || cap>CUBEE_VIDEO_LIMIT) cap=CUBEE_VIDEO_LIMIT;
    uint8_t *data=malloc(cap);
    int rc = data ? 0 : -ENOMEM;
    // 所有消费者共用同一请求节流期限。
    // 每次成功发送后至少间隔四分之一秒。
    int64_t next=0;
    struct cubee_capture_frame f={0};
    while (!rc && !atomic_load(&c->stop)) {
        int64_t now = cubee_clock_us(CLOCK_MONOTONIC);
        // 只有到达发送窗口才清除请求标志。
        // 并发到来的下一次请求会保留给后续帧。
        if (now>=next && atomic_exchange(&c->idr,false)) {
            rc = cubee_local_io(c->fd,request,sizeof(request),true,now+200000);
            if (rc) break;
            next=now+250000;
        }
        // 保留上一帧的采集时间用于连续性检查。
        // 驱动重新置零时不能将两个时钟世代拼接。
        uint64_t last=f.frame.timestamp_us;
        struct timespec end = cubee_after_ms(2000);
        rc = cubee_read_video(c->fd,&end,data,cap,&f.frame);
        if (!rc && f.frame.timestamp_us<=last) rc=-EPROTO;
        // 序号以读取顺序为准。
        // 订阅之间的丢弃不会改变其他消费者看到的序号。
        f.sequence++;
        if (!rc) rc=cubee_frame_ready(c,&f);
    }
    // 临时载荷不会随主路剩余队列一起存活。
    // 队列已复制所有交付成功的数据。
    free(data);
    pthread_mutex_lock(&c->lock);
    c->ready=false;
    // 主动停机导致的 EOF 属于正常回收。
    // 只有未收到停机指令的失败才能影响下一次读取结果。
    if (rc && !atomic_load(&c->stop)) c->failure=rc;
    pthread_cond_broadcast(&c->changed);
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

// 非首个使用者只检查已运行的进程，避免重复初始化板上媒体资源。
// 该值仅反映当前就绪状态。
// 具体操作仍须处理检查后发生的意外断流。
bool cubee_capture_running(struct cubee_capture *c)
{
    if (!c) return false;
    pthread_mutex_lock(&c->lock);
    bool ready=c->ready && !c->failure;
    pthread_mutex_unlock(&c->lock);
    return ready;
}

// 仅返回媒体头部信息，调用者不能取得读线程的临时帧指针。
// 元数据按值交付。
// 调用者需持有有效租约，以免在切换世代后继续使用旧尺寸。
int cubee_capture_format(struct cubee_capture *c, struct cubee_frame *metadata)
{
    if (!metadata || !cubee_capture_running(c)) return -ENODEV;
    pthread_mutex_lock(&c->lock);
    *metadata=c->format;
    pthread_mutex_unlock(&c->lock);
    return 0;
}

// 只创建父目录，不清理同名端点。已有端点可能属于其他采集进程。
// 路径在构造时已经限制为 100 字节。
// 为媒体服务创建的目录只允许设备账户访问。
static int cubee_prepare_path(const char *path)
{
    char dir[101];
    strcpy(dir,path);
    // 逐层创建父目录，不能把最终 socket 名创建成目录。
    // 已有路径由后续系统调用确认能否通过。
    for (char *p=dir+1; *p; ++p) {
        if (*p!='/') continue;
        *p=0;
        if (mkdir(dir,0700) && errno!=EEXIST) return -errno;
        *p='/';
    }
    struct stat st;
    // lstat 不跟随最终路径的符号链接。
    // 断开的链接也视为冲突。
    // 检查权限不足时禁止继续启动。
    if (!lstat(path,&st)) return -EEXIST;
    return errno==ENOENT ? 0 : -errno;
}

// 仅对本次创建的子进程发信号，等待其主动释放硬件。
// 超过五秒后强制回收，并保留超时结果，不能视作正常停机。
// 调用者已持有 operation。
// 关声音先于子进程退出。
// 避免等待硬件回执时相应的服务已被信号终止。
static int cubee_stop_child(struct cubee_capture *c)
{
    cubee_sound_close(c);
    // 提前标记主动退出。
    // 采集线程收到断流时可以区分故障与外部停止请求。
    atomic_store(&c->stop,true);
    int rc=0;
    // 首个关键帧就绪后，启动线程不再更新 PID 和描述符。
    // 若启动尚未完成，先通过 stop 取消连接重试，等待所有者交还字段。
    pthread_mutex_lock(&c->lock);
    bool ready=c->ready;
    pthread_mutex_unlock(&c->lock);
    // 关闭套接字唤醒取帧线程。创建者退出时 Linux 会向媒体进程送出一次 SIGTERM。
    // 这里不能重复发信号，否则第二次可能打断子进程已开始的退出清理。
    if (ready && c->fd>=0 && shutdown(c->fd,SHUT_RDWR) && errno!=ENOTCONN) rc=-errno;
    // 即使子进程已经退出也可能存在正在处理最后一帧的线程。
    // 必须等待它停止访问锁和缓冲区。
    if (c->worker) {
        int err=pthread_join(c->reader,NULL);
        if (err) return -err;
        c->worker=false;
    }
    // 尚未建立连接也可能已经启动子进程。只清理本次尚未收割的正 PID。
    if (!ready && c->pid>0 && kill(c->pid,SIGTERM) && errno!=ESRCH) rc=-errno;
    // 先发起 shutdown，再关闭描述符。
    // 防止其他线程复用 FD 编号后被旧读线程错误读取。
    if (c->fd>=0 && close(c->fd) && !rc) rc=-errno;
    c->fd=-1;
    int64_t end=cubee_clock_us(CLOCK_MONOTONIC)+5000000;
    bool timed=false;
    while (c->pid>0) {
        int status;
        // 正常情况下非阻塞检查退出状态。
        // 仅强制终止后才同步收割进程。
        // 被信号打断时沿用旧期限。
        pid_t id=waitpid(c->pid,&status,timed ? 0 : WNOHANG);
        if (id<0 && errno==EINTR) continue;
        // 未取得子进程状态时不能认定干净退出。
        // 优先保留更早发生的控制错误。
        if (id<0) {
            if (!rc) rc=-errno;
            break;
        }
        // 非零退出或异常信号会使本次释放失败。
        // 等待超时已经有明确原因，无需覆盖。
        if (id) {
            if (!WIFEXITED(status) || WEXITSTATUS(status)) {
                // 只输出退出状态，区分信号退出和媒体服务主动报告的错误。
                fprintf(stderr,"media child status=%d\n",status);
                if (!rc) rc=-EIO;
            }
            break;
        }
        // 强制终止是最后的回收步骤。
        // 即使被成功杀死也要保留超时结果供业务报告。
        if (cubee_clock_us(CLOCK_MONOTONIC)>=end) {
            rc=-ETIMEDOUT;
            if (kill(c->pid,SIGKILL) && errno!=ESRCH) break;
            timed=true;
        } else usleep(10000);
    }
    c->pid=0;
    return rc;
}

// 在 fork 前将唯一一份 CCP1 快照放入有边界的 Unix 数据包套接字。
// 不占用可见文件名，也不经 argv 暴露坐标。实际确认依赖后端成功启动并交付 IDR。
// 新旧两端任意一侧不支持协议时均不能退回无遮挡启动。
static int cubee_zone_socket(const struct cubee_zones *z)
{
    uint8_t packet[12+CUBEE_ZONE_LIMIT] = {'C','C','P','1',CUBEE_ZONE_OP};
    size_t n = cubee_zones_encode(z,packet+12);
    if (!n) return -EINVAL;
    cubee_put32(packet+8,(uint32_t)n);
    int pair[2];
    if (socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,pair)) return -errno;
    ssize_t sent = send(pair[0],packet,12+n,MSG_DONTWAIT|MSG_NOSIGNAL);
    int rc = sent<0 ? -errno : (size_t)sent!=12+n ? -EIO : 0;
    if (close(pair[0]) && !rc) rc = -errno;
    if (rc) { close(pair[1]); return rc; }
    return pair[1];
}

// 子进程不继承平台密钥环境。父线程在 fork 后立即核对进程身份，
// 避免父进程刚好在设置 PDEATHSIG 前退出留下孤立媒体服务。
// 本函数只在第一份租约进入时运行。
// 所有中途失败都由外层统一收口。
// 初始化阶段尚未把新租约交给调用者。
static int cubee_connect_child(struct cubee_capture *c)
{
    int rc=cubee_prepare_path(c->cfg.socket_path);
    if (rc) return rc;
    // 按板端二进制约定传入板型配置和主套接字。
    // 避免通过 shell 重新解释路径。
    // 子进程没有向平台申请凭据的职责。
    // 老配置没有区域时无需额外描述符，保留原诊断程序和媒体服务的三参数入口。
    bool configured = c->zones.privacy.present || c->zones.detection.present;
    int zones = configured ? cubee_zone_socket(&c->zones) : -1;
    if (configured && zones<0) return zones;
    char *args[]={(char *)c->cfg.executable,(char *)c->cfg.board_config,(char *)c->cfg.socket_path,
                  configured ? "--zones" : NULL,NULL};
    char *env[]={"PATH=/sbin:/bin:/usr/sbin:/usr/bin","LANG=C",NULL};
    // 保存原始父进程号。
    // 设置死亡信号后再次检查，覆盖两个系统调用之间的竞争窗口。
    pid_t parent=getpid(), child=fork();
    if (child<0) {
        int failed = -errno;
        if (zones>=0) close(zones);
        return failed;
    }
    if (!child) {
        // 采集服务独立成组。
        // 把诊断输出转到标准错误，控制命令的标准输出保持可解析。
        if (setpgid(0,0) || prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent ||
            dup2(STDERR_FILENO,STDOUT_FILENO)<0) _exit(126);
        // 子进程只调用启动所需的系统接口。
        // 禁止执行父进程的退出处理器或刷新继承的流。
        // 输入端点仅交给本次 exec，原始描述符仍带 CLOEXEC。
        if (zones>=0 && dup2(zones,STDIN_FILENO)<0) _exit(126);
        execve(args[0],args,env);
        _exit(127);
    }
    c->pid=child;
    if (zones>=0 && close(zones)) return -errno;
    // 连接重试和等待首帧共用一个启动预算。
    // 服务监听成功不会重新计时。
    struct timespec end=cubee_after_ms(12000);
    // Unix socket 服务在硬件初始化之后才会建立。检查提前退出避免等待无效期限。
    for (;;) {
        // 上层可能已经因启动超时开始回收，不要再等下一次连接重试。
        if (atomic_load(&c->stop)) return -ECANCELED;
        // 若已收割失败进程，立即清空 PID。
        // 外层回收不再对该编号执行任何信号操作。
        pid_t id=waitpid(child,NULL,WNOHANG);
        if (id<0 && errno==EINTR) continue;
        if (id) {
            c->pid=0;
            return -ECHILD;
        }
        // 连接仅指向配置提供的本机端点。
        // 不接受网络地址或匿名回退媒体源。
        c->fd=cubee_local_connect(c->cfg.socket_path,"");
        if (c->fd>=0) break;
        // 文件尚未建立、队列满和暂时拒绝可以随服务启动恢复。
        // 其余配置及权限错误立即返回。
        if (c->fd!=-ENOENT && c->fd!=-EAGAIN && c->fd!=-ECONNREFUSED) return c->fd;
        if (cubee_clock_us(CLOCK_MONOTONIC)>=(int64_t)end.tv_sec*1000000+end.tv_nsec/1000)
            return -ETIMEDOUT;
        usleep(50000);
    }
    return 0;
}

// Linux 的父线程死亡通知跟随执行 fork 的线程，和进程中其他线程的寿命无关。
// 录像或观看可能由短暂的属性任务启动。让持续取帧的线程创建子进程，
// 确保发起任务结束时，其它持有租约的消费者仍能访问该媒体服务。
static void *cubee_capture_worker(void *context)
{
    struct cubee_capture *c=context;
    int rc=cubee_connect_child(c);
    if (!rc) return cubee_reader(c);
    // 连接失败没有首帧；同样需要唤醒等待启动结果的租约申请者。
    pthread_mutex_lock(&c->lock);
    c->failure=rc;
    pthread_cond_broadcast(&c->changed);
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

// 只有获得首个有效关键帧后才允许向业务层发放租约。
// 连接及预热共享同一个截止时间，超时后由申请者回收已创建的线程。
static int cubee_start_child(struct cubee_capture *c)
{
    struct timespec end=cubee_after_ms(12000);
    int rc;
    // 复用管理器前清除上一代的停止状态。
    // 新一代视频元数据由首个 IDR 替换。
    atomic_store(&c->stop,false);
    cubee_capture_idr(c);
    pthread_mutex_lock(&c->lock);
    c->ready=false;
    // 上一代故障不能使重启后的读循环立即结束。
    // 只有本次成功启动的线程才需要执行 join。
    c->failure=0;
    rc=-pthread_create(&c->reader,NULL,cubee_capture_worker,c);
    c->worker=!rc;
    // 条件变量可能被故障或无关通知唤醒。
    // 等待者每次都重新检查就绪和故障条件。
    while (!rc && !c->ready && !c->failure)
        rc=-pthread_cond_timedwait(&c->changed,&c->lock,&end);
    if (!rc) rc=c->failure;
    pthread_mutex_unlock(&c->lock);
    // OSD 准备可能通过独立连接下发硬件命令。
    // 必须释放数据锁，允许读者继续消费主流。
    if (!rc && c->prepare) rc=c->prepare(c->context);
    return rc;
}

// 单个消费者重复申请是调用错误。已有租约故障后不可绕过其他消费者重启。
// 每种消费者均使用单独的位。
// 验证、直播和录像可以共享同一子进程。
// 未知位组合不得隐式获得多个权限。
int cubee_capture_acquire(struct cubee_capture *c, enum cubee_consumer who)
{
    if (!c || (who!=CUBEE_VIEWER && who!=CUBEE_RECORDER && who!=CUBEE_VERIFY)) return -EINVAL;
    pthread_mutex_lock(&c->operation);
    int rc=0;
    // 重复申请不是幂等释放。
    // 避免多个线程误以为自己独占同一消费队列。
    // 只有完成硬件检查才可建立有效租约。
    // 首个使用者与后续共享者在相同的锁下登记。
    if (c->owners&who) rc=-EBUSY;
    else if (c->owners && !cubee_capture_running(c)) rc=-EPIPE;
    // 启动失败时可能只完成 fork 或只打开了一部分连接。
    // 使用同一回收路径处理各个阶段。
    else if (!c->owners) {
        rc=cubee_start_child(c);
        if (rc) cubee_stop_child(c);
    }
    if (!rc) {
        c->owners|=who;
        pthread_mutex_lock(&c->lock);
        if (who!=CUBEE_VERIFY) {
            struct cubee_queue *q=who==CUBEE_VIEWER ? &c->view : &c->record;
            // 新订阅不能从旧 GOP 的中间加入。
            // 上次订阅的录像溢出位置也不属于新使用者。
            q->waiting=q->enabled=true;
            q->at=q->overflow=0;
        }
        cubee_capture_idr(c);
        pthread_mutex_unlock(&c->lock);
    }
    pthread_mutex_unlock(&c->operation);
    return rc;
}

// 释放前先使订阅不可见，防止回收时读线程继续向原队列投递。
// 释放是幂等的，允许清理未完全启动的会话。
// 单个使用者结束不应中断其他已授权的任务。
int cubee_capture_release(struct cubee_capture *c, enum cubee_consumer who)
{
    if (!c || (who!=CUBEE_VIEWER && who!=CUBEE_RECORDER && who!=CUBEE_VERIFY)) return -EINVAL;
    pthread_mutex_lock(&c->operation);
    int rc=0;
    if (c->owners&who) {
        pthread_mutex_lock(&c->lock);
        if (who!=CUBEE_VERIFY) {
            struct cubee_queue *q=who==CUBEE_VIEWER ? &c->view : &c->record;
            // 先禁用再排空，以免高帧率下持续产生新对象。
            // 录像消费者还拥有对应的 AAC 排队数据。
            q->enabled=false;
            cubee_drain(q);
            if (who==CUBEE_RECORDER) cubee_drain(&c->aac);
        }
        pthread_cond_broadcast(&c->changed);
        pthread_mutex_unlock(&c->lock);
        // 只有最后一个使用者负责停止实际服务。
        // 整个过程仍持有租约锁，不允许并发重开硬件。
        c->owners&=~who;
        if (!c->owners) rc=cubee_stop_child(c);
    }
    pthread_mutex_unlock(&c->operation);
    return rc;
}

// 初始化同步原语，构造失败时只销毁已经成功初始化的对象。
// 管理对象不复制配置字符串。
// 父级配置快照的有效期须覆盖全部工作线程。
// 构造阶段不检查媒体文件是否在线。
int cubee_capture_new(struct cubee_capture **out, const struct cubee_media_config *cfg,
                      int (*prepare)(void *), void *context)
{
    // 所有外部路径都要求显式绝对路径。
    // Unix socket 还需为 .control 等后缀预留长度。
    if (!out || *out || !cfg || !cfg->socket_path || !cfg->board_config || !cfg->executable ||
        *cfg->socket_path!='/' || *cfg->board_config!='/' || *cfg->executable!='/' ||
        strlen(cfg->socket_path)>100) return -EINVAL;
    struct cubee_capture *c=calloc(1,sizeof(*c));
    if (!c) return -ENOMEM;
    // 操作回调与上下文同时借用。
    // 未收到麦克风禁用配置时保持原设备的权限默认值。
    c->cfg=*cfg;
    c->prepare=prepare;
    c->context=context;
    c->fd=-1;
    c->allowed=true;
    atomic_init(&c->idr,false);
    atomic_init(&c->stop,false);
    atomic_init(&c->detection_held,false);
    // 条件变量采用单调时钟。
    // 设备首次联网对时不改变启动等待和帧读取预算。
    pthread_condattr_t attr;
    int rc=pthread_condattr_init(&attr);
    if (rc) goto fail;
    if (!(rc=pthread_condattr_setclock(&attr,CLOCK_MONOTONIC)))
        rc=pthread_cond_init(&c->changed,&attr);
    pthread_condattr_destroy(&attr);
    if (rc) goto fail;
    // 锁按初始化顺序的逆序销毁。
    // 启动前不会把半初始化对象暴露给业务层。
    if ((rc=pthread_mutex_init(&c->lock,NULL))) goto cond;
    if ((rc=pthread_mutex_init(&c->operation,NULL))) goto lock;
    if ((rc=pthread_mutex_init(&c->sound_lock,NULL))) goto operation;
    if ((rc=pthread_mutex_init(&c->detection_lock,NULL))) goto sound;
    *out=c;
    return 0;
sound:
    pthread_mutex_destroy(&c->sound_lock);
operation:
    pthread_mutex_destroy(&c->operation);
lock:
    pthread_mutex_destroy(&c->lock);
cond:
    pthread_cond_destroy(&c->changed);
fail:
    free(c);
    return -rc;
}

// 主控已等待所有调用线程退出后执行，释放残余租约和音频设备。
// 销毁时不应再有新的申请。
// 每个残余租约都要尝试关闭，任何一次失败都保留返回值。
int cubee_capture_free(struct cubee_capture **out)
{
    if (!out || !*out) return 0;
    struct cubee_capture *c=*out;
    int a=cubee_capture_release(c,CUBEE_RECORDER);
    int b=cubee_capture_release(c,CUBEE_VIEWER);
    int d=cubee_capture_release(c,CUBEE_VERIFY);
    // 如果线程仍然存活则保留整个管理对象。
    // 释放其互斥锁或缓冲区将导致悬空访问。
    if (c->worker) return -EBUSY;
    pthread_mutex_destroy(&c->detection_lock);
    pthread_mutex_destroy(&c->operation);
    pthread_mutex_destroy(&c->lock);
    pthread_mutex_destroy(&c->sound_lock);
    pthread_cond_destroy(&c->changed);
    free(c);
    *out=NULL;
    return a ? a : b ? b : d;
}

// 探测走与业务一致的采集路径，只按实际到达的帧统计。
// 未看到第二个恢复帧或子进程未正常退出时均不得报告成功。
// 诊断只透过观看租约读取主流。
// 设备退出也属于验收的一部分。
// 测试失败时不填写成功统计。
int cubee_probe_media(const struct cubee_media_config *cfg, struct cubee_media_probe *result)
{
    if (!result) return -EINVAL;
    struct cubee_capture *c=NULL;
    int rc=cubee_capture_new(&c,cfg,NULL,NULL);
    if (rc) return rc;
    // 十五秒覆盖启动和全部三十帧。
    // 不能只限制启动而让后续读无限等待。
    int64_t end=cubee_clock_us(CLOCK_MONOTONIC)+15000000;
    rc=cubee_capture_acquire(c,CUBEE_VIEWER);
    struct cubee_media_probe p={0};
    if (!rc) {
        // 编码名称由实际帧类型决定。
        // H.265 的 profile 不使用 H.264 的三字节表示。
        strcpy(p.codec,c->format.kind==CUBEE_FRAME_H264 ? "h264" : "h265");
        strcpy(p.profile,c->video.profile);
    }
    while (!rc && p.frames<30) {
        // 使用剩余预算作为每次队列等待上限。
        // 启动越慢，可用于验证视频连续性的时间越短。
        int64_t left=end-cubee_clock_us(CLOCK_MONOTONIC);
        if (left<=0) { rc=-ETIMEDOUT; break; }
        struct cubee_capture_frame f;
        rc=cubee_capture_view(c,&f,(unsigned)((left+999)/1000));
        if (rc) break;
        // 第十五帧再次请求恢复点。
        // 帧计数与字节数只统计交给调用者的有效载荷。
        if (++p.frames==15) cubee_capture_idr(c);
        p.keyframes+=f.frame.flags==CUBEE_FRAME_FLAG_KEYFRAME;
        p.bytes+=f.frame.payload_size;
        free((void *)f.frame.payload);
    }
    // 即使中途遇到读错也必须收回子进程。
    // 先报告读错误，再区分关键帧不足和不正常停机。
    int stopped=cubee_capture_free(&c);
    if (!rc && p.keyframes<2) rc=-ENODATA;
    if (!rc) rc=stopped;
    if (!rc) *result=p;
    return rc;
}
