// 固定 OM 的 CPU 预处理和后处理只借用调用方缓冲，不依赖 VPSS 或 ACL 的生命周期。
#include "detection_cpu.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

// cubee_sat 将定点色彩转换结果饱和到无符号字节，暗部负值不能回绕成亮色。
static unsigned char cubee_sat(int x)
{
    return (unsigned char)(x < 0 ? 0 : (x > 255 ? 255 : x));
}

void cubee_detection_pack_nv21(const unsigned char *yplane, size_t ystride,
                               const unsigned char *vuplane, size_t vustride, unsigned char *dst)
{
    // 设备映射按行连续拷贝，色彩运算在固定的栈缓冲中进行。
    unsigned char yrow[640], vurow[640], rows[3][640]; // 转换所需工作区为 3200 字节，与帧数无关。
    for (unsigned y = 0; y < 360; y++) {
        memcpy(yrow, yplane + y * ystride, sizeof(yrow)); // 映射允许包含行尾填充，只取可见像素。
        // NV21 的两个相邻亮度行共用同一行 V/U，跳过各平面独立的行尾填充。
        if (!(y & 1))
            memcpy(vurow, vuplane + (y / 2) * vustride, sizeof(vurow));
        for (unsigned x = 0; x < 640; x += 2) {
            int cr = vurow[x] - 128, cb = vurow[x + 1] - 128; // NV21 首字节为 V，色差中心为 128。
            // 同一对水平像素共享色差项；保留 BT.601 有限范围的整数系数和取整顺序。
            int blue = 516 * cb, green = -100 * cb - 208 * cr, red = 409 * cr;
            for (unsigned k = 0; k < 2; k++) {
                int l = 298 * ((int)yrow[x + k] - 16) + 128; // 加半个量化单位后再右移八位。
                rows[0][x + k] = cubee_sat((l + blue) >> 8);
                rows[1][x + k] = cubee_sat((l + green) >> 8);
                rows[2][x + k] = cubee_sat((l + red) >> 8);
            }
        }
        // 连续写回三个模型平面；只在装载模型时初始化的上下灰边不参与逐帧拷贝。
        for (unsigned p = 0; p < 3; p++)
            memcpy(dst + p * 640 * 640 + (140 + y) * 640, rows[p], sizeof(rows[p]));
    }
}

// cubee_box 临时保存模型空间的中心和宽高，细类在抑制重叠框时仍有用途。
struct cubee_box {
    float x, y, w, h, score; // 坐标在 640 方形模型平面内，尚未撤销补边。
    unsigned label;               // 保持 COCO 细类以区分同类抑制和跨细类抑制。
};
// cubee_box_order 以置信度降序确定保留优先级；同分时不对浮点数作整数差值。
static int cubee_box_order(const void *a, const void *b)
{
    float x = ((const struct cubee_box *)a)->score, y = ((const struct cubee_box *)b)->score;
    return (x < y) - (x > y); // 完全同分的两个候选仍比较为相等。
}

// COCO 的六个细类映射为人、车、宠物。空槽用于同时跳过预筛平面和拒绝全类复核结果。
// 表尾停在最后一个目标细类；更大编号仍参与全类分数竞争，但都没有产品事件编号。
static const unsigned char cubee_targets[] = {
    [0] = 1,                       // 人
    [2] = 2, [5] = 2, [7] = 2,     // 轿车、公交、卡车
    [15] = 3, [16] = 3             // 猫、狗
};

// cubee_overlap 只在同一产品类别内部判断重叠。相邻的猫和狗仍可能是两个个体。
static int cubee_overlap(const struct cubee_box *a, const struct cubee_box *b)
{
    if (cubee_targets[a->label] != cubee_targets[b->label])
        return 0;
    float w = fminf(a->x + a->w / 2, b->x + b->w / 2) - fmaxf(a->x - a->w / 2, b->x - b->w / 2);
    float h = fminf(a->y + a->h / 2, b->y + b->h / 2) - fmaxf(a->y - a->h / 2, b->y - b->h / 2);
    if (w <= 0 || h <= 0) // 相切或分离的框交集面积为零。
        return 0;
    // 交并比用面积相乘比较阈值。退化框和没有正交集的情况在求比值前排除。
    float inter = w * h, total = a->w * a->h + b->w * b->h - inter;
    return total > 0 && (a->label == b->label ? inter > 0.45f * total : inter >= 0.85f * total);
}

