// 区域运算只处理已校验的万分比整数。算法与 SDK、JSON 解析和画面分辨率无关。
#include "cubee_zones.h"
#include <errno.h>

// 有向面积的符号决定点位于直线哪一边。单个坐标差不超过一万，
// 两个乘积相减在有符号 32 位范围内，不能用无符号坐标直接相减。
static int cubee_side(struct cubee_point a, struct cubee_point b, struct cubee_point p)
{
    return (b.x-a.x)*(p.y-a.y) - (b.y-a.y)*(p.x-a.x);
}

// 判断是否落入两点构成的闭合包围盒。矩形直接使用，线段还须由调用者检查共线。
static bool cubee_between(struct cubee_point a, struct cubee_point b, struct cubee_point p)
{
    return (p.x-a.x)*(p.x-b.x) <= 0 && (p.y-a.y)*(p.y-b.y) <= 0;
}

// 除通常的相交外，还拒绝非相邻边的 T 形接触和共线重叠。
// 只比较符号，不对两个有向面积再做乘法。
static bool cubee_intersects(struct cubee_point a, struct cubee_point b,
                             struct cubee_point c, struct cubee_point d)
{
    int x = cubee_side(a,b,c), y = cubee_side(a,b,d); // CD 两端相对 AB 的方向。
    int u = cubee_side(c,d,a), v = cubee_side(c,d,b); // 反向检查避免把延长线相交误判为线段相交。
    // 有向面积为零可能仅是延长线上的点。
    // 四个端点都需检查，以覆盖长边内完全包含短边的情形。
    if (!x && cubee_between(a,b,c)) return true;
    if (!y && cubee_between(a,b,d)) return true;
    if (!u && cubee_between(c,d,a)) return true;
    if (!v && cubee_between(c,d,b)) return true;
    // 排除端点后，仅两对端点都严格分居另一条线两侧时才相交。
    return x && y && u && v && ((x > 0) != (y > 0)) && ((u > 0) != (v > 0));
}

// 允许凹多边形。同直线相邻边只能向前延伸，不允许回折覆盖前一条边。
// 最多八个顶点，检查所有非相邻边对也有固定上界。
static bool cubee_polygon(const struct cubee_point *p, unsigned n)
{
    int area = 0; // 两倍有向面积，八项累加仍不超过八亿。
    for (unsigned i = 0; i < n; ++i) {
        unsigned end = (i+1)%n; // 末点到首点的闭合边也参加检查。
        struct cubee_point a = p[i], b = p[end], c = p[(i+2)%n];
        if (a.x == b.x && a.y == b.y) return false; // 也拒绝显式重复首点。
        // 回折时中间的 b 会落到 ac 包围盒以外。
        if (!cubee_side(a,b,c) && !cubee_between(a,c,b)) return false;
        area += a.x*b.y - a.y*b.x; // 鞋带公式不依赖凸性。
        for (unsigned j = i+2; j < n; ++j) { // 跳过当前边、下一边以及已比较过的边对。
            // 首尾共用第一个端点，只在相邻边的回折检查中处理。
            if ((j+1)%n != i && cubee_intersects(a,b,p[j],p[(j+1)%n])) return false;
        }
    }
    return area != 0; // 允许顺时针和逆时针。
}

// 先校验数量和坐标，后续几何运算才可以依赖固定数组和整数范围。
bool cubee_zone_valid(const struct cubee_zone_list *list, bool privacy)
{
    // present 表示 JSON 中是否包含通道记录。
    // 空列表可以暂存，但启用后不能歧义地解释为全画面或空画面。
    if (!list || list->count > CUBEE_ZONE_COUNT || (!list->present && list->count) ||
        (list->enabled && !list->count)) return false;
    for (unsigned i = 0; i < list->count; ++i) {
        const struct cubee_region *r = &list->regions[i];
        // 即使关闭选区也要检查，避免下次单独开启时引入损坏的几何。
        if (privacy ? r->count != 2 : r->count < 3 || r->count > CUBEE_ZONE_POINTS) return false;
        const struct cubee_point *p = r->points;
        for (unsigned j = 0; j < r->count; ++j)
            if (p[j].x > CUBEE_ZONE_SCALE || p[j].y > CUBEE_ZONE_SCALE) return false;
        if (privacy) {
            if (p[0].x >= p[1].x || p[0].y >= p[1].y) return false; // 坐标必须有序，不能静默对调端点。
        } else if (!cubee_polygon(p,r->count)) return false;
    }
    return true;
}

