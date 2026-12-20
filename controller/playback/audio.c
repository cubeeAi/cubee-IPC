// 录像 AAC 解码和 Opus 重编码复用现有媒体服务的 --playback-audio 模式。
// 该模式不启动摄像头，也不与直播音频硬件争用输入通道。
#define _GNU_SOURCE
#include "player.h"
#include "cubee_sound.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

// 子进程不继承平台密钥。将两个标准流定向到同一个全双工端点。
// 对端采用阻塞读写，主控通过 poll 和 MSG_DONTWAIT 限制总等待。
// 只有明确指定绝对路径才启动转码。
// 没有默认编解码器路径，也不会调用 shell。
static int cubee_decoder_open(struct cubee_decoder *d,const char *executable)
{
    if (!executable || executable[0]!='/') return -EINVAL;
    // 使用本机匿名套接字对。
    // 不会创建可被外部连接的调试端口。
    int fds[2];
    if (socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,fds)) return -errno;
    pid_t parent=getpid(),pid=fork();
    if (!pid) {
        // 仅保留系统执行环境。
        // 平台密钥和临时房间凭据不得进入转码进程。
        char *env[]={"PATH=/sbin:/bin:/usr/sbin:/usr/bin","LANG=C",NULL};
        char *argv[]={(char *)executable,"--playback-audio",NULL};
        close(fds[0]);
        // 父线程提前退出时转码器也必须停止。
        // 检查父进程身份以处理信号安装前的竞争窗口。
        if (prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent ||
            dup2(fds[1],STDIN_FILENO)<0 || dup2(fds[1],STDOUT_FILENO)<0) _exit(126);
        // 只通过标准流交付当前录像的压缩样本。
        // 转码器无权自行选择录像文件。
        execve(executable,argv,env);
        _exit(127);
    }
    // 父进程无论启动是否成功都关闭子进程侧的引用。
    // 避免读取端在子进程退出时一直等不到 EOF。
    int rc=pid<0 ? -errno : 0;
    close(fds[1]);
    if (rc) close(fds[0]);
    else {
        d->pid=pid;
        d->fd=fds[0];
    }
    return rc;
}

// 间断时只重启解码器，已解码且仍在播放窗口内的样本由外层决定是否保留。
// 发送终止信号前先关闭输入。
// 等待正常退出最多一秒。
// 超时才直接结束本次创建的子进程。
static void cubee_decoder_close(struct cubee_decoder *d)
{
    if (!d->pid) return;
    close(d->fd);
    kill(d->pid,SIGTERM);
    for (unsigned n=0;;++n) {
        // 只访问已记录的子进程号。
        // 进程已经被收割后必须离开循环。
        if (n==100) kill(d->pid,SIGKILL);
        // 系统调用被信号打断时继续等待。
        // 退出后不再对相同 PID 执行操作。
        pid_t pid=waitpid(d->pid,NULL,n<100 ? WNOHANG : 0);
        if (pid>0 || (pid<0 && errno!=EINTR)) break;
        if (!pid) usleep(10000);
    }
    d->pid=0;
}

// 停止或重新定位时丢弃所有未播放样本。
// 旧窗口中的声音不能出现在新的定位结果中。
// 清理后整个结构可再次初始化。
void cubee_decoder_stop(struct cubee_decoder *d)
{
    cubee_decoder_close(d);
    free(d->pending);
    memset(d,0,sizeof(*d));
}

// 帧长度使用网络字节序。一次 AAC 请求与全部 Opus 回执共用一秒限额。
// 所有报文都在同一个工作线程上收发。
// 短读和信号中断不会刷新当前 AAC 的总预算。
static int cubee_audio_io(int fd,void *p,size_t n,bool write_data,int64_t end)
{
    uint8_t *buf=p;
    while (n) {
        // 计算剩余时长时使用单调时钟。
        // 不得依赖可能跳变的设备 UTC。
        int64_t left=end-cubee_play_time(CLOCK_MONOTONIC);
        if (left<=0) return -ETIMEDOUT;
        struct pollfd f={fd,write_data ? POLLOUT : POLLIN,0};
        int ready=poll(&f,1,(int)((left+999)/1000));
        if (ready<0 && errno==EINTR) continue;
        if (ready<=0) return ready ? -errno : -ETIMEDOUT;
        // 若转码子进程提前退出，以错误码通知上层。
        // 禁止 SIGPIPE 直接终止主控。
        ssize_t read_size=write_data ? send(fd,buf,n,MSG_DONTWAIT|MSG_NOSIGNAL) :
                                       recv(fd,buf,n,MSG_DONTWAIT);
        if (read_size<0 && (errno==EINTR || errno==EAGAIN)) continue;
        if (read_size<=0) return read_size ? -errno : -EPIPE;
        n-=(size_t)read_size;
        buf+=read_size;
    }
    return 0;
}