// 坐标按原图归一化到 0..10000，可直接用于规则判断。仅元数据离开此进程。
static void cubee_coordinate(unsigned char *out, float x, float limit)
{
    // 裁剪越过图外的框后再量化，保留端点 10000 用于画面右边缘和下边缘。
    unsigned v = (unsigned)lroundf(fminf(fmaxf(x, 0), limit) * 10000.0f / limit);
    out[0] = (unsigned char)v;
    // 坐标使用两个小端字节，避免跨进程依赖结构体的布局。
    out[1] = (unsigned char)(v >> 8);
}
// cubee_candidate 仅复核至少有一个白名单分数达到阈值的位置。head 指向该位置的 cx，
// 相邻通道相隔完整的 8400 个位置。全类按原始顺序扫描，同分时保留较小类别编号。
static int cubee_candidate(const float *head, struct cubee_box *box)
{
    float score = 0;
    unsigned cls = 0; // 调用前已有至少一个有效分数达到当前门限，所以必能更新此槽。
    for (unsigned k = 0; k < 80; k++) {
        float s = head[(4 + k) * CUBEE_DETECT_ANCHORS]; // 前四个平面保留给框几何。
        if (s > score) {
            cls = k;
            score = s;
        }
    }
    // 最高分若来自其他类别，整框丢弃。浮点 NaN 不会在前一步成为最高分。
    if (cls >= sizeof(cubee_targets) || !cubee_targets[cls] || score > 1)
        return 0;
    *box = (struct cubee_box){head[0], head[CUBEE_DETECT_ANCHORS], head[2 * CUBEE_DETECT_ANCHORS],
                              head[3 * CUBEE_DETECT_ANCHORS], score, cls};
    // 先排除非有限坐标与退化框，再占用有界候选槽。
    return isfinite(box->x) && isfinite(box->y) && isfinite(box->w) && isfinite(box->h) &&
           box->w > 0 && box->h > 0;
}

// cubee_motion_sample 用相邻帧同位置的亮度差确认画面移动，首次采样仅建立基线。
int cubee_motion_sample(struct cubee_motion *s, const unsigned char *yplane, size_t stride,
                        unsigned sensitivity)
{
    int16_t delta[80 * 45];
    int sum = 0;
    for (unsigned y = 0; y < 45; y++) {
        const unsigned char *row = yplane + (8 * y + 4) * stride;
        for (unsigned x = 0; x < 80; x++) {
            unsigned i = y * 80 + x;
            unsigned char value = row[8 * x + 4];
            // 只保留降采样亮度；没有图像通过控制 socket 离开媒体服务。
            delta[i] = (int)value - s->previous[i];
            s->previous[i] = value;
            sum += delta[i];
        }
    }
    if (!s->ready) {
        s->ready = 1;
        return 0;
    }
    // 扣除整帧共同亮度偏移，避免均匀曝光跳变被计作局部移动。
    int shift = sum / (80 * 45);
    int noise = 30 - (int)sensitivity / 5;
    unsigned changed = 0;
    for (unsigned i = 0; i < 80 * 45; i++)
        changed += abs(delta[i] - shift) >= noise;
    // 灵敏度越高，像素变化幅度和所需变化面积都越小。
    unsigned area = 180 - sensitivity * 3 / 2;
    // 两倍触发面积作为本次移动的强证据，供自动模式决定是否需要连续确认。
    return changed >= 2 * area ? 2 : (changed >= area);
}

// 旧空载荷协议和独立模型验收仍使用三类、50% 的基准门限。
int cubee_detections(const float *v, unsigned char *out, size_t *length)
{
    return cubee_detections_selected(v, CUBEE_OBJECT_MASK, 50, out, length);
}