// 水平射线穿过顶点时只统计一侧的边，避免重复翻转。
// 相交方向由有向面积和边的纵向方向确定，不用浮点除法。
static bool cubee_inside(const struct cubee_region *r, struct cubee_point p)
{
    bool inside = false; // 从外部开始，每次真正穿越边界时反转奇偶性。
    for (unsigned i = 0; i < r->count; ++i) {
        struct cubee_point a = r->points[i], b = r->points[(i+1)%r->count];
        int cross = cubee_side(a,b,p);
        if (!cross && cubee_between(a,b,p)) return true; // 先收下落在水平边或顶点上的目标。
        // 只取纵坐标跨越射线的边，水平方向的边在此自然跳过。
        // 纵向方向决定面积符号，只有交点严格位于目标右侧才计数。
        if ((a.y > p.y) != (b.y > p.y) && (cross > 0) == (b.y > a.y)) inside = !inside;
    }
    return inside;
}

// 隐私区域即使在关闭侦测选区时仍有效，两个独立开关不能互相覆盖。
bool cubee_zone_contains(const struct cubee_zones *z, unsigned x, unsigned y)
{
    if (x > CUBEE_ZONE_SCALE || y > CUBEE_ZONE_SCALE) return false; // 在坐标缩窄前排除补边和异常框。
    struct cubee_point p = {x,y};
    // 矩形边界计入隐私，隐私与侦测共边时该点一定被排除。
    if (z->privacy.enabled)
        for (unsigned i = 0; i < z->privacy.count; ++i) {
            const struct cubee_point *v = z->privacy.regions[i].points;
            if (cubee_between(v[0],v[1],p)) return false;
        }
    if (!z->detection.enabled) return true; // 关闭侦测选区时使用其余整幅画面。
    for (unsigned i = 0; i < z->detection.count; ++i)
        if (cubee_inside(&z->detection.regions[i],p)) return true; // 并集只让一次观察通过一次。
    return false;
}

// 仅比较有效坐标，不能把编译器填充字节或空槽位当作硬件变化。
bool cubee_privacy_equal(const struct cubee_zones *a, const struct cubee_zones *b)
{
    if (a->privacy.enabled != b->privacy.enabled) return false;
    if (!a->privacy.enabled) return true; // 关闭期间编辑保留区域不使待发封面过期。
    // 矩形的顺序决定硬件层号，即使部分重叠也逐项比较。
    if (a->privacy.count != b->privacy.count) return false;
    for (unsigned i = 0; i < a->privacy.count; ++i)
        for (unsigned j = 0; j < 2; ++j) {
            struct cubee_point p = a->privacy.regions[i].points[j], q = b->privacy.regions[i].points[j];
            if (p.x != q.x || p.y != q.y) return false;
        }
    return true;
}

// 1440p 实测，32 个源像素等于最小封面上的四个像素，隔离缩放边缘。
// 左上向下取偶，右下向上取偶。先判断饱和再做减法，避免贴边时下溢。
static unsigned cubee_boundary(unsigned value, unsigned extent, bool upper)
{
    // 右下端是排他边界，向上取整才能容纳最后一个被选中的像素。
    // 输入尺寸使用板上采集宽高，乘积在 32 位范围内。
    unsigned pixel = (value*extent + (upper ? CUBEE_ZONE_SCALE-1 : 0))/CUBEE_ZONE_SCALE;
    if (!upper) return pixel > 32 ? (pixel-32) & ~1u : 0;
    unsigned end = (pixel+33) & ~1u; // 32 像素余量加一后清除低位，相当于向上取偶。
    return end < extent ? end : extent; // 最大坐标表示图像末端，不再增加一个像素。
}

