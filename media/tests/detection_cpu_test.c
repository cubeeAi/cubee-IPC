// 主机只验证正式 CPU 算法；输入使用可重现的像素与分数，不借用任何设备资源。
#include "detection_cpu.h"
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

// 各平面的步幅特意不同，行尾也填入伪随机字节，以发现误把填充当有效图像的情况。
static unsigned char yplane[360][672], vuplane[180][704], bgr[3][640][640];
// 复用一份与 OM 相同的张量，每个独立场景先清空；输出只容纳契约内的 32 个框。
static float head[84 * CUBEE_DETECT_ANCHORS];
static unsigned char wire[12 + 32 * 10]; // 与 CCP1 的最大回复等长，便于检测满载时的越界写。

// cubee_fill 仅生成测试字节，两个种子分别覆盖亮度和色度的全范围。
static void cubee_fill(unsigned char *p, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++) {
        seed = 1664525U * seed + 1013904223U; // 无符号回绕使相同种子在不同主机产生相同序列。
        p[i] = (unsigned char)(seed >> 24); // 选高八位，避免按字节截断造成短周期条纹。
    }
}

// cubee_expected 用除法独立计算舍入和饱和结果，不复用生产转换函数。
static unsigned char cubee_expected(int fixed)
{
    int value = fixed < 0 ? 0 : (fixed + 128) / 256; // 低于零的舍入结果会被钳到黑电平。
    return (unsigned char)(value > 255 ? 255 : value);
}

// cubee_check_pixels 逐字节验证三平面布局、两侧灰边以及每个 2×2 像素共用的 V/U。
static void cubee_check_pixels(void)
{
    cubee_fill((unsigned char *)yplane, sizeof(yplane), 1);
    cubee_fill((unsigned char *)vuplane, sizeof(vuplane), 3);
    // 保持与运行时相同的补边预填条件，活跃区内命中灰色也需按实际像素核对。
    memset(bgr, 114, sizeof(bgr)); // 同一灰值用于蓝、绿、红三个平面。
    cubee_detection_pack_nv21((const unsigned char *)yplane, sizeof(yplane[0]),
                              (const unsigned char *)vuplane, sizeof(vuplane[0]),
                              (unsigned char *)bgr);
    for (unsigned y = 0; y < 640; y++) {
        for (unsigned x = 0; x < 640; x++) {
            if (y < 140 || y >= 500) { // 上边最后一行是 139，下边第一行是 500。
                for (unsigned p = 0; p < 3; p++)
                    assert(bgr[p][y][x] == 114);
                continue;
            }
            unsigned row = y - 140; // 从模型图像坐标回到未补边的 VPSS 行号。
            int l = 298 * (yplane[row][x] - 16); // 只展开亮度，舍入留在参考转换的最后一步。
            // 原图的色度样本按 VU 排列，每两个亮度行才推进一次指针。
            int v = vuplane[row / 2][x & ~1U] - 128, u = vuplane[row / 2][x | 1U] - 128;
            assert(bgr[0][y][x] == cubee_expected(l + 516 * u));
            assert(bgr[1][y][x] == cubee_expected(l - 100 * u - 208 * v));
            assert(bgr[2][y][x] == cubee_expected(l + 409 * v));
        }
    }
}

// cubee_channel 返回当前张量内的一个平面，测试直接填入按位置排列的分数或几何量。
static float *cubee_channel(unsigned channel)
{
    return head + channel * CUBEE_DETECT_ANCHORS;
}

// cubee_put 把候选放在可见画面中央，位置序号可独立指定到首尾或跨筛选块。
static void cubee_put(unsigned pos, unsigned label, float score)
{
    cubee_channel(0)[pos] = 320;
    cubee_channel(1)[pos] = 320;
    cubee_channel(2)[pos] = 64; // 横向占可见宽度的十分之一。
    cubee_channel(3)[pos] = 36; // 纵向按可见 360 行计算，避免将灰边计入高度。
    cubee_channel(4 + label)[pos] = score;
}