// cubee_filter_detections 先按产品类别预筛，再核对全类最高分和获胜类别自己的门槛。
// v3 每框附带向下取整的百分制分数，供录像线程分别判断新建与接续。
static int cubee_filter_detections(const float *v, unsigned mask, const float thresholds[4],
                                   int scored, unsigned char *out, size_t *length)
{
    const unsigned stride = scored ? 10 : 9; // 步幅同时约束下一框起点与最终发送长度。
    // 探测每个类别平面的一段连续分数，避免在每个位置来回跳读六个大平面。
    enum { block = 48 }; // 每个平面连续读 192 字节，整帧只需复用一组命中标志。
    _Static_assert(CUBEE_DETECT_ANCHORS % block == 0, "incomplete detection score block"); // 整除约束确保最后一个分块也能读取完整的连续平面。
    struct cubee_box boxes[128]; // 在栈上保存排序前的候选，场景拥挤也不会扩容。
    unsigned count = 0, kept = 0; // count 是原始候选数，kept 是抑制和裁剪后保留的框数。
    for (unsigned base = 0; base < CUBEE_DETECT_ANCHORS; base += block) {
        // 每个字节对应一个位置。等于门限也算命中，NaN 不能单独触发后续全类复核。
        unsigned char hit[block] = {0}; // 同一位置只需有一个已选细类过线，即进入全类复核。
        for (unsigned k = 0; k < sizeof(cubee_targets); k++) {
            if (!cubee_targets[k] || !(mask & (1u << (cubee_targets[k] - 1)))) // 全类复核仍会读取这些类别，预筛只需要产品类的分数。
                continue;
            const float threshold = thresholds[cubee_targets[k]]; // 猫狗共享宠物门槛，轿车、公交、卡车共享车辆门槛。
            const float *scores = v + (4 + k) * CUBEE_DETECT_ANCHORS + base; // 模型前四个平面为框几何，类别平面从偏移四开始。
            for (unsigned i = 0; i < block; i++)
                hit[i] |= scores[i] >= threshold; // 多个目标细类过阈值也只复核一次。
        }
        // 按原位置顺序收集；同分候选传给排序和 NMS 的顺序与逐位置扫描一致。
        for (unsigned i = 0; i < block; i++) {
            struct cubee_box b;
            if (!hit[i] || !cubee_candidate(v + base + i, &b) ||
                !(mask & (1u << (cubee_targets[b.label] - 1))) || b.score < thresholds[cubee_targets[b.label]]) // 预筛赢家可能被另一类反超，须再核对最终获胜类的下限。
                continue;
            if (count == 128) // 候选装不下时整帧报错，不能返回部分检测。
                return -EOVERFLOW;
            boxes[count++] = b; // 仅保留通过全类复核的候选，容量限制先于 NMS 生效。
        }
    }
    // 按置信度选框后原地压紧，写入保留前缀不会覆盖还未扫描的候选。
    qsort(boxes, count, sizeof(*boxes), cubee_box_order);
    for (unsigned i = 0; i < count; i++) {
        struct cubee_box b = boxes[i]; // 取值副本，再往数组前部压紧保留框，避免覆盖本候选。
        unsigned k = 0;
        while (k < kept && !cubee_overlap(&boxes[k], &b))
            k++;
        if (k != kept) // 已有更高分的保留框解释了这次命中。
            continue;
        if (kept == 32) // 传输固定上限由 Go 端独立复核。
            return -EOVERFLOW;
        // 前九字节布局在所有版本一致，低分接续框与普通框共用坐标裁剪和 NMS。
        unsigned char *dst = out + 12 + stride * kept; // 仅覆盖当前保留框的位置，退化框可由下一候选重用。
        dst[0] = cubee_targets[b.label]; // 线上传产品类别，COCO 细类只服务于前面的抑制判断。
        cubee_coordinate(dst + 1, b.x - b.w / 2, 640); // 原图横向未加边，宽度即模型的 640 像素。
        cubee_coordinate(dst + 3, b.y - b.h / 2 - 140,
                         360); // 逆掉上边 140 像素，否则禁区纵坐标会整体偏移。
        cubee_coordinate(dst + 5, b.x + b.w / 2, 640);
        cubee_coordinate(dst + 7, b.y + b.h / 2 - 140, 360); // 下边界同样还原到 360 行传感器画面，再转万分比。
        // 完全位于补边的框裁剪后没有面积，不能用作现场区域或越线依据。
        if ((!memcmp(dst + 1, dst + 5, 2)) || (!memcmp(dst + 3, dst + 7, 2))) // 按量化后的端点判退化，与接收方使用同一坐标精度。
            continue;
        // v3 为有效输出框逐个写分数，v2 汇总类别强证据，v1 的保留位维持为零。
        if (scored)
            dst[9] = (unsigned char)(b.score * 100.0f); // 向下取整防止模型分数因四舍五入跨过起报门槛。
        else if (out[0] == 2 && b.score >= thresholds[dst[0]] + 0.15f)
            out[3] |= (unsigned char)(1u << (dst[0] - 1)); // 仅兼容路径汇总类别强标志，不能用它表示某个具体框。
        boxes[kept++] = b; // 下一候选只与真正输出且仍有面积的框比较。
    }
    out[1] = (unsigned char)kept; // 最终数量只含通过几何与抑制校验的框。
    *length = 12 + stride * kept; // 零框仍返回真实的十二字节时钟头。
    return 0;
}

// cubee_detections_selected 为旧调用方保留连续灵敏度与三类目标统一门槛。
int cubee_detections_selected(const float *v, unsigned mask, unsigned sensitivity,
                              unsigned char *out, size_t *length)
{
    if (sensitivity > 100 || (mask & ~CUBEE_OBJECT_MASK))
        return -EINVAL;
    // 50% 精确对应已有的 0.25 分数；两端分别为 0.65 与 0.10。
    float threshold = sensitivity <= 50 ? 0.25f + (50 - sensitivity) * 0.008f
                                        : 0.25f - (sensitivity - 50) * 0.003f;
    const float thresholds[] = {0, threshold, threshold, threshold}; // 按产品编号填表，保留零号让共享筛选器可直接索引。
    return cubee_filter_detections(v, mask, thresholds, 0, out, length);
}

// cubee_detections_scored 由新请求给出每个产品类的接续下限，过低的分数不占候选槽。
int cubee_detections_scored(const float *v, unsigned mask, const unsigned char floors[3],
                            unsigned char *out, size_t *length)
{
    if ((mask & ~CUBEE_OBJECT_MASK) || floors[0] > 100 || floors[1] > 100 || floors[2] > 100) // 移动位由独立帧差算法处理，物体筛选入口只接受三个产品类别。
        return -EINVAL;
    const float thresholds[] = {0, floors[0] / 100.0f, floors[1] / 100.0f, floors[2] / 100.0f}; // 整数百分值只在进入张量比较时换算为模型分数。
    return cubee_filter_detections(v, mask, thresholds, 1, out, length);
}
