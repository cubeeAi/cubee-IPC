// 在隔离网络中连接本轮启动的官方 LiveKit Server。
// 测试仅组合各模块的公开 API。媒体接入、建轨、重投和取消由真实工作者执行。
#define _POSIX_C_SOURCE 200809L
#include "cubee_view.h"
#include "cubee_room.h"
#include "cubee_mqtt.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 只有测试线程读取成功帧数，音频时钟由观看工作者独占。
// 不把 SDK 句柄跨线程传递，也不依赖固定睡眠推断发布进度。
struct cubee_observer {
    // 原子计数让主线程能够等待实际媒体进度。
    // 其他线程不直接访问 Opus 的发送缓冲。
    atomic_uint frames;
    bool audio;
};

// cubee_observe_frame 在工作者同步提交视频后检查轨道和授权。
// 静音帧仅来自测试常量，不会接触设备麦克风。
static int cubee_observe_frame(void *arg, struct cubee_room *room, bool sent)
{
    if (!sent) return 0;
    struct cubee_observer *o = arg;
    unsigned n = atomic_load(&o->frames);
    // 轨道身份只在首个成功视频上核对。
    // 被测握手必须取得服务端产生的发布结果。
    if (!n) {
        assert(cubee_room_video_sid(room));
        // 过去的会话不得向当前观看者发送结果。
        assert(cubee_room_send(room,"viewer:1:old",(const uint8_t *)"{}",2) < 0);
    }
    if (o->audio) {
        // 测试包为标准静音 Opus 帧，在同步提交期间始终有效。
        // 测试不依赖配套板级音频输入。
        static const uint8_t silence[] = {0xf8,0xff,0xfe};
        struct cubee_frame mic = {.kind=CUBEE_FRAME_OPUS_UPLINK,.timestamp_us=1000000+n*20000ULL,
            .duration_us=20000,.payload=silence,.payload_size=sizeof(silence)};
        // 音频使用独立的 20ms 帧时钟。失败时不能递增验收计数。
        int rc = cubee_room_frame(room,&mic);
        if (rc) return rc;
    }
    atomic_fetch_add(&o->frames,1);
    return 0;
}

// cubee_flush 模拟应用发送一个阶段的回执。
// 测试 Broker 按阶段投递，正常工作者无需等待网络回调执行磁盘操作。
static void cubee_flush(struct cubee_journal *journal, struct cubee_mqtt *client)
{
    struct cubee_message confirm;
    // 载荷取自实际持久队列。
    // 重新构造 JSON 会掩盖重投期间的字段变化。
    char *wire = NULL;
    size_t size = 0;
    assert(cubee_journal_next(journal,&wire,&size) == 1);
    assert(!cubee_mqtt_publish(client,CUBEE_ACK,wire,size,1));
    // MQTT 库已经复制发送数据。
    // 控制线程无需为等待 PUBACK 再持有一份正文。
    free(wire);
    // 传输确认前不得丢弃持久队头。
    assert(!cubee_mqtt_read(client,&confirm,5000));
    assert(!cubee_journal_confirm(journal,&confirm));
}

// cubee_deliver 用真实双主题订阅获得命令。
// 下行接收、业务接单及业务送达分别确认，接单失败的测试直接中止。
static void cubee_deliver(struct cubee_view **slot, struct cubee_journal *j,
                          const struct cubee_view_options *o, struct cubee_mqtt *client)
{
    struct cubee_message msg;
    assert(!cubee_mqtt_read(client,&msg,5000));
    // 授权失败同样要产生隔离平台可以识别的拒绝响应。
    // 任何持久化失败都不能提前发送下行确认。
    assert(!cubee_view_command(slot,j,o,&msg));
    assert(!cubee_mqtt_accept(client,msg.packet));
    cubee_flush(j,client);
}

// main 对每种编码使用独立的房间、命令日志和测试设备密钥。
// 测试程序未读取任何实板配置，临时口令不出现在命令行参数中。
int main(int argc, char **argv)
{
    assert(argc == 7);
    // 先建立共享传输环境，最后一个观看退出后才允许关闭。
    // 测试进程不会使用主机已有的房间。
    assert(!cubee_rtc_init());
    struct cubee_broker broker = {.endpoint=argv[5],.device="camera_test",
        .secret=getenv("CUBEE_TEST_SECRET"),.ca=argv[1]};
    struct cubee_mqtt *client = NULL;
    assert(!cubee_mqtt_open(&client,&broker));
    // 每个编码模式单独使用一份日志。
    // 上一轮的会话关闭记录不得被清空后强行复用。
    struct cubee_journal *j = NULL;
    assert(!cubee_journal_open(&j,argv[6]) && !cubee_journal_recover(j));
    struct cubee_observer o = {.audio=!strcmp(argv[3],"audio")};
    atomic_init(&o.frames,0);
    // 本地控制端决定档位和麦克风授权。
    // 只有视频编码类型来自远端能力列表。
    struct cubee_view_options options = {.device=broker.device,.ca=broker.ca,.socket_path=argv[4],
        .quality=CUBEE_LIVE_STANDARD,.duration_us=33333,.audio=o.audio,
        .context=&o,.service=cubee_observe_frame};
    struct cubee_view *slot = NULL;
    // 错误房间和明文地址都必须得到拒绝回执，不能占据观看槽。
    for (unsigned i = 0; i < 2; ++i) {
        cubee_deliver(&slot,j,&options,client);
        assert(!slot);
    }
    // 正式命令送达接单回执后，才允许激活真实的媒体消费者。
    cubee_deliver(&slot,j,&options,client);
    // 成功接单后必须预留唯一观看槽，不能等到媒体准备完成才预留。
    assert(slot);
    const struct timespec wait = {.tv_nsec=10000000};
    // 主循环以 10ms 步进观察，最长等待 20s。发布发生在另一线程。
    // 至少八个实际提交成功的 AU 才认定两种模式都完成了媒体验证。
    for (unsigned i = 0; atomic_load(&o.frames) < 8 && i < 2000; ++i) {
        assert(!cubee_view_poll(&slot,j) && slot);
        assert(!nanosleep(&wait,NULL));
    }
    // 首次看到第八帧时再推进一次主循环。
    // 这样即使主线程被调度延迟，也能收取完成通知。
    assert(atomic_load(&o.frames) >= 8 && !cubee_view_poll(&slot,j));
    cubee_flush(j,client);
    // 同一身份重投不允许替换工作者或重新使用授权。
    struct cubee_view *original = slot;
    // 重复命令由控制器自行识别。
    // 测试只比较槽位和平台实际收到的回执。
    cubee_deliver(&slot,j,&options,client);
    assert(slot == original && slot);
    // 最后由独立的 stopLive 结束观看。只有资源完全回收后才能发送 DONE。
    cubee_deliver(&slot,j,&options,client);
    // 等待上限同时覆盖媒体读取线程和房间清理。
    // 超时仍保留槽位时禁止发送成功结果。
    for (unsigned i = 0; slot && i < 1000; ++i) {
        assert(!cubee_view_poll(&slot,j));
        if (slot) assert(!nanosleep(&wait,NULL));
    }
    assert(!slot && cubee_session_closed(j,"local"));
    cubee_flush(j,client);
    // 先回收应用的持久状态，再释放传输连接。
    // 测试不会在退出阶段重连。
    cubee_journal_close(&j);
    cubee_mqtt_close(&client);
    assert(!cubee_rtc_shutdown());
    puts("local SFU: published and stopped");
    return 0;
}
