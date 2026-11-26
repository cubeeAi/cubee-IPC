// 采用配套 B051 SDK 明确支持的 CLUT4，保留透明及品牌颜色。
// 时间 Region 0 和静态品牌 Region 1 都绑定同一个 VENC0。
// Go 直播和 TF 录像共享这条完整 H.264 AU，无需重复绘制或重编码。
// 所有调用来自唯一属性服务线程；实时视频回调不持这里的状态。
// 源 SVG 及离线转换脚本入仓库，派生数组仅生成到构建目录。
// 设备不解析 SVG、不安装字体，也不打开第二个采集/编码通道。
// 模式载荷与时间格式必须先完整验证，之后才能分配或访问 SDK。
// 两个 Region 独立登记创建与绑定所有权，失败不会清除别人句柄。
// 部分执行失败由上层配置事务恢复旧模式，启动失败则关闭本实例。
// bitmap 的借用仅覆盖同步 set_bmp 调用，状态数组不交给 SDK 释放。
#include "device_osd.h"
#include "cubee_device_control.h"
#include "cubee_osd_assets.h"
#include "ss_mpi_region.h"
#include "ss_mpi_venc.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 尺寸与 1280x720 SVG 对应，均满足当前 SDK 的偶数宽高与坐标要求。
// 时区和 AM/PM 字符会改变实际文本长度，时间画布留出固定上限。
// 局部画布只覆盖小区域，不能为水印申请整帧 MMZ。
enum { CUBEE_CLOCK_WIDTH = 448, CUBEE_CLOCK_HEIGHT = 36,
       CUBEE_LOGO_WIDTH = 136, CUBEE_LOGO_HEIGHT = 48 };

// cubee_osd_state 只保存当前实例资源及可复用时间位图。
// 静态品牌直接借用只读生成数组，每秒不重复上传。
struct cubee_osd_state {
    // created 在 create 成功后置位，attached 在 attach 成功后置位。
    // 解绑失败不能清除 attached，否则下一轮会丢失清理责任。
    int created[2], attached[2];
    // 主路与副路使用各自的 VENC 目标与固定句柄，不共享 Region 所有权。
    // 实例的通道在分配时冻结，后续每秒刷新使用同一组固定 Region 句柄。
    unsigned channel;
    // CLUT4 两像素一字节，8064 字节自有时间画布不会随输入增大。
    unsigned char clock[CUBEE_CLOCK_WIDTH * CUBEE_CLOCK_HEIGHT / 2];
};

// cubee_number 仅用于已验证为 ASCII 数字的受限日期子串。
// 范围在调用端检查，不从输入读取未终止的 C 字符串。
static unsigned cubee_number(const unsigned char *p, size_t n)
{
    // 输入子串最多四位，范围完全小于 unsigned 上限。
    // 调用者已检查字符，减去 ASCII 零不会发生无符号下溢。
    unsigned result = 0;
    for (size_t i = 0; i < n; i++) {
        result = result * 10 + (unsigned)(p[i] - '0');
    }
    return result;
}

// cubee_time_valid 检查完整日期及小时制，任意 NUL/控制字符都被拒绝。
// 十二小时格式必须带 AM/PM；月份和闰日也不能越界。
// UTC 转换在 Go 完成，这里不访问设备时区或修改系统时钟。
static int cubee_time_valid(const unsigned char *text, size_t length)
{
    if (!text || (length != 19 && length != 22)) {
        return 0;
    }
    // 标点按固定下标检查，不接受任意长度日期、尾部时区或 UTF-8 文本。
    // 日期与时间字段都完整包含在已经核对的 19/22 字节借用范围内。
    for (size_t i = 0; i < 19; i++) {
        unsigned char separator = i == 4 || i == 7 ? '-' : i == 10 ? ' ' : i == 13 || i == 16 ? ':' : 0;
        if (separator ? text[i] != separator : text[i] < '0' || text[i] > '9') {
            return 0;
        }
    }
    // 月份先检查再索引 days，不能让未受信任下标访问数组之外。
    // 这里仅验证公历范围，不推断该文本属于任何具体时区。
    unsigned year = cubee_number(text, 4), month = cubee_number(text + 5, 2);
    unsigned day = cubee_number(text + 8, 2), hour = cubee_number(text + 11, 2);
    static const unsigned char days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (!year || !month || month > 12 || !day || cubee_number(text + 14, 2) > 59 ||
        cubee_number(text + 17, 2) > 59) {
        return 0;
    }
    // 公历世纪规则必须同时检查四年、百年与四百年边界。
    // SDK 只接收已经合法的文本，不承担日期容错或自动滚月。
    unsigned leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (day > (unsigned)days[month - 1] + (unsigned)(month == 2 && leap)) {
        return 0;
    }
    // 无后缀使用二十四小时制，带后缀的十二小时制禁止零点数字 00。
    // 秒范围已收紧到 0..59，不接受外部注入的未解析闰秒文本。
    if (length == 19) {
        return hour < 24;
    }
    return hour >= 1 && hour <= 12 && text[19] == ' ' &&
           (text[20] == 'A' || text[20] == 'P') && text[21] == 'M';
}

