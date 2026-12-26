// 用宿主 Python 模拟媒体服务。交叉测试时主控本身在 ARM 模拟器内执行。
#define _GNU_SOURCE
#include "cubee_sound.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Linux 在创建子进程的线程离开时就可能发送父线程死亡信号。
// 这里特意把申请和消费放在不同线程，覆盖真实属性执行器的生命周期。
// 模拟一次属性配置下发。申请者会退出，后续录像和观看必须仍能使用原服务。
static void *cubee_acquire_recording(void *context)
{
    assert(!cubee_capture_acquire(context,CUBEE_RECORDER));
    return NULL;
}

// 通过真实控制端点阻塞一次取帧，模拟录像分析尚未返回。
static void *cubee_blocked_sample(void *context)
{
    uint8_t data[400];
    size_t n;
    // 虚拟服务在同步完成后仍应返回前面约定的超长检测应答。
    assert(cubee_capture_control(context,4,"busy",4,data,sizeof(data),&n)==-EMSGSIZE);
    return NULL;
}

// 切换不需预留的大部分直播档位时，当前检测可以继续运行。
// 通过文件握手确定调用顺序，不依赖调度器恰好先唤醒哪个线程。
static void cubee_test_uninterrupted_detection(struct cubee_capture *c,const char *path)
{
    // 标记文件和端点使用同一私有目录，不接触工作区或实际设备。
    // 文件名只来自本次测试固定上限的套接字路径。
    char marker[112];
    int size=snprintf(marker,sizeof(marker),"%s.busy",path);
    assert(size>0 && (size_t)size<sizeof(marker));
    pthread_t sample;
    assert(!pthread_create(&sample,NULL,cubee_blocked_sample,c));
    // 限制等待时间，服务没有收到完整控制包时不能让测试永久挂起。
    for (unsigned i=0;i<200 && access(marker,F_OK);++i) usleep(5000);
    assert(!access(marker,F_OK));
    // 如果释放路径仍然抢占采样锁，模拟服务会先超时，无法正常完成这一轮。
    assert(!cubee_capture_hold_detection(c,false));
    // 撤销标记后模拟硬件才允许返回，再等待采样线程完成协议校验。
    assert(!unlink(marker));
    assert(!pthread_join(sample,NULL));
}

// 验证真实的控制帧、能力查询、麦克风撤权和对讲播放确认。
// 模拟服务在同一连接上交织控制回复、监听数据与录音内容。
// 这里验证不会把不同方向的包误交给同一消费者。
static void cubee_test_sound(struct cubee_capture *c)
{
    // 要求先查询设备能力。
    // 后续断言覆盖所有三个可独立开关的硬件方向。
    unsigned caps;
    assert(!cubee_sound_capabilities(c,&caps) && caps==15);
    // 同时开启录音和对讲。
    // 任何一路抢占连接都会导致其余请求超时。
    assert(!cubee_sound_listen(c,true));
    assert(!cubee_capture_record_audio(c,true));
    assert(!cubee_sound_talk(c,true));
    // 读取成功后由测试负责释放样本。
    // 使用相同样本检查对讲写入的 TOC 验证。
    struct cubee_frame up;
    int got=0;
    // 音频采集独立于视频等待，限时读取。
    for (int i=0; !got && i<100; ++i) {
        usleep(10000);
        got=cubee_sound_next(c,&up);
    }
    assert(got==1 && up.duration_us==20000 && !cubee_sound_play(c,&up));
    // 首包时间属于硬件时钟域，测试只比较同一代际内的相对差值。
    // 先保存标量再释放出队包，不跨轮借用媒体缓冲。
    uint64_t previous=up.timestamp_us;
    free((void *)up.payload);
    // 模拟驱动的时间戳交替偏移，验证播放端收到的连续语音仍以 20 ms 为单位。
    // 队列可以丢掉旧包，但同一代际的时间戳差值必须保留整帧边界。
    for (int j=0; j<3; ++j) {
        got=0;
        for (int i=0; !got && i<100; ++i) {
            usleep(10000);
            got=cubee_sound_next(c,&up);
        }
        // 原始间隔在 19.5 和 20.5 ms 之间交替，直接透传会破坏 RTP 节拍。
        assert(got==1 && up.timestamp_us>previous && (up.timestamp_us-previous)%20000==0);
        previous=up.timestamp_us;
        free((void *)up.payload);
    }
    // 发送成功之后等待扬声器事件。
    // 只有读线程核对世代才能使状态变为播放中。
    bool playing=false;
    for (int i=0; !playing && i<100; ++i) {
        usleep(10000);
        assert(!cubee_sound_status(c,&playing));
    }
    assert(playing);
    // 录音通过相同端点交付，但只能由本地录像线程消费。
    // 主路可能已经积累了数个视频帧。
    // 按采集队列顺序读取，不假定下一帧一定属于录音。
    bool aac=false;
    for (int i=0; i<50 && !aac; ++i) {
        struct cubee_capture_frame fr;
        assert(!cubee_capture_read(c,&fr,1000));
        aac=fr.frame.kind==9;
        free((void *)fr.frame.payload);
    }
    assert(aac);
    // 总开关撤销后即使还有数据在途也不能继续读取。
    // 重开任一采集方向都必须被权限拒绝。
    assert(!cubee_capture_microphone(c,false));
    assert(!cubee_sound_next(c,&up));
    assert(cubee_sound_listen(c,true)==-EACCES);
    assert(cubee_capture_record_audio(c,true)==-EACCES);
    assert(!cubee_sound_talk(c,false));
}

