// 仅提取建立 fMP4 所需的 SPS 参数。所有输入来自外部编码器或可替换介质。
// 不分配图像缓冲，不尝试解码切片或猜测无法支持的编码档位。
#include "mp4.h"

// 码流字段按高位在前读取。上限与采集层单个参数集大小相同。
// 去除防竞争字节后使用位游标，避免非对齐访问与越界移位。
// limit 以位计，pos 始终不超过有效位数。
// 防竞争处理只影响解析副本。
struct cubee_bits {
    unsigned pos, limit;
    bool invalid;
    uint8_t data[4096];
};

// 最多读取 32 位固定字段。出错后整个解析阶段都保持失效状态。
// 零位字段合法，通常来自没有前导零的码字。
// 连续读取保持同一个游标，任何越界都不能通过后续检查。
static unsigned cubee_bits_read(struct cubee_bits *b, unsigned n)
{
    if (b->invalid || n > 32 || n > b->limit-b->pos) { b->invalid = true; return 0; }
    unsigned x = 0;
    // 按单字节取位避免读取缓冲区后的填充。
    // 一次最多移动三十二位。
    while (n--) {
        unsigned bit = b->pos++;
        x = (x<<1) | ((b->data[bit/8]>>(7-bit%8))&1);
    }
    return x;
}

// AVC 和 HEVC 共用无符号指数哥伦布码。
// 本机所需字段全部小于 2^31，不允许超长前导零。
// 先读取分隔位之前的前导零，再读取同样长度的后缀。
// 无效输入既不能反复读取，也不能移位到类型宽度。
static unsigned cubee_ue(struct cubee_bits *b)
{
    unsigned zeros = 0;
    while (!b->invalid && !cubee_bits_read(b,1)) {
        if (++zeros > 30) { b->invalid = true; return 0; }
    }
    return (1u<<zeros)-1+cubee_bits_read(b,zeros);
}

// 4:2:0 的左右裁剪单位为两个像素。场编码的垂直裁剪还须乘以帧场因子。
// 裁剪量先在 64 位检查，禁止恶意参数集触发无符号回绕。
// 裁剪后的显示大小用于视频轨道声明。
// 编码宏块可能包含边缘填充，因此不能直接使用编码宽高。
static int cubee_crop(struct cubee_bits *b, struct cubee_parameters *p, unsigned w, unsigned h, unsigned factor)
{
    uint64_t x = 0, y = 0;
    // 缺省没有裁剪。
    // 出现标志时必须同时读取四个边界。
    if (cubee_bits_read(b,1)) {
        x = cubee_ue(b);
        x = (x+cubee_ue(b))*2;
        y = cubee_ue(b);
        y = (y+cubee_ue(b))*2*factor;
    }
    // 拒绝零尺寸和超过硬件预算的尺寸。
    // 转为十六位前先确认范围。
    if (b->invalid || x >= w || y >= h || w-x > 4096 || h-y > 4096) return -ENOTSUP;
    p->width = (uint16_t)(w-x);
    p->height = (uint16_t)(h-y);
    return 0;
}

// 本机 AVC 只发布 Baseline。按 pic_order_cnt_type 跳过对应可选字段。
// 跳过有符号值时只关心码字长度，不需要恢复符号和数值。
// 字段跳过次序遵循 Baseline SPS 语法。
// 其他档位有额外色度和缩放表字段，不能按此布局继续。
static int cubee_avc_sps(struct cubee_bits *b, struct cubee_parameters *p)
{
    if (cubee_bits_read(b,8) != 66) return -ENOTSUP;
    cubee_bits_read(b,16);
    if (cubee_ue(b) > 31 || cubee_ue(b) > 12) return -EBADMSG;
    // 不同 POC 模式决定后续字段长度。
    // 类型二没有额外顺序计数字段。
    unsigned type = cubee_ue(b);
    if (!type) {
        if (cubee_ue(b) > 12) return -EBADMSG;
    } else if (type == 1) {
        cubee_bits_read(b,1);
        cubee_ue(b);
        cubee_ue(b);
        // 循环数来自外部流。
        // 先检查标准字段上限，再消费对应的偏移项。
        unsigned cycle = cubee_ue(b);
        if (cycle > 255) return -EBADMSG;
        while (cycle--) cubee_ue(b);
    } else if (type != 2) return -EBADMSG;
    cubee_ue(b);
    cubee_bits_read(b,1);
    // 宽高均为减一编码。
    // 为后续加一和乘以十六保留安全范围。
    unsigned width = cubee_ue(b), height = cubee_ue(b);
    if (width > 511 || height > 511) return -ENOTSUP;
    // 场编码的一个宏块对代表两行宏块。
    unsigned factor = 2-cubee_bits_read(b,1);
    if (factor == 2) cubee_bits_read(b,1);
    cubee_bits_read(b,1);
    return cubee_crop(b,p,(width+1)*16,(height+1)*16*factor,factor);
}

