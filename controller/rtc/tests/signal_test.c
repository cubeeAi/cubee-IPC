// 使用开发机临时签发的回环证书，不接受设备配置或真实平台凭据。
// 服务器用测试用的随机字符串检查授权头，客户端不能把它传入 URL。
#include "cubee_signal.h"
#include "cubee_rtc.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

// main 先拒绝本地参数错误，再经过不受信任与受信任的 TLS 握手。
// 只有握手与主机名校验均成功时，才执行二进制消息和分片读写。
int main(int argc, char **argv)
{
    assert(argc == 4);
    struct cubee_signal *s = NULL;
    // 授权截止时间只为本次回环测试保留。
    // 通过绝对时间检查过期路径。
    time_t until = time(NULL) + 30;
    assert(!cubee_rtc_init());
    // URL、短期授权及头部注入在发起网络请求前拒绝。
    assert(cubee_signal_open(&s, "ws://localhost", argv[3], until, NULL) == -EINVAL);
    assert(cubee_signal_open(&s, "wss://localhost/?x", argv[3], until, NULL) == -EINVAL);
    // 注入的换行不能进入 HTTP 请求头。
    assert(cubee_signal_open(&s, argv[1], "x\r\ny", until, NULL) == -EINVAL);
    assert(cubee_signal_open(&s, argv[1], argv[3], 0, NULL) == -EACCES);
    // 测试证书不在系统信任根中，默认路径不能接受本机服务。
    assert(cubee_signal_open(&s, argv[1], argv[3], until, NULL) != 0 && !s);
    // 显式指定可信证书之后，仍要求正常匹配 localhost。
    assert(!cubee_signal_open(&s, argv[1], argv[3], until, argv[2]));
    uint8_t *buf = malloc(CUBEE_SIGNAL_LIMIT);
    assert(buf);
    // 写入包含零字节的消息，接收端需保留所有分片，忽略中间的控制帧。
    const uint8_t ping[] = {0x70, 0};
    assert(!cubee_signal_send(s, ping, sizeof(ping)));
    // 读取长度按实际字节计算。
    // 二进制零字节不能提前终止消息。
    size_t size = 0;
    // 模拟发布线程的短周期读取。等待分片时调用者可以继续使用自己的缓冲。
    int rc = -ETIMEDOUT;
    for (int i = 0; i < 400 && rc == -ETIMEDOUT; ++i) {
        memset(buf, 0xa5, CUBEE_SIGNAL_LIMIT);
        rc = cubee_signal_read(s, buf, &size, 5);
    }
    assert(!rc);
    assert(size == 4 && !memcmp(buf, "a\0bc", 4));
    // 文本消息不能送入 protobuf 解码器。
    assert(cubee_signal_read(s, buf, &size, 3000) == -EPROTO && !size);
    // 解码缓冲由调用者申请，即使遇到非法消息也要回收。
    free(buf);
    cubee_signal_close(&s);
    // 网络库只能在全部连接释放后销毁。
    assert(!s && !cubee_rtc_shutdown());
    return 0;
}
