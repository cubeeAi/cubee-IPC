// 单通道区域合同，主控与媒体进程共用几何判定和有界的 CCP1 编解码。
// 配置按值复制，清空通道与关闭后保留选区在回读时可区分。
#ifndef CUBEE_ZONES_H
#define CUBEE_ZONES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 坐标为完整画面的万分比，边界 10000 表示图像末端。
enum { CUBEE_ZONE_SCALE = 10000, CUBEE_ZONE_COUNT = 4, CUBEE_ZONE_POINTS = 8,
       CUBEE_ZONE_OP = 7, CUBEE_ZONE_LIMIT = 512 };
struct cubee_point { uint16_t x, y; }; // 轴方向分别向右、向下，原点是左上角。
// 矩形使用左上、右下两个顶点，多边形隐式闭合。
struct cubee_region {
    uint8_t count; // 闭合边不额外占一个顶点。
    struct cubee_point points[CUBEE_ZONE_POINTS];
};
// present 为假时必须是空且未启用的配置。
struct cubee_zone_list {
    bool present, enabled; // 空数组、停用但保留、启用分别对应 00、10、11。
    uint8_t count;
    struct cubee_region regions[CUBEE_ZONE_COUNT];
};
struct cubee_zones {
    struct cubee_zone_list privacy, detection;
};

// 验证所有顶点，包括暂时禁用的选区。矩形与多边形均不允许零面积。
bool cubee_zone_valid(const struct cubee_zone_list *, bool privacy);
// 边界视作区内，先扣除隐私，再取侦测多边形的并集。
bool cubee_zone_contains(const struct cubee_zones *, unsigned x, unsigned y);
// 只比较生效的遮挡。禁用时编辑保留矩形不需要中断当前画面。
bool cubee_privacy_equal(const struct cubee_zones *, const struct cubee_zones *);
// 按硬件两像素对齐并外扩，返回裁剪到当前输入尺寸的半开区间。
void cubee_zone_pixels(const struct cubee_region *, unsigned width, unsigned height,
                       unsigned *left, unsigned *top, unsigned *right, unsigned *bottom);
// 调用方提供至少 CUBEE_ZONE_LIMIT 字节。协议只编码有效项，无结构体填充。
// 失败返回零长度或负 errno，解码失败不更改输出。
size_t cubee_zones_encode(const struct cubee_zones *, uint8_t *data);
int cubee_zones_decode(struct cubee_zones *, const uint8_t *data, size_t size);
#endif
