// 主机只验证正式 CPU 算法；输入使用可重现的像素与分数，不借用任何设备资源。
#include "detection_cpu.h"
#include "cubee_zones.h"
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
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
}

// cubee_motion_rect 用网格坐标绘制受控场景；生产采样仍从完整 VPSS 尺寸和有填充的步幅读取。
static void cubee_motion_rect(unsigned x, unsigned y, unsigned w, unsigned h, unsigned char level)
{
    for (unsigned row = 8 * y; row < 8 * (y + h); row++) // 填满网格对应源图范围，覆盖量与采样点相位无关。
        memset(yplane[row] + 8 * x, level, 8 * w);
}

// cubee_motion_room 保留固定家具边缘，局部灯光以不同幅度照亮同一批表面。
static void cubee_motion_room(int glow)
{
    memset(yplane, 90, sizeof(yplane));
    cubee_motion_rect(18, 9, 39, 24, 125);
    cubee_motion_rect(18, 27, 39, 6, 69); // 同一灯斑跨越相差明显的两块表面。
    cubee_motion_rect(43, 11, 7, 13, 151); // 加入不随灯光移动的竖直边缘。
    for (unsigned y = 10; y < 32; y++) {
        for (unsigned x = 20; x < 58; x++) {
            // 模拟灯光从中心衰减。正负两组亮度变化覆盖换色及开关的往返过程。
            int weight = 38 - abs((int)x - 39) - abs((int)y - 21);
            int value = yplane[8 * y][8 * x] + glow * weight / 38;
            cubee_motion_rect(x, y, 1, 1, (unsigned char)value);
        }
    }
}

// cubee_motion_person 以头、躯干和双腿组成可移动轮廓。不同衣物亮度覆盖同向和反向边缘。
static void cubee_motion_person(unsigned x, unsigned char body)
{
    cubee_motion_rect(x + 2, 10, 4, 5, 182);
    cubee_motion_rect(x, 15, 8, 11, body);
    cubee_motion_rect(x + 1, 26, 2, 9, 30); // 保留两腿间的空隙，测试不规则连通形状。
    cubee_motion_rect(x + 5, 26, 2, 9, 30);
}

// cubee_motion_observe 只读取正式 0/1/2 结果，测试不直接修改内部轨迹来制造命中。
static int cubee_motion_observe(struct cubee_motion *s, unsigned sensitivity)
{
    return cubee_motion_sample(s, yplane[0], sizeof(yplane[0]), sensitivity);
}

// cubee_check_motion_light 覆盖全局曝光、硬边局部闪光、渐变光斑和灯光变化时经过的人。
static void cubee_check_motion_light(void)
{
    const int glow[] = {0, 58, -33, 49, 0, -30, 58, 0}; // 生产移动核只读 Y，颜色变化在此表现为不同强度的亮度变化。
    for (unsigned sensitivity = 0; sensitivity <= 100; sensitivity += 50) {
        struct cubee_motion motion = {0}, exposure = {0}, patch = {0}; // 全局、硬边和渐变光斑各自维护原始采样历史。
        for (unsigned i = 0; i < 16; i++) {
            memset(yplane, i % 2 ? 150 : 90, sizeof(yplane)); // 对照样本是变化幅度更大的整帧闪烁。
            assert(cubee_motion_observe(&exposure, sensitivity) == 0);
            // 与原故障初次复现一致的 128×112 固定亮块，硬边可能留下同一位置的轮廓。
            memset(yplane, 90, sizeof(yplane));
            cubee_motion_rect(15, 10, 16, 14, i % 2 ? 130 : 90);
            assert(cubee_motion_observe(&patch, sensitivity) == 0);
            cubee_motion_room(glow[i % (sizeof(glow) / sizeof(glow[0]))]);
            assert(cubee_motion_observe(&motion, sensitivity) == 0);
        }
    }

    for (unsigned outfit = 0; outfit < 2; outfit++) {
        struct cubee_motion motion = {0};
        // 人从反光区域内部开始移动，避免测试只在其离开光斑时取得有效命中。
        for (unsigned i = 0; i < sizeof(glow) / sizeof(glow[0]); i++) {
            cubee_motion_room(glow[i]);
            if (i > 0)
                cubee_motion_person(19 + 4 * i, outfit ? 220 : 35); // 同样轨迹分别用亮衣和深衣测试。
            int moved = cubee_motion_observe(&motion, 50);
            if (i < 2)
                assert(moved == 0); // 基线及首个区域变化都不能单独触发。
            if (i == 3 || i == 5) // 首次检出与后续持续检出都应处于反光范围内。
                assert(moved != 0); // 在灯仍变化、且人还位于光斑中时必须检出。
        }
    }
}

