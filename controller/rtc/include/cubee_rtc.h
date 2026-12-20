// C 主控的发布端接口。视频、音频和 SCTP 共享一条发布连接。
// 网络线程只写原子标志。信令与媒体工作者按会话串行调用以下接口。
#ifndef CUBEE_RTC_H
#define CUBEE_RTC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cubee_frame.h"

#include <time.h>

// cubee_rtc_init 在进程启动时调用一次。调用方负责在全部会话关闭后释放全局资源。
int cubee_rtc_init(void);
// 等所有房间和后台回调退出后才能关闭全局资源。
int cubee_rtc_shutdown(void);

// cubee_rtc_validate 在硬件操作前检查地址和凭据，不建立连接。
// 参数和错误码与实际连接入口一致。
int cubee_rtc_validate(const char *url, const char *token, time_t expires, const char *ca);

// cubee_probe_rtc 离线创建两种编码的轨道和 SDP，失败时返回负 errno。
// 不打开摄像头、不产生平台流量，不输出候选、密钥或完整 SDP。
int cubee_probe_rtc(void);

#endif