// cubee_clock_draw 从源 SVG 的字模组合文本，背景始终透明。
// 四分之一像素进位避免每个字符独立取整引起累计宽度漂移。
// 相邻字模的透明边界不覆盖已有像素，白字与黑描边均保留。
static int cubee_clock_draw(struct cubee_osd_state *s, const unsigned char *text, size_t length)
{
    // 每次从透明画布开始，旧 AM/PM 或长文本尾部不能残留在下一帧。
    // 位图归本状态独占，调用线程串行，所以清零不会和 SDK 借用并发。
    memset(s->clock, 0, sizeof(s->clock));
    // 查找和偏移使用同一个字符数组对象，不依赖编译器合并字符串常量。
    // C 指针相减必须在同一对象内完成，不能以相同字面值保证合法。
    static const char characters[] = CUBEE_OSD_CHARACTERS;
    unsigned advance = 0;
    for (size_t i = 0; i < length; i++) {
        const char *glyph = strchr(characters, text[i]);
        if (!glyph || text[i] == 0) {
            return -EINVAL;
        }
        // 字符索引只来自固定白名单，不能由载荷直接选择任意数组偏移。
        // 最大进位先与固定画布比较，避免 ARM 上索引越界。
        size_t index = (size_t)(glyph - characters);
        unsigned left = advance / 4;
        if (left + 32 > CUBEE_CLOCK_WIDTH) {
            return -EOVERFLOW;
        }
        // 每张字模固定 32x36，排列顺序由同一生成头文件定义。
        // 数组以 CLUT4 存储，不在实时控制线程解压或申请堆图像。
        const unsigned char *tile = cubee_osd_glyphs + index * 32 * 36 / 2;
        for (unsigned y = 0; y < 36; y++) {
            for (unsigned x = 0; x < 32; x++) {
                // SDK 低四位表示左像素，奇偶像素分别取低/高半字节。
                // 行宽是偶数，跨行不会带入上一行的半个像素。
                unsigned source = y * 32 + x;
                unsigned color = (tile[source / 2] >> (source % 2 ? 4 : 0)) & 15;
                if (color == 0) {
                    continue;
                }
                // 仅替换当前目标半字节，邻接像素和前一字模内容继续保留。
                // 非零像素包含描边 alpha，不能只复制纯白前景丢掉可读性。
                unsigned target = y * CUBEE_CLOCK_WIDTH + left + x;
                unsigned shift = target % 2 ? 4 : 0;
                s->clock[target / 2] = (unsigned char)((s->clock[target / 2] & ~(15U << shift)) |
                                                       (color << shift));
            }
        }
        advance += cubee_osd_advances[index];
    }
    return 0;
}

// cubee_region_hide 先解绑再销毁，只操作登记在本对象的资源。
// SDK 失败保留标志以便回滚/退出重试，不把失败隐藏成已关闭。
static int cubee_region_hide(struct cubee_osd_state *s, unsigned id)
{
    // 通道来自内部媒体编排，请求只提供时间及显示模式。
    // 尚未创建的 Region 可以幂等隐藏，不发出错误的外部 destroy。
    ot_mpp_chn channel = {OT_ID_VENC, 0, (td_s32)s->channel};
    if (s->attached[id]) {
        // 主路用 0/1，副路 VENC2 用 2/3，解绑只操作本状态实际创建的层。
        if (ss_mpi_rgn_detach_from_chn(id + s->channel, &channel) != TD_SUCCESS) {
            return -EIO;
        }
        // 只有 SDK 明确成功才撤销绑定事实，失败保留给下次清理重试。
        // 解绑成功但销毁失败时，后续可以直接从销毁步骤继续。
        s->attached[id] = 0;
    }
    if (s->created[id]) {
        if (ss_mpi_rgn_destroy(id + s->channel) != TD_SUCCESS) {
            return -EIO;
        }
        s->created[id] = 0;
    }
    return 0;
}