// cubee_motion_weather 在低分辨率网格上合成可复现的雨线或雪点。
// 每格的散点位置按帧变化，各格错开相位，避免把降水绘制成整片平移的前景。
static void cubee_motion_weather(unsigned frame, int snow)
{
    memset(yplane, 80, sizeof(yplane));
    for (unsigned row = 0; row < 6; row++) {
        for (unsigned col = 0; col < 11; col++) {
            unsigned x = 1 + 7 * col + (row * 11 + col * 3 + frame * (1 + row % 3)) % 4;
            unsigned y = 1 + 7 * row + (row * 3 + col * 5 + frame * (1 + col % 3)) % 4;
            unsigned char level = 170 + (row + col + frame) % 3 * 15; // 雨雪出现时明显大于亮度噪声门槛。
            cubee_motion_rect(x, y, 1, 1, level);
            if (!snow) // 雨有一条纵向拖尾，雪只有一个亮点。
                cubee_motion_rect(x, y + 1, 1, 1, level);
        }
    }
}

// cubee_motion_leaves 让多片相连的枝叶以不同相位来回晃动，最大摆幅小于均衡档确认距离。
static void cubee_motion_leaves(unsigned frame)
{
    const unsigned sway[] = {0, 1, 2, 1}; // 摆动持续整段，不能仅靠等待固定数量的帧去除。
    memset(yplane, 118, sizeof(yplane));
    for (unsigned i = 0; i < 12; i++) {
        unsigned x = 18 + 3 * i + sway[frame % 4];
        unsigned y = 6 + i % 4 * 4 + sway[(frame + 1) % 4];
        cubee_motion_rect(x, y, 5, 6, 42);
        cubee_motion_rect(x + 1, y + 1, 2, 3, 72);
    }
}

// cubee_check_motion_outdoor 回归连续降水、重复摆动以及干扰同时出现时的正常目标。
static void cubee_check_motion_outdoor(void)
{
    for (unsigned scene = 0; scene < 3; scene++) {
        struct cubee_motion motion = {0}, crossing = {0}; // 同一套环境，两条独立时间线避免在场历史污染空场样本。
        // 枝叶与人的边缘会短暂相连，给重新建立轨迹多两次采样。
        unsigned last = scene == 2 ? 6 : 4;
        int hit = 0;
        for (unsigned frame = 0; frame < 16; frame++) {
            if (scene == 2) // 叶片大小足以形成连通区域，必须依赖区域关联和位移抑制。
                cubee_motion_leaves(frame);
            else
                cubee_motion_weather(frame, scene == 1);
            assert(cubee_motion_observe(&motion, 50) == 0);
            if (frame >= 3 && frame <= 11) // 先确认空场再加入人，使两个过程在同一连续采样中发生。
                cubee_motion_person(4 + 5 * frame, 31);
            int moved = cubee_motion_observe(&crossing, 50);
            if (frame <= 3) // 直到出现人物首个候选时都不允许单帧触发。
                assert(moved == 0);
            if (frame >= 4 && frame <= last)
                hit |= moved;
        }
        assert(hit); // 雨雪内至迟第二次观察检出，树叶内至迟第四次。
    }
}

// cubee_check_motion_confirmation 核对高低档、孤立候选及采集断开后重新建立基线。
static void cubee_check_motion_confirmation(void)
{
    struct cubee_motion high = {0}, low = {0};
    memset(yplane, 100, sizeof(yplane));
    assert(!cubee_motion_observe(&high, 100));
    assert(!cubee_motion_observe(&low, 0));
    // 小且低对比度的物体，高灵敏度可确认；其他位置的小块不得继承已确认轨迹。
    cubee_motion_rect(12, 10, 5, 7, 121);
    assert(!cubee_motion_observe(&high, 100));
    assert(!cubee_motion_observe(&low, 0));
    memset(yplane, 100, sizeof(yplane));
    cubee_motion_rect(16, 10, 5, 7, 121);
    assert(cubee_motion_observe(&high, 100) == 2); // 高档确认同一低对比度物体移动。
    assert(!cubee_motion_observe(&low, 0)); // 同一亮度序列低档保持抑制。
    high.ready = 0;
    memset(yplane, 100, sizeof(yplane));
    assert(!cubee_motion_observe(&high, 100));
    cubee_motion_rect(12, 10, 5, 7, 121);
    assert(!cubee_motion_observe(&high, 100));
    // 一亮一灭的两块区域相隔大半张画面，连续采样也不能为同一目标投票。
    memset(yplane, 100, sizeof(yplane));
    cubee_motion_rect(60, 10, 5, 7, 121);
    assert(!cubee_motion_observe(&high, 100));
    memset(yplane, 100, sizeof(yplane));
    cubee_motion_rect(56, 10, 5, 7, 121);
    assert(cubee_motion_observe(&high, 100) == 2);
    // 模拟 VPSS PTS 中断。重置后先更新亮度基线，下一帧也不能继承中断前的区域。
    high.ready = 0;
    memset(yplane, 100, sizeof(yplane));
    cubee_motion_rect(52, 10, 5, 7, 121);
    assert(!cubee_motion_observe(&high, 100));
    memset(yplane, 100, sizeof(yplane));
    cubee_motion_rect(48, 10, 5, 7, 121);
    assert(!cubee_motion_observe(&high, 100));
}