// cubee_result 检查正式编码长度及框数，头部预填值可发现筛选覆盖版本、时钟的回归。
static void cubee_result(unsigned count)
{
    size_t length = 0;
    memset(wire, 0x5a, sizeof(wire)); // 填入非零哨兵以区别真正的零框回包与未写入。
    assert(cubee_detections(head, wire, &length) == 0);
    assert(length == 12 + 9 * count && wire[1] == count); // 长度必须与包内声明的框数一致。
    for (unsigned i = 0; i < 12; i++)
        assert(i == 1 || wire[i] == 0x5a);
}

// cubee_check_scores 覆盖阈值两侧、全类同分优先级、无效浮点值和最后一个位置。
static void cubee_check_scores(void)
{
    cubee_result(0);
    cubee_put(0, 0, nextafterf(0.25f, 0)); // 最接近阈值的下一个较小 float。
    cubee_put(47, 2, 0.9f); // 首个连续筛选块的末位置。
    cubee_channel(4 + 1)[47] = 0.9f; // 同分时，较小的非产品类别胜出。
    cubee_put(48, 5, 0.8f); // 紧邻的下一个块使用独立的命中标志。
    cubee_channel(4 + 79)[48] = 0.81f; // 最后一个非产品类别仍然参与全类最高分判断。
    cubee_put(49, 15, 1.01f); // 超出概率上界的白名单类别也不能产生框。
    cubee_put(50, 16, NAN);
    cubee_put(51, 2, INFINITY); // 正无穷能过预筛，须在概率上界检查处被丢弃。
    cubee_put(52, 0, 1);
    cubee_channel(3)[52] = NAN; // 合法分数不能掩盖无效框几何。
    cubee_result(0);
    // 最后一组的末位恰好达到阈值；同分的大编号类别和 NaN 均不应取代猫。
    unsigned last = CUBEE_DETECT_ANCHORS - 1;
    cubee_put(last, 15, 0.25f);
    cubee_channel(4 + 17)[last] = 0.25f;
    cubee_channel(4)[last] = NAN; // 非获胜类别的 NaN 应允许合法的宠物分数胜出。
    cubee_result(1);
    // 正中间宽高各占原图一成，撤销补边后的坐标是 4500、4500、5500、5500。
    const unsigned char expected[] = {3, 0x94, 0x11, 0x94, 0x11, 0x7c, 0x15, 0x7c, 0x15};
    assert(memcmp(wire + 12, expected, sizeof(expected)) == 0); // 校验产品编号及四个小端端点。
    // 车与猫在同一位置同分时，小编号的车获胜，复用之前的阈值命中。
    cubee_channel(4 + 2)[last] = 0.25f;
    cubee_result(1);
    assert(wire[12] == 2);
}

// cubee_check_limits 先构造 128 个重叠框，再构造相互分离的框，分别触及两道上限。
static void cubee_check_limits(void)
{
    memset(head, 0, sizeof(head));
    for (unsigned j = 0; j < 128; j++)
        cubee_put(j, j % 2 ? 15 : 16, 0.8f);
    // 同类与同产品异细类的完全重合框均被 NMS 压成一个宠物。
    cubee_result(1);
    assert(wire[12] == 3);
    cubee_put(128, 15, 0.8f); // 第 129 个候选必须在排序与合并前报告容量不足。
    size_t length = 0;
    assert(cubee_detections(head, wire, &length) == -EOVERFLOW && !length);
    memset(head, 0, sizeof(head)); // 清除重叠候选，使下个场景仅考验最终输出上限。
    for (unsigned j = 0; j < 33; j++) {
        if (j == 32)
            cubee_result(32); // 最后一项加入前恰好能够写满合法输出。
        cubee_put(j, 0, 0.5f);
        cubee_channel(0)[j] = 8 + 16 * j; // 33 个中心均匀分布在原图宽度内。
        cubee_channel(2)[j] = 8; // 确保相邻框不会互相抑制。
    }
    assert(cubee_detections(head, wire, &length) == -EOVERFLOW && !length);
}

