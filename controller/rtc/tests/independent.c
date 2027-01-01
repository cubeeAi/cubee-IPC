// 独立进程运行真实直播发布者，回环 WSS 只用于测试授权与撤权，SFU 必须保持不可用。
// 输入是生成的单个 720p H.264 恢复点，不读取摄像头或用户文件。
#define _POSIX_C_SOURCE 200809L
#include "cubee_room.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int64_t now_ms(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC,&t));
    return t.tv_sec*1000LL+t.tv_nsec/1000000;
}

int main(int argc,char **argv)
{
    // 默认使用回环。板级测试通过专用地址访问同一个隔离平台。
    // 只发送合成视频，不能导入用户凭据。所有连接仍校验临时证书。
    assert(argc==3 || argc==4);
    // 整个访问单元保存在有界缓冲，避免消耗板端有限的主栈。
    static uint8_t payload[65536];
    FILE *fp=fopen(argv[2],"rb");
    assert(fp);
    size_t n=fread(payload,1,sizeof(payload),fp);
    assert(n && n<sizeof(payload) && feof(fp));
    fclose(fp);
    // 同一恢复点使用递增的采集时间戳。重复播放测试条，不接触采集和录像服务。
    struct cubee_frame frame={.kind=CUBEE_FRAME_H264,.width=1280,.height=720,.duration_us=33333,
        .flags=CUBEE_FRAME_FLAG_KEYFRAME,.timestamp_us=1,.payload=payload,.payload_size=n};
    // 测试身份只对应隔离数据库的测试设备。正常的 SFU 入房路径仍尝试连接，
    // 测试服务拒绝该路径，由下方断言确保没有通过原轨取巧。
    struct cubee_admission auth={.url=argc==4 ? argv[3] : "wss://127.0.0.1:28443",.token="fixture-camera",
        .room="ipc/ipc-p1-camera/local",.identity="device:ipc-p1-camera",.session="local",
        .direct_viewer="viewer:910001:local",.expires=time(NULL)+60,.active_until=time(NULL)+45,.ca=argv[1]};
    assert(!cubee_rtc_init());
    int64_t start=now_ms(),next=start;
    struct cubee_room *sfu=NULL;
    // 使用与设备相同的两个信令工作者，主线程负责驱动媒体。
    struct cubee_dial *dial=cubee_room_dial(&auth);
    struct cubee_race *race=cubee_race_start(dial,&frame,false);
    assert(race);
    unsigned published=0;
    int rc=0;
    // 测试夹具必须在上限前撤销授权。到达上限但没有收到关闭结果也算失败。
    // 首次打开和关停均使用单调时钟，允许与串口授权事件对齐。
    while (now_ms()-start<35000) {
        rc=cubee_race_step(race,&sfu);
        if (rc) break;
        assert(!sfu);
        // 初始握手和收到 PLI 时不等待下一个常规出帧周期。
        if (now_ms()<next && !cubee_race_idr(race)) continue;
        bool sent=false;
        assert(!cubee_race_frame(race,NULL,&frame,&sent));
        if (sent && !published++) fprintf(stderr,"fixture first write ms=%lld\n",(long long)(now_ms()-start));
        next=now_ms()+33;
        frame.timestamp_us+=33333;
    }
    fprintf(stderr,"fixture exit ms=%lld sent=%u rc=%d\n",(long long)(now_ms()-start),published,rc);
    // 必须释放两个信令入口和直连工作者后才能退出，防止反复点播泄露资源。
    assert(!cubee_race_close(&race) && !race);
    assert(!cubee_rtc_shutdown());
    return rc && published>=15 ? 0 : 1;
}