// 对同一条运动轨迹切换侦测选区，验证基线失效和隐私优先级。
static void cubee_check_zones(void)
{
    struct cubee_motion motion = {0};
    // 初始只选左半幅，隐私矩形先保留但关闭。
    // 使用相同的运动参数，在初始允许的场景中先证明轨迹足够明显。
    struct cubee_zones z = {
        .detection = {.present=true,.enabled=true,.count=1,
            .regions={{4,{{0,0},{5000,0},{5000,10000},{0,10000}}}}},
        .privacy = {.present=true,.count=1,.regions={{2,{{0,0},{5000,10000}}}}}
    };
    // 完整组合明显超过旧控制命令上限。额外字节、未知版本和截断都要保留原值。
    uint8_t wire[CUBEE_ZONE_LIMIT] = {0};
    z.detection.count = 2; // 重叠选区应按并集处理。
    z.detection.regions[1] = z.detection.regions[0]; // 完全重叠也不能将有效点抵消。
    size_t n = cubee_zones_encode(&z,wire); // 只传实际载荷长度，不携带尾部空槽。
    struct cubee_zones read = {0}; // 后续运动测试直接使用接收端结果。
    assert(n>32 && !cubee_zones_decode(&read,wire,n));
    // 枚举所有可能断点，覆盖数量、单个坐标和第二个列表头。
    for (size_t i=0; i<n; ++i) assert(cubee_zones_decode(&read,wire,i)==-EINVAL);
    assert(cubee_zones_decode(&read,wire,n+1)==-EINVAL); // 末尾的零也不应被当成对齐填充。
    wire[0] = 2; // 测试未知的区域载荷版本，外层 CCP1 版本未变。
    assert(cubee_zones_decode(&read,wire,n)==-EINVAL && read.detection.count==2);
    // 遮挡在左上边缘饱和，右边界覆盖安全余量，两端均对齐偶数。
    unsigned l,t,r,b; // 此处使用源像素，与下方移动网格的行列数无关。
    cubee_zone_pixels(&read.privacy.regions[0],2560,1440,&l,&t,&r,&b);
    assert(l==0 && t==0 && r==1312 && b==1440); // 右边界为半幅加 32 像素。
    // 前两轮分别在区内、区外移动，第三轮给区内加隐私，最后一轮关闭选区限制。
    for (unsigned i=0; i<4; ++i) {
        unsigned x = i%2 ? 52 : 12; // 远离分界，避免目标横跨两侧。
        read.privacy.enabled = i==2; // 第三轮即使像素仍有变化也必须排除。
        read.detection.enabled = i!=3; // 第四轮右侧不再受选区限制。
        cubee_motion_zones(&motion,&read); // 沿用上一轮实例以暴露未清空的基线或投票。
        memset(yplane,100,sizeof(yplane));
        assert(!cubee_motion_observe(&motion,100));
        cubee_motion_rect(x,10,5,7,121); // 首次观察不够确认小目标。
        assert(!cubee_motion_observe(&motion,100));
        memset(yplane,100,sizeof(yplane));
        cubee_motion_rect(x+4,10,5,7,121); // 同一目标在下一次采样向右移动四格。
        // 命中应为强移动。仅断言非零会漏掉分类退化。
        assert(cubee_motion_observe(&motion,100)==((i==0 || i==3) ? 2 : 0));
    }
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

// main 依次验证两种检测输出、环境干扰序列及现有 NV21 转换和候选边界。
int main(void)
{
    cubee_check_zones();
    cubee_check_scored();
    cubee_check_policy();
    cubee_check_motion_light();
    cubee_check_motion_outdoor();
    cubee_check_motion_confirmation();
    memset(head, 0, sizeof(head)); // 后续旧协议回归仍从空张量开始。
    cubee_check_pixels();
    cubee_check_scores();
    cubee_check_limits();
    return 0;
}