// 租约共享同一子进程，最后一人退出后可以再次运行完整诊断。
// 测试路径与真实设备完全分离。
// 即使并行执行，两个进程也不共享套接字。
int main(int argc,char **argv)
{
    assert(argc==2);
    char dir[]="/tmp/cubee-media-XXXXXX",path[100];
    assert(mkdtemp(dir));
    assert(snprintf(path,sizeof(path),"%s/stream",dir)>0);
    // 利用已有可执行入口传入模拟服务脚本。
    // 主控的进程管理、环境和参数传递仍走真实路径。
    struct cubee_media_config cfg={.socket_path=path,.executable="/usr/bin/python3",.board_config=argv[1]};
    struct cubee_capture *c=NULL;
    // 模拟业务进程中存在的环境变量。
    // 模拟服务将检查它没有被子进程继承。
    assert(!setenv("CUBEE_TEST_SECRET","test",1));
    assert(!cubee_capture_new(&c,&cfg,NULL,NULL));
    // 检查重复占用和快照时间戳，限制伪造的检测目标数量。
    // 录像先占用主路。
    // 直播加入时如果错误地拉起第二个进程，同名端点会冲突。
    // 工作线程退出后才进行第二次申请和实际硬件请求，覆盖父线程退出导致的误停。
    pthread_t request;
    assert(!pthread_create(&request,NULL,cubee_acquire_recording,c));
    assert(!pthread_join(request,NULL));
    assert(cubee_capture_acquire(c,CUBEE_RECORDER)==-EBUSY);
    assert(!cubee_capture_acquire(c,CUBEE_VIEWER));
    uint64_t pts;
    size_t n;
    uint8_t *jpeg, data[400];
    assert(!cubee_capture_snapshot(c,&pts,&jpeg,&n) && pts==555 && n==4);
    free(jpeg);
    // 缓冲区足够容纳伪造的结果。
    // 失败必须来自检测协议的限制，不能仅依赖调用者分配大小。
    assert(cubee_capture_control(c,4,NULL,0,data,sizeof(data),&n)==-EMSGSIZE);
    cubee_test_uninterrupted_detection(c,path);
    // 在副路预留期间禁止检测请求进入硬件。不得返回上次采样的尺寸。
    assert(!cubee_capture_hold_detection(c,true));
    assert(!cubee_capture_hold_detection(c,true));
    n=1;
    assert(cubee_capture_control(c,4,NULL,0,data,sizeof(data),&n)==-EBUSY && !n);
    // 恢复后应重新访问同一控制端点，重新看到设备端注入的超长报文。
    assert(!cubee_capture_hold_detection(c,false));
    assert(cubee_capture_control(c,4,NULL,0,data,sizeof(data),&n)==-EMSGSIZE);
    cubee_test_sound(c);
    // 关闭观看不影响录像，禁用主流时不能读取旧帧。
    assert(!cubee_capture_primary(c,false));
    struct cubee_capture_frame f;
    assert(cubee_capture_view(c,&f,0)==-EPIPE);
    // 重新订阅后第一帧须能独立解码。
    // 旧队列中的非关键帧不能通过这一断言。
    assert(!cubee_capture_primary(c,true));
    assert(!cubee_capture_view(c,&f,1000) && f.frame.flags==1);
    free((void *)f.frame.payload);
    assert(!cubee_capture_release(c,CUBEE_VIEWER) && cubee_capture_running(c));
    // 回收后在同一路径立刻启动诊断。
    // 遗留 socket 或存活的子进程都会阻止重新启动。
    int stopped=cubee_capture_free(&c);
    if (stopped) fprintf(stderr,"capture stop failed (%d)\n",stopped);
    assert(!stopped && !c);
    // 全流程读取 30 帧，若关键帧申请没有送达则诊断超时。
    struct cubee_media_probe probe;
    int probed=cubee_probe_media(&cfg,&probe);
    if (probed) fprintf(stderr,"media probe error=%d\n",probed);
    assert(!probed);
    assert(probe.frames==30 && probe.keyframes>=2 && !strcmp(probe.profile,"42e01f"));
    // 测试结束后临时目录应为空。
    // 目录清理失败也说明资源未完整回收。
    assert(!rmdir(dir));
    return 0;
}