// cubee_check_policy 验证同一候选随用户灵敏度跨过真实门槛，类别屏蔽在 NMS 之前生效。
static void cubee_check_policy(void)
{
    size_t n = 0;
    memset(head, 0, sizeof(head));
    cubee_put(0, 0, 0.2f); // 旧版高灵敏度会留下这一弱框，迁移后仍需验证旧客户端路径。
    memset(wire, 0, sizeof(wire));
    wire[0] = 2; // 模拟旧媒体响应头，后处理只负责填写其结果字段。
    assert(!cubee_detections_selected(head, 1, 0, wire, &n) && n == 12);
    assert(!cubee_detections_selected(head, 1, 100, wire, &n) && n == 21 && !wire[3]); // 旧版 9 字节人框可以过筛，却达不到该档位的强证据条件。
    assert(!cubee_detections_selected(head, 4, 100, wire, &n) && n == 12); // 仅启用宠物时，人形再符合分数也不应占一个输出槽。
    // 高分接受框在版本二响应中带强证据，不能给屏蔽的类别设置标志。
    cubee_put(0, 0, 0.9f);
    assert(!cubee_detections_selected(head, 1, 50, wire, &n) && wire[3] == 1);
    struct cubee_motion m = {0};
    memset(yplane, 40, sizeof(yplane));
    assert(!cubee_motion_sample(&m, yplane[0], sizeof(yplane[0]), 100));
    // 整幅曝光变化被共同亮度抵消；小块真实局部移动仅在高灵敏度下通过。
    memset(yplane, 100, sizeof(yplane));
    assert(!cubee_motion_sample(&m, yplane[0], sizeof(yplane[0]), 100));
    struct cubee_motion low = m; // 低档和高档共用同一历史基线，对比相同局部变化。
    for (unsigned y = 0; y < 64; y++)
        memset(yplane[y], 180, 64);
    assert(cubee_motion_sample(&m, yplane[0], sizeof(yplane[0]), 100) == 2);
    assert(!cubee_motion_sample(&low, yplane[0], sizeof(yplane[0]), 0));
    assert(!cubee_motion_sample(&m, yplane[0], sizeof(yplane[0]), 100)); // 同一亮块持续存在但已停止变化，帧差应自然结束。
}

// cubee_check_scored 核对新请求的逐类门槛、真实分数和不同版本的框长度。
static void cubee_check_scored(void)
{
    const unsigned char floors[] = {55, 60, 40}; // 使用均衡档的接续下限，刻意让人与宠物的阈值不同。
    size_t length = 0;
    memset(head, 0, sizeof(head));
    memset(wire, 0, sizeof(wire));
    wire[0] = 3; // 模拟操作 4 的新版结果头；时间戳由设备取帧路径写入。
    // 猫超过宠物下限，但全类最高分属于人且未过人形下限，必须整框丢弃。
    cubee_put(0, 15, 0.45f);
    cubee_channel(4)[0] = 0.50f; // 在同一 anchor 写入较高的人形分数，构造跨类别竞争。
    assert(!cubee_detections_scored(head, 7, floors, wire, &length) && length == 12);
    // 两个类别恰好过各自下限，回包保留每框分数且不会继承旧强证据位。
    cubee_put(0, 0, 0.55f);
    cubee_put(1, 16, 0.40f); // 狗与人在不同 anchor 上命中，不应在产品类别间互相抑制。
    assert(!cubee_detections_scored(head, 7, floors, wire, &length));
    assert(length == 32 && wire[1] == 2 && wire[3] == 0); // 两个十字节框加十二字节头，强证据中的物体位必须清零。
    assert(wire[12] == 1 && wire[21] == 55 && wire[22] == 3 && wire[31] == 40); // 按绝对字节偏移解码两行，能发现写分数时覆盖下一行类别的错误。
}

int main(void)
{
    cubee_check_scored();
    cubee_check_policy();
    memset(head, 0, sizeof(head)); // 后续旧协议回归仍从空张量开始。
    cubee_check_pixels();
    cubee_check_scores();
    cubee_check_limits();
    return 0;
}
