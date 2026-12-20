// 只使用人工协议字节和本地套接字，不读取真实影像。
#define _POSIX_C_SOURCE 200809L
#include "cubee_video.h"

#include <assert.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// cubee_test_au 覆盖两种起始码、AVC 协商参数和 HEVC 多切片。
// 删除当前帧参数集后即使头部仍声明为 IDR 也必须拒绝。
static void cubee_test_au(void)
{
    // 参数集刻意缩短到仅能验证帧边界和协商字段。
    // 样例不承担视频解码测试。
    static const uint8_t avc[] = {0,0,1,0x67,0x42,0xe0,0x1f, 0,0,1,0x68,1, 0,0,0,1,0x65,0x80};
    static const uint8_t hevc[] = {0,0,1,64,1,1, 0,0,1,66,1,1, 0,0,1,68,1,1,
                                   0,0,1,38,1,0x80, 0,0,1,38,1,1};
    // 指针借用静态协议字节。
    // 修改视图不修改样例本身。
    struct cubee_frame f = {.kind=CUBEE_FRAME_H264, .flags=1, .payload=avc, .payload_size=sizeof(avc)};
    struct cubee_video_info info;
    // 三字节起始码及四字节起始码允许混用。
    // profile 来自 SPS 前三个参数字节。
    assert(cubee_inspect_video(&f, &info) == 0 && !strcmp(info.profile, "42e01f"));
    // 移除 SPS 后保留 PPS 和 IDR，单独验证缺参拒绝分支。
    f.payload += 7;
    f.payload_size -= 7;
    assert(cubee_inspect_video(&f, NULL) == -EPROTO);
    // 在同一个结果对象上切换编码。
    // 旧 AVC 协商字段必须清除。
    f.kind = CUBEE_FRAME_H265;
    f.payload = hevc;
    f.payload_size = sizeof(hevc);
    assert(cubee_inspect_video(&f, &info) == 0 && !info.profile[0]);
    // 码流声明了 IDR，但帧头故意取消标记。
    // 两种证据不一致时拒绝提交。
    f.flags = 0;
    assert(cubee_inspect_video(&f, NULL) == -EPROTO);
    // 恢复关键标记后只删除 VPS。
    // SPS 和 PPS 均在也不能恢复 HEVC。
    f.flags = 1;
    f.payload += 6;
    f.payload_size -= 6;
    assert(cubee_inspect_video(&f, NULL) == -EPROTO);
    // 第二个首切片和零 temporal_id_plus1 都不属于当前完整 AU。
    uint8_t bad[sizeof(hevc)];
    memcpy(bad, hevc, sizeof(bad));
    f.payload = bad;
    f.payload_size = sizeof(bad);
    // 把第二个切片改为另一幅图像的首片。
    bad[sizeof(bad)-1] = 128;
    assert(cubee_inspect_video(&f, NULL) == -EPROTO);
    // 恢复切片关系后再破坏 VPS 的时间层字段。
    // 每次只改变一个拒绝条件。
    bad[sizeof(bad)-1] = 1;
    bad[4] = 0;
    assert(cubee_inspect_video(&f, NULL) == -EPROTO);
}

// cubee_test_read 使用独立端点隔离每个拒绝分支。
// SOCK_SEQPACKET 强制把头部和载荷拆成逐字节短读，避免流合并掩盖半包问题。
static int cubee_test_read(uint8_t *data, size_t n, int finish)
{
    int pair[2];
    // 每条测试建独立的套接字对。
    // 残留字节不能影响其他用例。
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    for (size_t i = 0; i < n; ++i) assert(write(pair[0], data+i, 1) == 1);
    // 仅关闭发送方向以模拟帧中途 EOF。
    // 接收方仍应看见已到达的前缀。
    if (finish) assert(shutdown(pair[0], SHUT_WR) == 0);
    struct timespec end;
    assert(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    // 正常及截断用例共享一秒总预算。
    // 超时用例直接传入当前时刻。
    end.tv_sec += finish;
    uint8_t bytes[16];
    // 失败时不能泄露只解包到一半的帧描述。
    struct cubee_frame f = {0};
    int rc = cubee_read_video(pair[1], &end, bytes, sizeof(bytes), &f);
    if (!rc) {
        // 高位非零的采集时刻在 32 位处理器上也不能截断。
        assert(f.timestamp_us == UINT64_C(4294967297) && f.duration_us == 33333);
        assert(f.width == 1280 && f.height == 720 && f.payload == bytes);
        // 同时核实调用方保有载荷所有权和编码检查结果。
        assert(f.payload_size == 6 && cubee_inspect_video(&f, NULL) == 0);
    } else {
        assert(!f.payload && !f.payload_size);
    }
    // 校验两个端点都能由测试正常回收。
    assert(close(pair[0]) == 0);
    assert(close(pair[1]) == 0);
    return rc;
}

// main 还原现有媒体头偏移。畸形长度应在等待读取载荷前失败。
int main(void)
{
    cubee_test_au();
    // 直接构造线上的小端数据。
    // 避免使用待测读端的反向实现掩盖字段偏移错误。
    uint8_t b[38] = {'C','I','P','C',1,5,0,0, 1,0,0,0,1,0,0,0,
                     53,130,0,0,6,0,0,0,0,5,208,2,0,0,0,0, 0,0,1,2,1,128};
    assert(!cubee_test_read(b, sizeof(b), 1));
    // 分开截断头部和载荷，二者都必须被识别为提前关闭。
    assert(cubee_test_read(b, 20, 1) == -EPIPE);
    assert(cubee_test_read(b, 36, 1) == -EPIPE);
    assert(cubee_test_read(b, 0, 0) == -ETIMEDOUT);
    // 只改变长度高位，在没有载荷时也必须立即拒绝。
    b[23] = 1;
    assert(cubee_test_read(b, 32, 1) == -EMSGSIZE);
    // 同时存在非法保留位和超限长度。
    // 先报告协议版本约束。
    b[28] = 1;
    assert(cubee_test_read(b, 32, 1) == -EPROTO);
    return 0;
}