// cubee_region_show 首次先提交位图再绑定，避免显示未初始化画布。
// 只有时间画布每秒更新；品牌已绑定后直接保留静态 SDK 位图。
// 调色板 alpha 来自生成素材，前背景全局 alpha 不额外降低透明度。
static int cubee_region_show(struct cubee_osd_state *s, unsigned id)
{
    // id 仅来自内部 0/1 分支，画布和坐标不由请求扩展。
    // 136x48 品牌画布从原 SVG 位置裁剪，保留字样及两色方块。
    unsigned width = id ? CUBEE_LOGO_WIDTH : CUBEE_CLOCK_WIDTH;
    unsigned height = id ? CUBEE_LOGO_HEIGHT : CUBEE_CLOCK_HEIGHT;
    if (!s->created[id]) {
        ot_rgn_attr attr = {0};
        attr.type = OT_RGN_OVERLAY;
        attr.attr.overlay.pixel_format = OT_PIXEL_FORMAT_ARGB_CLUT4;
        attr.attr.overlay.size.width = width;
        attr.attr.overlay.size.height = height;
        attr.attr.overlay.canvas_num = 2;
        // 调色板恰有十六项，包含透明索引与白/黑/青/蓝边缘级别。
        // 只复制公开颜色数值，不按生成器结构布局直接传递内存。
        memcpy(attr.attr.overlay.clut, cubee_osd_palette, sizeof(cubee_osd_palette));
        if (ss_mpi_rgn_create(id + s->channel, &attr) != TD_SUCCESS) {
            return -EIO;
        }
        // 创建成功后立即登记所有权，后续上传或绑定失败也不会失去清理入口。
        // create 失败不置位，防止相同句柄已被别人占用时误清理。
        s->created[id] = 1;
    }
    // 时间每次重新上传；品牌已经绑定后跳过，避免每秒浪费 SDK 带宽。
    // 品牌上传失败尚未 attached，下一次会重试而不是误用空画布。
    if (id == 0 || !s->attached[id]) {
        // set_bmp 同步借用已打包的自有数组，不传递 SVG 或字体文件。
        // 返回失败时旧绑定/创建标志仍保留，便于事务回滚。
        ot_bmp bitmap = {0};
        bitmap.pixel_format = OT_PIXEL_FORMAT_ARGB_CLUT4;
        bitmap.width = width;
        bitmap.height = height;
        // 静态数组和 clock 的寿命都覆盖同步 API 调用，不留栈上临时像素。
        // SDK 接口的 void 指针不代表可转移所有权，外层不会 free 静态数组。
        bitmap.data = id ? (void *)cubee_osd_logo : s->clock;
        if (ss_mpi_rgn_set_bmp(id + s->channel, &bitmap) != TD_SUCCESS) {
            return -EIO;
        }
    }
    if (!s->attached[id]) {
        ot_mpp_chn channel = {OT_ID_VENC, 0, (td_s32)s->channel};
        ot_rgn_chn_attr attr = {0};
        attr.is_show = TD_TRUE;
        attr.type = OT_RGN_OVERLAY;
        // 时间原点 20,20 包含四像素字模保护区，实际文字锚点仍是 SVG 的 24,48。
        // 品牌沿用源裁剪框的右、下边距，按真实 VENC 尺寸定位。
        attr.attr.overlay_chn.point.x = 20;
        attr.attr.overlay_chn.point.y = 20;
        if (id) {
            ot_venc_chn_attr video = {0};
            // 实际编码通道决定右下品牌的位置，缩小画面时从新的边缘重新计算。
            if (ss_mpi_venc_get_chn_attr(s->channel, &video) != TD_SUCCESS ||
                video.venc_attr.pic_width < width + 36 || video.venc_attr.pic_height < height + 18) {
                return -EIO;
            }
            attr.attr.overlay_chn.point.x = (td_s32)(video.venc_attr.pic_width - width - 36);
            attr.attr.overlay_chn.point.y = (td_s32)(video.venc_attr.pic_height - height - 18);
        }
        attr.attr.overlay_chn.layer = id;
        attr.attr.overlay_chn.bg_alpha = 255;
        attr.attr.overlay_chn.fg_alpha = 255;
        if (ss_mpi_rgn_attach_to_chn(id + s->channel, &channel, &attr) != TD_SUCCESS) {
            return -EIO;
        }
        s->attached[id] = 1;
    }
    return 0;
}

