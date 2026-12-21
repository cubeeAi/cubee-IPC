#ifndef CUBEE_DETECTION_CPU_H
#define CUBEE_DETECTION_CPU_H

#include <stddef.h>
#include <stdint.h>

// 三个目标类别依次占低三位，第四位请求同一帧上的移动侦测。
enum { CUBEE_OBJECT_MASK = 7, CUBEE_MOTION_MASK = 8 };

// 相邻网格点相隔 8 个亮度像素，保留最大的 32 个区域用于跨帧关联。
enum { CUBEE_MOTION_WIDTH = 80, CUBEE_MOTION_HEIGHT = 45, CUBEE_MOTION_REGIONS = 32 };

// cubee_motion_region 保存闭区间边界和轨迹起点；两倍中心坐标保留半格精度。
struct cubee_motion_region {
    unsigned char left, top, right, bottom;
    unsigned char origin_x2, origin_y2;
    signed char polarity; // 轮廓主要变亮、变暗或混合时分别取 1、-1、0。
    uint16_t cells;
    unsigned char hold; // 最近两次观察内有足够位移才继续上报。
};

// cubee_motion 由单个分析工作者拥有。固定工作区避免在控制线程栈上放置整张标记网格。
// 帧不连续时调用者清零 ready，下一次取样同时丢弃旧亮度基线和区域轨迹。
struct cubee_motion {
    // 零初始化表示全画面参与。排除点既不能参与投票也不能提供邻域亮度参考。
    unsigned char excluded[CUBEE_MOTION_WIDTH * CUBEE_MOTION_HEIGHT];
    unsigned char previous[CUBEE_MOTION_WIDTH * CUBEE_MOTION_HEIGHT];
    unsigned char changed[CUBEE_MOTION_WIDTH * CUBEE_MOTION_HEIGHT]; // 先存局部差分掩码，再由连通分析消费。
    int16_t delta[CUBEE_MOTION_WIDTH * CUBEE_MOTION_HEIGHT];
    uint16_t queue[CUBEE_MOTION_WIDTH * CUBEE_MOTION_HEIGHT]; // 连通区域每个网格最多入队一次。
    struct cubee_motion_region regions[CUBEE_MOTION_REGIONS];
    unsigned count, sensitivity;
    int ready;
};

struct cubee_zones;
// 初始化或更换选区时重建网格，旧轨迹和亮度不能参与第一次比较。
void cubee_motion_zones(struct cubee_motion *state, const struct cubee_zones *zones);

// cubee_motion_sample 从 640×360 的亮度平面采样；调用者保证 stride 足以覆盖每行。
// 首帧仅更新基线；返回 0、1、2 分别表示未确认、已确认移动和已确认强移动。
int cubee_motion_sample(struct cubee_motion *state, const unsigned char *yplane, size_t stride,
                        unsigned sensitivity);

// cubee_detections_selected 在候选容量检查前应用目标掩码和 0..100 灵敏度。
int cubee_detections_selected(const float *head, unsigned mask, unsigned sensitivity,
                              unsigned char *out, size_t *length);

// cubee_detections_scored 使用人、车、宠物三个百分制下限；调用方提供至少 332 字节。
// v3 结果为 12 字节头与最多 32 个十字节框，最后一个字节为原模型分数的整数百分值。
int cubee_detections_scored(const float *head, unsigned mask, const unsigned char floors[3],
                            unsigned char *out, size_t *length);

// 已校验的 B051 OM 固定使用 640 方形输入和 84×8400 浮点输出，加载时也要核对描述符。
enum { CUBEE_DETECT_ANCHORS = 8400 };

// cubee_detection_pack_nv21 读取 640×360 的两块独立借用平面，各自步幅至少 640 字节。
// dst 是调用方独占的 3×640×640 字节 BGR 输入，上下灰边已在装载模型时填为 114。
// 函数只覆盖有效图像的 360 行；调用结束后即可归还 VPSS 帧。
void cubee_detection_pack_nv21(const unsigned char *yplane, size_t ystride,
                               const unsigned char *vuplane, size_t vustride, unsigned char *dst);

// cubee_detections 解析完整模型输出，写入调用方提供的至少 300 字节 CCP1 结果缓冲。
// 调用方预填版本和时钟，函数只写框数及有效框；成功时 length 包含 12 字节结果头。
// 超出候选或输出容量返回 -EOVERFLOW，此时调用方须丢弃整帧结果。
int cubee_detections(const float *head, unsigned char *out, size_t *length);

#endif