// HEVC Main 8 位 4:2:0。多层码流按标志跳过各层的可选档位信息。
// 采集侧已经检查当前 NAL 所属层，初始化块仍从真实 SPS 提取尺寸。
// 只接受主档位与实际 8 位深度。
// 子层数量不影响顶层画面尺寸。
static int cubee_hevc_sps(struct cubee_bits *b, struct cubee_parameters *p)
{
    cubee_bits_read(b,4);
    unsigned layers = cubee_bits_read(b,3);
    cubee_bits_read(b,1);
    if (layers > 6 || (cubee_bits_read(b,8)&31) != 1) return -ENOTSUP;
    cubee_bits_read(b,32);
    cubee_bits_read(b,32);
    cubee_bits_read(b,24);
    // 先读取所有子层标志，再按标志读取后续 profile 和 level。
    // 保留位也占用输入空间。
    unsigned flags[7] = {0};
    for (unsigned i = 0; i < layers; ++i) flags[i] = cubee_bits_read(b,2);
    if (layers) cubee_bits_read(b,2*(8-layers));
    for (unsigned i = 0; i < layers; ++i) {
        // 完整子层档位包括约束标志。
        // 拆成多个固定宽度读取防止超长移位。
        if (flags[i]&2) {
            cubee_bits_read(b,32);
            cubee_bits_read(b,32);
            cubee_bits_read(b,24);
        }
        if (flags[i]&1) cubee_bits_read(b,8);
    }
    // 色度格式一对应 4:2:0。
    // 其他格式会改变裁剪单位。
    if (cubee_ue(b) > 15 || cubee_ue(b) != 1) return -ENOTSUP;
    unsigned w = cubee_ue(b), h = cubee_ue(b);
    if (cubee_crop(b,p,w,h,1)) return -ENOTSUP;
    if (cubee_ue(b) || cubee_ue(b) || b->invalid) return -ENOTSUP;
    return 0;
}

// 输入参数集不带起始码。禁止在未取得有效尺寸时创建视频轨道。
// 回放也从参数集恢复尺寸，不依赖可能已经损坏的 tkhd 字段。
// SPS 的最小长度只保证可以开始解析。
// 完整性仍由具体编码的字段检查决定。
int cubee_parameters_check(struct cubee_parameters *p)
{
    if (p->kind != CUBEE_FRAME_H264 && p->kind != CUBEE_FRAME_H265) return -ENOTSUP;
    bool hevc = p->kind == CUBEE_FRAME_H265;
    if (p->len[1] < 4 || p->len[1] > 4096 || p->len[2] < (hevc ? 3 : 2) ||
        p->len[2] > 4096 || (hevc && (p->len[0] < 3 || p->len[0] > 4096))) return -EBADMSG;
    struct cubee_bits b = {0};
    // 防竞争字节不属于原始语法。
    // 跳过后重新开始统计连续零数。
    unsigned zeros = 0;
    for (unsigned i = hevc ? 2 : 1; i < p->len[1]; ++i) {
        uint8_t byte = p->data[1][i];
        if (zeros >= 2 && byte == 3) { zeros = 0; continue; }
        zeros = byte ? 0 : zeros+1;
        b.data[b.limit/8] = byte;
        b.limit += 8;
    }
    // 返回成功时尺寸来自已验证的 SPS。
    // 调用者仍持有原始参数集字节，供视频解码器使用。
    return hevc ? cubee_hevc_sps(&b,p) : cubee_avc_sps(&b,p);
}