// 调用者传入本板采集分辨率，不能使用任意一路编码器的输出尺寸。
void cubee_zone_pixels(const struct cubee_region *r, unsigned width, unsigned height,
                       unsigned *left, unsigned *top, unsigned *right, unsigned *bottom)
{
    *left = cubee_boundary(r->points[0].x,width,false);
    *top = cubee_boundary(r->points[0].y,height,false);
    *right = cubee_boundary(r->points[1].x,width,true);
    *bottom = cubee_boundary(r->points[1].y,height,true);
}

// 版本一仅处理物理通道零。每组先放标志和区域数，再逐个给出顶点数和小端坐标。
// 一次提交完整的两组，避免接收半份配置时丢失另一组的隐私约束。
size_t cubee_zones_encode(const struct cubee_zones *z, uint8_t *data)
{
    if (!z || !data || !cubee_zone_valid(&z->privacy,true) || !cubee_zone_valid(&z->detection,false)) return 0;
    // 六字节是版本、通道和两个列表头。按两组都使用最多顶点保守计算。
    _Static_assert(6+2*CUBEE_ZONE_COUNT*(1+CUBEE_ZONE_POINTS*4) <= CUBEE_ZONE_LIMIT, "CCP1 zones");
    size_t n = 0;
    data[n++] = 1; // 载荷版本独立于外层 CCP1 标记。
    data[n++] = 0; // 本板唯一的物理通道，码流档位不占通道号。
    for (int i = 0; i < 2; ++i) {
        const struct cubee_zone_list *l = i ? &z->detection : &z->privacy; // 固定顺序，先隐私后侦测。
        data[n++] = l->present | (l->enabled << 1); // 高六位留空，保留未配置与显式关闭的区别。
        data[n++] = l->count;
        for (unsigned j = 0; j < l->count; ++j) {
            const struct cubee_region *r = &l->regions[j];
            data[n++] = r->count; // 不发送未使用的顶点，接收端按此数检查剩余长度。
            for (unsigned k = 0; k < r->count; ++k) {
                struct cubee_point p = r->points[k];
                // 前面的变长字段不保证双字节对齐，按轴逐字节写入。
                data[n++] = p.x;
                data[n++] = p.x >> 8;
                data[n++] = p.y;
                data[n++] = p.y >> 8;
            }
        }
    }
    return n;
}

// 未知标志、尾部多余字节、长度不足或任一组非法都拒绝整条命令。
// 先在栈上完成解析，最后一步才替换调用者的值。
int cubee_zones_decode(struct cubee_zones *out, const uint8_t *data, size_t n)
{
    // 最小报文也要含两个空列表头。只接受已定义的版本和通道。
    if (!out || !data || n < 6 || n > CUBEE_ZONE_LIMIT || data[0] != 1 || data[1]) return -EINVAL;
    struct cubee_zones z = {0}; // 清零未使用区域，解码不继承旧坐标。
    size_t at = 2; // 已检查版本和物理通道。
    for (int i = 0; i < 2; ++i) {
        struct cubee_zone_list *l = i ? &z.detection : &z.privacy;
        if (n-at < 2 || data[at] > 3) return -EINVAL; // 不忽略保留位，防止误读新协议。
        l->present = data[at] & 1;
        l->enabled = data[at++] & 2;
        l->count = data[at++];
        if (l->count > CUBEE_ZONE_COUNT) return -EINVAL; // 先限制数组下标，再读取变长记录。
        for (unsigned j = 0; j < l->count; ++j) {
            struct cubee_region *r = &l->regions[j];
            if (at == n) return -EINVAL; // 区域数不能保证顶点计数字节存在。
            r->count = data[at++];
            // 一对坐标占四字节，只有整个区域都在报文内才开始读取。
            if (r->count > CUBEE_ZONE_POINTS || n-at < 4u*r->count) return -EINVAL;
            for (unsigned k = 0; k < r->count; ++k, at+=4) {
                r->points[k].x = data[at] | (data[at+1]<<8);
                r->points[k].y = data[at+2] | (data[at+3]<<8);
            }
        }
        if (!cubee_zone_valid(l,!i)) return -EINVAL; // 第一组为矩形，第二组还需检查闭合边。
    }
    if (at != n) return -EINVAL; // 不接受第二条命令或补齐字节。
    *out = z;
    return 0;
}
