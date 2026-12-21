// 云端保存用户选择的坐标和顺序，实际硬件外扩只发生在 VPSS 配置阶段。
// JSON 接入和本地重启共用解析器，不能把损坏的隐私策略当成默认关闭。
#include "state.h"

// 坐标必须是 JSON 非负整数，缩窄至协议字段前检查整型上界。
static bool cubee_point_read(yyjson_val *v, const char *x, const char *y, struct cubee_point *out)
{
    // 矩形角点和多边形顶点只在字段名上有差异。
    // 统一拒绝字符串、负值和浮点值，避免取整后改变遮挡范围。
    yyjson_val *a = yyjson_obj_get(v,x), *b = yyjson_obj_get(v,y);
    if (!yyjson_is_uint(a) || !yyjson_is_uint(b) || yyjson_get_uint(a)>CUBEE_ZONE_SCALE ||
        yyjson_get_uint(b)>CUBEE_ZONE_SCALE) return false;
    *out = (struct cubee_point){yyjson_get_uint(a),yyjson_get_uint(b)}; // 10000 是合法的末端边界。
    return true;
}

// 两种区域的外层字段相同，但矩形绝不能接收 points 形式或忽略未知端点。
static bool cubee_region_read(yyjson_val *v, struct cubee_region *r, bool privacy)
{
    if (privacy) {
        r->count = 2; // 两个对角点保留用户顺序，由几何检查拒绝颠倒的矩形。
        return CUBEE_KEYS(v,"x1","y1","x2","y2") &&
            cubee_point_read(v,"x1","y1",&r->points[0]) && cubee_point_read(v,"x2","y2",&r->points[1]);
    }
    // 多边形隐式闭合，不能把末尾重复首点自动删掉。
    // 先限制数组长度，再用下标访问固定顶点槽。
    yyjson_val *points = yyjson_obj_get(v,"points"), *point;
    if (!CUBEE_KEYS(v,"points") || !yyjson_is_arr(points) || yyjson_arr_size(points)>CUBEE_ZONE_POINTS)
        return false;
    size_t i,n;
    yyjson_arr_foreach(points,i,n,point) {
        if (!CUBEE_KEYS(point,"x","y") || !cubee_point_read(point,"x","y",&r->points[i])) return false;
        ++r->count; // 只统计已读齐的点，最小点数在闭合检查前验证。
    }
    return true;
}

// 通道号在合同内但本板没有时返回 UNSUPPORTED。重复通道属于格式错误。
// 暂存整份数组并验证几何，任何错误都保留原选区。
int cubee_regions_read(yyjson_val *rows, struct cubee_zones *zones, bool privacy)
{
    // 物模型容纳 0～15 通道，单板可用性在格式校验通过后判断。
    if (!yyjson_is_arr(rows) || yyjson_arr_size(rows)>16) return -EINVAL;
    unsigned seen = 0; // 每一位表示一条通道记录，禁止后项覆盖前项。
    struct cubee_zone_list next = {0}; // 整份空数组清除记录，与显式关闭的回读不同。
    yyjson_val *row;
    size_t i,n;
    yyjson_arr_foreach(rows,i,n,row) {
        yyjson_val *ch = yyjson_obj_get(row,"channel"), *on = yyjson_obj_get(row,"enabled");
        yyjson_val *regions = yyjson_obj_get(row,"regions"), *region;
        // 通道号必须在构造位图之前限制上界。
        // 缺失 regions 不能当成清除遮挡，enabled 也不能用整数代替。
        if (!CUBEE_KEYS(row,"channel","enabled","regions") || !yyjson_is_uint(ch) ||
            yyjson_get_uint(ch)>15 || !yyjson_is_bool(on) || !yyjson_is_arr(regions) ||
            yyjson_arr_size(regions)>CUBEE_ZONE_COUNT) return -EINVAL;
        unsigned bit = 1u << yyjson_get_uint(ch); // 此处位移量不超过 15。
        if (seen & bit) return -EINVAL;
        seen |= bit;
        // 每个通道从空的顶点计数开始，避免两个列表共用未清理的数组。
        struct cubee_zone_list list = {.present=true,.enabled=yyjson_get_bool(on)};
        size_t j,m;
        yyjson_arr_foreach(regions,j,m,region) {
            if (!cubee_region_read(region,&list.regions[j],privacy)) return -EINVAL;
            ++list.count; // 损坏的区域使整个属性失败，不保留其它部分。
        }
        if (!cubee_zone_valid(&list,privacy)) return -EINVAL; // 与媒体进程共用同一几何校验。
        if (bit==1) next = list; // 只暂存本板通道，不能代替其他通道接受写入。
    }
    if (seen>1) return -ENOTSUP; // 任一非零通道存在时整份拒绝。
    // 仅替换当前属性，另一份仍须参与后续有效范围计算。
    if (privacy) zones->privacy = next;
    else zones->detection = next;
    return 0;
}

// 输出从已校验的快照生成。关闭后保留的矩形、多边形及空数组都可原样回读。
// 顶点按输入顺序输出，不能排序或额外插入闭合顶点。
bool cubee_regions_write(yyjson_mut_doc *d, yyjson_mut_val *obj, const struct cubee_zones *z, bool privacy)
{
    const struct cubee_zone_list *l = privacy ? &z->privacy : &z->detection;
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(d,obj,privacy ? "privacyZones" : "detectionZones");
    if (!rows || !l->present) return rows != NULL; // 未配置时仍需上报空数组。
    // 所有子节点交给同一 JSON 文档管理。
    // 任一分配失败由上层丢弃整个文档，不能写出截断策略。
    yyjson_mut_val *row = yyjson_mut_arr_add_obj(d,rows);
    if (!row || !yyjson_mut_obj_add_uint(d,row,"channel",0) ||
        !yyjson_mut_obj_add_bool(d,row,"enabled",l->enabled)) return false;
    // 关闭时也输出原有区域，保留重新开启后的坐标。
    yyjson_mut_val *regions = yyjson_mut_obj_add_arr(d,row,"regions");
    if (!regions) return false;
    for (unsigned i=0; i<l->count; ++i) {
        const struct cubee_region *r = &l->regions[i]; // 顺序同时决定对应的硬件遮挡层。
        yyjson_mut_val *v = yyjson_mut_arr_add_obj(d,regions);
        if (!v) return false;
        if (privacy) {
            // 只写入归一化的原始端点，防止重启和重复保存导致外扩累积。
            if (!yyjson_mut_obj_add_uint(d,v,"x1",r->points[0].x) ||
                !yyjson_mut_obj_add_uint(d,v,"y1",r->points[0].y) ||
                !yyjson_mut_obj_add_uint(d,v,"x2",r->points[1].x) ||
                !yyjson_mut_obj_add_uint(d,v,"y2",r->points[1].y)) return false;
        } else {
            // 每个多边形独立闭合，不能把多个区域合并成一条折线。
            yyjson_mut_val *points = yyjson_mut_obj_add_arr(d,v,"points");
            if (!points) return false;
            for (unsigned j=0; j<r->count; ++j) {
                yyjson_mut_val *p = yyjson_mut_arr_add_obj(d,points);
                if (!p || !yyjson_mut_obj_add_uint(d,p,"x",r->points[j].x) ||
                    !yyjson_mut_obj_add_uint(d,p,"y",r->points[j].y)) return false;
            }
        }
    }
    return true;
}