// cubee_osd_apply_channel 保留 CLOCK 的旧时间/清除语义，新增操作不重用旧载荷。
// off 不创建任何新对象，并尝试清理两层，不能只清掉时间留下品牌。
// 两层非原子 SDK 调用的局部失败必须上报，旧配置由 Go 事务恢复。
int cubee_osd_apply_channel(void **state, unsigned channel, unsigned operation,
                            const unsigned char *input, size_t length)
{
    if (!state || (length && !input)) {
        return -EINVAL;
    }
    // 旧命令的空载荷清除显示，新命令必须明确携带模式，二者不能混淆。
    // 先确定兼容语义，再检查完整时间文本，因此不会部分消费损坏请求。
    unsigned mode;
    if (operation == CUBEE_DEVICE_CLOCK) {
        mode = length ? 1 : 0;
    } else if (operation == CUBEE_DEVICE_OSD && length) {
        mode = input[0];
        // 模式字节只在 length 非零分支读取，随后文本仍由同一次调用同步借用。
        // 长度减一之前已检查，不能出现 size_t 下溢。
        input++;
        length--;
    } else {
        return -EINVAL;
    }
    if (mode > 2 || (mode == 0 ? length != 0 : !cubee_time_valid(input, length))) {
        return -EINVAL;
    }
    // 外部载荷已经全部验证，之后的任何分配或 SDK 调用才有执行依据。
    // 状态由调用者持有，错误时也不能直接抹掉旧对象或其所有权标志。
    struct cubee_osd_state *s = *state;
    if (mode == 0) {
        if (!s) {
            return 0;
        }
        // 两层关闭均尝试执行，单一 Region 错误不能阻止另一层释放。
        // 只要任何一层失败整项失败，不能因另一层成功而回报已关闭。
        int brand = cubee_region_hide(s, 1);
        int clock = cubee_region_hide(s, 0);
        return brand ? brand : clock;
    }
    if (!s) {
        s = calloc(1, sizeof(*s));
        if (!s) {
            return -ENOMEM;
        }
        // 分配完成立即交给外层持有，后续局部失败仍由原后端退出回收。
        // 不给每秒更新创建新状态或累积 SDK Region。
        // 调用者在第一次应用时绑定这个对象，此后只能传相同通道。
        s->channel = channel;
        *state = s;
    }
    // 仅时间模式先撤下旧品牌，切换失败时旧模式可通过同一入口重放。
    // 两种非关闭模式始终需要合法的时间，单独 logo 模式没有隐式入口。
    int result = cubee_clock_draw(s, input, length);
    if (!result && mode == 1) {
        result = cubee_region_hide(s, 1);
    }
    if (!result) {
        result = cubee_region_show(s, 0);
    }
    if (!result && mode == 2) {
        result = cubee_region_show(s, 1);
    }
    return result;
}

// cubee_osd_apply 保留主路调用入口，直播副路经独立状态调用同一渲染器。
int cubee_osd_apply(void **state, unsigned operation, const unsigned char *input, size_t length)
{
    // 原属性接口始终使用主路，测试与旧调用者无需传额外通道参数。
    return cubee_osd_apply_channel(state, 0, operation, input, length);
}

// cubee_osd_release 在控制线程退出后清理自己创建的两个 Region。
// 一个句柄失败不跳过另一个，最终 SYS 退出仍属于后端外层责任。
void cubee_osd_release(void *opaque)
{
    struct cubee_osd_state *s = opaque;
    if (!s) {
        return;
    }
    // 后创建的品牌先退出，再处理时间，符合通常逆序释放规则。
    // 外层只会在控制线程 join 后调用，因此不会与秒级绘制并发释放。
    for (unsigned i = 2; i > 0; i--) {
        // 按同一个实例的编码通道释放，其他视频的相同层位仍能保留。
        int result = cubee_region_hide(s, i - 1);
        if (result) {
            fprintf(stderr, "OSD region %u cleanup failed (%d)\n", i - 1, result);
        }
    }
    // 此处只释放应用自己的状态，不释放由 SDK 拥有的 canvas 或静态字模。
    // 若 SDK 清理失败已经记录，SYS/VENC 的最终回收仍由媒体后端完成。
    free(s);
}