// 16 kHz AAC-LC 一帧有 1024 个采样。跨一个采样点以上的间隙重置解码器。
// 缓冲上限覆盖一批 40 帧和上次不足一次视频帧的尾音。
// 读取器交付原始 AAC 负载，不包含 ADTS。
// 长度上限由现有离线解码入口决定。
static int cubee_decode_one(struct cubee_decoder *d,const char *exe,const struct cubee_playback_aac *a)
{
    if (!a->size || a->size>768 || !a->payload) return -EPROTO;
    // 微秒和采样时钟换算可能产生舍入误差。
    // 一个采样点以内仍属于同一段声音。
    if (d->pid && llabs(a->at_us-d->expected)>63) cubee_decoder_close(d);
    if (!d->pid) {
        int rc=cubee_decoder_open(d,exe);
        if (rc) return rc;
        // 重新开窗时使用首个 AAC 的原始位置。
        // 不能无条件把音视频时间对齐到零。
        d->next=a->at_us;
    }
    // 两字节网络序长度后紧跟一个编码帧。
    // 接收时复用这个临时数组存储包数与长度前缀。
    uint8_t packet[770]={(uint8_t)(a->size>>8),(uint8_t)a->size};
    memcpy(packet+2,a->payload,a->size);
    int64_t end=cubee_play_time(CLOCK_MONOTONIC)+1000000;
    int rc=cubee_audio_io(d->fd,packet,a->size+2,true,end);
    if (!rc) rc=cubee_audio_io(d->fd,packet,1,false,end);
    if (rc) return rc;
    // 单次解码可能产生三个或四个完整 Opus 包。
    // 其余采样留在编码器中与下次输入合并。
    unsigned count=packet[0];
    if ((count!=3 && count!=4) || d->count+count>168) return -EPROTO;
    for (unsigned i=0;i<count;++i) {
        rc=cubee_audio_io(d->fd,packet,2,false,end);
        if (rc) return rc;
        struct cubee_decoded *f=d->pending+d->count;
        // 在读取前核对协议上限，不能依赖解码进程总是返回正确字节数。
        // TOC 校验通过后才计入待播数量。
        f->size=packet[0]*256+packet[1];
        if (!f->size || f->size>sizeof(f->data)) return -EPROTO;
        rc=cubee_audio_io(d->fd,f->data,f->size,false,end);
        if (rc || cubee_sound_duration(f->data,f->size)!=20000) return -EPROTO;
        f->at=d->next;
        d->next+=20000;
        d->count++;
    }
    // 时间线按采样点递增。
    // 不能根据本次产出的 Opus 数目倒推下一次 AAC 时间。
    d->expected=a->at_us+64000;
    return 0;
}

// 音频关闭时不分配解码缓冲。
// 单次读取的 AAC 帧全部借用自当前视频帧。
// 下一次读取前必须解码完成。
int cubee_decode_aac(struct cubee_player *p)
{
    if (!p->selection.audio || !p->frame.audio_count) return 0;
    if (!p->audio.pending) p->audio.pending=calloc(168,sizeof(*p->audio.pending));
    if (!p->audio.pending) return -ENOMEM;
    // 样本按原采集顺序提交。
    // 某一帧损坏后不再使用现有解码器处理后续输入。
    for (unsigned i=0;i<p->frame.audio_count;++i) {
        int rc=cubee_decode_one(&p->audio,p->executable,p->frame.audio+i);
        if (rc) return rc;
    }
    return 0;
}

// 只发送在当前视频窗口中已经到期的 Opus，时间线以本代视频基点为准。
// 片段尾部超出授权窗口的不足一包数据直接丢弃。
// 只在当前授权窗口内交付完整的二十毫秒声音。
// 剩余未到期的样本保留到下一次调度。
int cubee_play_opus(struct cubee_player *p,int64_t now)
{
    struct cubee_decoder *d=&p->audio;
    while (d->count && d->pending[0].at<p->previous_end) {
        struct cubee_decoded *o=d->pending;
        // 音频时间相对上一视频帧的排他终点计算。
        // 允许音频起点略早于本轮视频时刻。
        int64_t offset=o->at-p->previous_end;
        // 尚未到期时立即交还调度权。
        // 避免让音频播放阻塞控制和心跳。
        if (p->deadline+offset>now) break;
        if (o->at+20000<=p->selection.end && (int64_t)p->pts+offset>0) {
            struct cubee_frame f={.kind=CUBEE_FRAME_OPUS_UPLINK,.duration_us=20000,
                .timestamp_us=p->pts+offset,.payload=o->data,.payload_size=o->size};
            int rc=cubee_room_frame(p->room,&f);
            if (rc) return rc;
        }
        // 已发送或落在窗口外的数据立即移出队列。
        // 后续发布不会再次发送同一份声音。
        memmove(o,o+1,--d->count*sizeof(*o));
    }
    return 0;
}
