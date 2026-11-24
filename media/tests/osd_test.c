// 主机运行真实 OSD 执行器，MPI 替身只捕获调用和注入失败。
// 测试验证实际派生像素、两个 Region 的生命周期和输入边界。
// 不打开 SDK/设备，不包含真实采集媒体，也不连接平台。
// 故障发生在 create/set_bmp/attach/detach/destroy 的不同阶段。
// 每次失败之后检查已取得资源仍可回收，不能销毁外部所有者。
// 可选 PPM 预览只合成当前字模与品牌，用于主机视觉核查。
// 原始字节断言独立于预览解码器，能发现两者同时采用错误位序的情况。
// 生成器和 C 执行器均使用相同 CLUT，但测试还核对 SVG 已知色块坐标。
// 跨模式回滚通过重放原模式验证，不依赖直接改内部资源标志。
#include "device_osd.h"
#include "cubee_device_control.h"
#include "ss_mpi_region.h"
#include "ss_mpi_venc.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 两项固定状态分别表示时间和品牌；复制缓冲只存在于主机测试。
static int cubee_test_created[2], cubee_test_attached[2], cubee_test_uploads[2], cubee_test_calls;
static unsigned char cubee_test_pixels[2][448 * 36 / 2];
static ot_rgn_attr cubee_test_attrs[2];
static ot_rgn_chn_attr cubee_test_positions[2];
// 生产代码查询实际编码尺寸，测试依次提供两个板级输出档位。
static unsigned cubee_test_video_width = 1280, cubee_test_video_height = 720;
// cubee_test_fail_kind 为五种 SDK 阶段；错误只触发一次，后续回滚可再次调用。
static int cubee_test_fail_kind, cubee_test_fail_id;

// cubee_test_failure 在状态修改之前注入错误，模拟 SDK 拒绝本次请求。
// cubee_test_calls 还用来证明损坏载荷在接触任何硬件之前就被拒绝。
static int cubee_test_failure(int kind, unsigned id)
{
    // 故障触发时不修改模拟资源，才能检查生产所有权标志的恢复顺序。
    // 计数包含所有模拟 MPI 调用，无效请求必须保持原计数。
    cubee_test_calls++;
    if (cubee_test_fail_kind == kind && cubee_test_fail_id == (int)id) {
        cubee_test_fail_kind = 0;
        return 1;
    }
    return 0;
}

// ss_mpi_rgn_create 捕获画布与 CLUT，重复占用已有句柄必须失败。
// 测试不接管外部已创建句柄，避免清理路径误删别人的 Region。
int ss_mpi_rgn_create(unsigned id, const ot_rgn_attr *attr)
{
    // 验证操作仅涉及约定的两个句柄，不可因模式值扩展任意资源。
    // 检查真实生产填入的属性，而不是测试自行准备一份相同的期望位图。
    assert(id < 2 && attr->type == OT_RGN_OVERLAY);
    assert(attr->attr.overlay.pixel_format == OT_PIXEL_FORMAT_ARGB_CLUT4);
    assert(attr->attr.overlay.canvas_num == 2 && attr->attr.overlay.clut[0] == 0);
    assert(attr->attr.overlay.size.width == (id ? 136U : 448U));
    assert(attr->attr.overlay.size.height == (id ? 48U : 36U));
    if (cubee_test_failure(1, id) || cubee_test_created[id]) return -1;
    // 保存创建时的完整公开属性，后续提交必须采用完全相同的宽高。
    // 指针值不保留；结构中只有固定大小的颜色和尺寸数据。
    cubee_test_attrs[id] = *attr;
    cubee_test_created[id] = 1;
    return 0;
}

// ss_mpi_rgn_destroy 仅允许销毁已经解绑且归当前测试状态的资源。
// 故障时保持创建事实，执行器需要在下一轮继续承担清理责任。
int ss_mpi_rgn_destroy(unsigned id)
{
    assert(id < 2 && cubee_test_created[id] && !cubee_test_attached[id]);
    // 销毁失败保留 cubee_test_created；后续关闭应重试销毁而不是重新解绑。
    // 先前 assert 已排除仍然附着时错误 destroy 的顺序问题。
    if (cubee_test_failure(5, id)) return -1;
    cubee_test_created[id] = 0;
    return 0;
}

// ss_mpi_rgn_set_bmp 同步复制借用，确保执行器并未只发送空白图像。
// 字节数按本次固定 Region 尺寸计算，不能越过测试复制缓冲。
int ss_mpi_rgn_set_bmp(unsigned id, const ot_bmp *bmp)
{
    assert(id < 2 && cubee_test_created[id] && bmp->pixel_format == OT_PIXEL_FORMAT_ARGB_CLUT4);
    assert(bmp->width == cubee_test_attrs[id].attr.overlay.size.width);
    assert(bmp->height == cubee_test_attrs[id].attr.overlay.size.height && bmp->data);
    if (cubee_test_failure(2, id)) return -1;
    // 每次提交立即复制借用数据，避免下一秒修改同一数组影响比较基准。
    // 品牌画布更小，复制长度按当前 Region 计算，不读取数组尾部垃圾。
    memcpy(cubee_test_pixels[id], bmp->data, bmp->width * bmp->height / 2);
    // 上传次数用来核对静态品牌复用，内容比较则单独验证时间秒位变化。
    // 两个判断互补，不能只检查函数被调用就认定像素正确。
    cubee_test_uploads[id]++;
    return 0;
}

// ss_mpi_venc_get_chn_attr 为水印位置查询提供测试选定的 VENC0 输出尺寸。
int ss_mpi_venc_get_chn_attr(int channel, ot_venc_chn_attr *attr)
{
    assert(channel == 0 && attr);
    attr->venc_attr.pic_width = cubee_test_video_width;
    attr->venc_attr.pic_height = cubee_test_video_height;
    return TD_SUCCESS;
}

// ss_mpi_rgn_attach_to_chn 检查同一个 VENC0、偶数坐标和透明度。
// 先上传再绑定是首次成像约束，静态 logo 后续不需要重复上传。
int ss_mpi_rgn_attach_to_chn(unsigned id, const ot_mpp_chn *channel, const ot_rgn_chn_attr *attr)
{
    assert(id < 2 && cubee_test_created[id] && !cubee_test_attached[id] && cubee_test_uploads[id]);
    assert(channel->mod_id == OT_ID_VENC && channel->dev_id == 0 && channel->chn_id == 0);
    assert(attr->is_show && attr->type == OT_RGN_OVERLAY);
    // 品牌锚点距右边 172 px、底边 66 px，时间锚点不随编码分辨率移动。
    assert(attr->attr.overlay_chn.point.x == (id ? (int)cubee_test_video_width - 172 : 20));
    assert(attr->attr.overlay_chn.point.y == (id ? (int)cubee_test_video_height - 66 : 20));
    assert(attr->attr.overlay_chn.fg_alpha == 255 && attr->attr.overlay_chn.bg_alpha == 255);
    assert(attr->attr.overlay_chn.layer == id);
    if (cubee_test_failure(3, id)) return -1;
    // 附着成功才更新位置和事实，故障时生产代码必须仍保留创建责任。
    // 位置信息随后用于真实提交图像的合成预览。
    cubee_test_positions[id] = *attr;
    cubee_test_attached[id] = 1;
    return 0;
}

// ss_mpi_rgn_detach_from_chn 不允许失败后提前清除附着事实。
// 两个 Region 的清理独立，一个错误不应该阻止另一个尝试释放。
int ss_mpi_rgn_detach_from_chn(unsigned id, const ot_mpp_chn *channel)
{
    assert(id < 2 && cubee_test_attached[id] && channel->chn_id == 0);
    // 清理错误注入发生在 cubee_test_attached 清零前，模拟 SDK 未接受解绑。
    // 下次清理必须重发这一动作，不能只销毁仍被绑定的资源。
    if (cubee_test_failure(4, id)) return -1;
    cubee_test_attached[id] = 0;
    return 0;
}

// cubee_test_apply 用完整受限时间载荷调用生产入口，不直接改执行器内部状态。
// 固定数组同时验证新模式字节不会被旧 CLOCK 当成文本。
static int cubee_test_apply(void **state, unsigned mode, const char *time)
{
    // 输入缓冲采用正式协议的三十二字节上限，模式和文本一次性传入。
    // 本地测试没有任意指针、字体名或传感器配置字段。
    unsigned char input[32] = {(unsigned char)mode};
    size_t size = time ? strlen(time) : 0;
    assert(size < sizeof(input));
    // 不发送 C 字符串终止符；长度是协议的实际字节数。
    // 关闭时不附带文本，即使旧模式曾显示时间也不遗留载荷。
    if (size) memcpy(input + 1, time, size);
    return cubee_osd_apply(state, CUBEE_DEVICE_OSD, input, size + 1);
}

// cubee_test_preview 把实际 SDK 收到的 CLUT4 位图合成到纯色 720p 画布。
// 没有摄像内容；颜色按调色板 alpha 合成，便于观察黑描边和透明区域。
// 预览输出限于调用者显式给出的本地路径，失败使测试失败。
static void cubee_test_preview(const char *path)
{
    // PPM 是主机测试产物，只在命令行明确给出路径时写入。
    // 正常 CTest 不接收路径，因此不会生成或保存任何图像文件。
    FILE *out = fopen(path, "wb");
    assert(out && fprintf(out, "P6\n1280 720\n255\n") > 0);
    for (int y = 0; y < 720; y++) {
        for (int x = 0; x < 1280; x++) {
            // 固定灰底仅帮助观察透明白字与描边，不冒充摄像头画面。
            // 各像素独立计算，测试预览不申请固件端整帧缓冲。
            unsigned char rgb[3] = {48, 56, 64};
            for (unsigned id = 0; id < 2; id++) {
                int left = cubee_test_positions[id].attr.overlay_chn.point.x;
                int top = cubee_test_positions[id].attr.overlay_chn.point.y;
                unsigned width = cubee_test_attrs[id].attr.overlay.size.width;
                unsigned height = cubee_test_attrs[id].attr.overlay.size.height;
                // 先检查裁剪范围再计算无符号偏移，防止负坐标转成巨大索引。
                // Region 之外不读取未提交的数据，仍保持纯色背景。
                if (x < left || y < top || (unsigned)(x-left) >= width || (unsigned)(y-top) >= height) continue;
                unsigned pixel = (unsigned)(y-top) * width + (unsigned)(x-left);
                unsigned index = (cubee_test_pixels[id][pixel/2] >> (pixel%2 ? 4 : 0)) & 15;
                // 使用创建时实际收到的调色板，颜色不会绕过生产量化逻辑。
                // 透明索引 alpha 为零，应保持背景而不是绘制一块黑底。
                uint32_t argb = cubee_test_attrs[id].attr.overlay.clut[index];
                unsigned alpha = argb >> 24;
                for (unsigned c = 0; c < 3; c++) {
                    // ARGB 数值按位提取，与主机/ARM 内存端序无关。
                    // 合成计算最大为 65025+65025，在 unsigned 范围内有界。
                    unsigned color = (argb >> (16-c*8)) & 255;
                    rgb[c] = (unsigned char)((color*alpha + rgb[c]*(255-alpha))/255);
                }
            }
            assert(fwrite(rgb, 1, 3, out) == 3);
        }
    }
    assert(fclose(out) == 0);
}

// main 依次验证三态、动态秒更新、旧命令以及每个 SDK 阶段失败。
// 所有图像与日期均为人工输入，不把此测试当作板端显示验收。
int main(int argc, char **argv)
{
    void *state = NULL;
    // 示例日期仅作为测试输入，实际设备由 Go 提供当前带时区的文本。
    // 最开始没有状态对象，幂等关闭也不能为了空状态分配一套 Region。
    const char *time = "2026-11-18 16:15:32";
    assert(cubee_test_apply(&state, 0, NULL) == 0 && state == NULL && cubee_test_calls == 0);
    // 无效年月日、小时范围、模式和携带多余字节的关闭均不能访问 SDK。
    assert(cubee_test_apply(&state, 3, time) == -EINVAL);
    assert(cubee_test_apply(&state, 0, time) == -EINVAL);
    assert(cubee_test_apply(&state, 1, "2026-02-29 16:15:32") == -EINVAL);
    assert(cubee_test_apply(&state, 1, "2026-11-18 24:15:32") == -EINVAL);
    assert(cubee_test_apply(&state, 1, "2026-11-18 00:15:32 AM") == -EINVAL);
    assert(cubee_test_apply(&state, 1, "2026-11-18 04:15:32 XX") == -EINVAL);
    assert(cubee_test_apply(&state, 1, NULL) == -EINVAL && cubee_test_calls == 0 && state == NULL);
    // 完整开启后必须两层都附着，不能只画时间但声称品牌模式成功。
    // 后续上传计数和图像比较都以这个真实生产调用为基准。
    assert(cubee_test_apply(&state, 2, time) == 0 && cubee_test_attached[0] && cubee_test_attached[1]);
    // 品牌包含两种颜色和透明像素，不能用单色占位文字代替原 SVG。
    unsigned colors[16] = {0};
    for (size_t i = 0; i < 136*48/2; i++) {
        colors[cubee_test_pixels[1][i] >> 4]++;
        colors[cubee_test_pixels[1][i] & 15]++;
    }
    assert(colors[0] && colors[2] && colors[3] && colors[4]);
    // SDK drawline 用 color << (4 * (x % 2))，偶数像素必须放低半字节。
    // 原 SVG 在全局 1222/1223,674 相邻像素分别为青/蓝，独立核对实际原始字节。
    assert(cubee_test_pixels[1][(20*136+114)/2] == 0x43);

    // 只有全部品牌颜色验证通过才生成可选预览，空白图片无法掩盖失败。
    // 预览不跳过后续模式与故障回归。
    if (argc == 2) cubee_test_preview(argv[1]);
    unsigned char before[sizeof(cubee_test_pixels[0])];
    // 时间画布使用同一块应用内存，必须复制旧像素而不是只存旧指针。
    // 改一秒即可验证动态字模组合，品牌上传次数应该不随之增加。
    memcpy(before, cubee_test_pixels[0], sizeof(before));
    assert(cubee_test_apply(&state, 2, "2026-11-18 16:15:33") == 0);
    assert(cubee_test_uploads[1] == 1 && cubee_test_uploads[0] == 2 && memcmp(before, cubee_test_pixels[0], sizeof(before)));
    // 十二小时格式仍使用同一时间 Region，切换到仅时间必须释放品牌。
    assert(cubee_test_apply(&state, 1, "2026-11-18 04:15:32 PM") == 0 && cubee_test_attached[0] && !cubee_test_created[1]);
    assert(cubee_test_apply(&state, 0, NULL) == 0 && !cubee_test_created[0] && !cubee_test_created[1]);
    // 旧版 CLOCK 非空只显示时间，不能因新状态结构默认附带品牌。
    // 随后空旧命令也通过同一清理路径释放全部已创建对象。
    assert(cubee_osd_apply(&state, CUBEE_DEVICE_CLOCK, (const unsigned char *)time, 19) == 0);
    assert(cubee_test_attached[0] && !cubee_test_attached[1]);
    assert(cubee_osd_apply(&state, CUBEE_DEVICE_CLOCK, NULL, 0) == 0);
    cubee_osd_release(state);
    // 从品牌模式切仅时间时，先隐藏品牌后时间上传失败；重放旧模式必须恢复两层。
    state = NULL;
    assert(cubee_test_apply(&state, 2, time) == 0);
    cubee_test_fail_kind = 2;
    cubee_test_fail_id = 0;
    assert(cubee_test_apply(&state, 1, time) == -EIO && !cubee_test_created[1]);
    assert(cubee_test_apply(&state, 2, time) == 0 && cubee_test_attached[0] && cubee_test_attached[1]);
    cubee_osd_release(state);
    // 仅时间切品牌时 attach 失败，回滚不能留下已经创建的隐藏品牌句柄。
    state = NULL;
    assert(cubee_test_apply(&state, 1, time) == 0);
    cubee_test_fail_kind = 3;
    cubee_test_fail_id = 1;
    assert(cubee_test_apply(&state, 2, time) == -EIO);
    assert(cubee_test_apply(&state, 1, time) == 0 && cubee_test_attached[0] && !cubee_test_created[1]);
    cubee_osd_release(state);
    // 创建、上传和绑定分别在两层注入错误；退出不得泄漏已取得的另一层。
    for (int kind = 1; kind <= 3; kind++) {
        for (int id = 0; id < 2; id++) {
            // 每个失败阶段从全新对象开始，不能借用上一轮残留资源通过检查。
            // release 使用生产退出入口，必须清掉本轮所有部分初始化。
            state = NULL;
            cubee_test_fail_kind = kind;
            cubee_test_fail_id = id;
            assert(cubee_test_apply(&state, 2, time) == -EIO);
            cubee_osd_release(state);
            assert(!cubee_test_created[0] && !cubee_test_created[1] && !cubee_test_attached[0] && !cubee_test_attached[1]);
        }
    }
    // 关闭失败后下一次关闭继续重试，不因清理标志提前清零而遗留水印。
    for (int kind = 4; kind <= 5; kind++) {
        for (int id = 0; id < 2; id++) {
            state = NULL;
            assert(cubee_test_apply(&state, 2, time) == 0);
            cubee_test_fail_kind = kind;
            cubee_test_fail_id = id;
            assert(cubee_test_apply(&state, 0, NULL) == -EIO);
            assert(cubee_test_apply(&state, 0, NULL) == 0);
            cubee_osd_release(state);
            assert(!cubee_test_created[0] && !cubee_test_created[1] && !cubee_test_attached[0] && !cubee_test_attached[1]);
        }
    }
    // 4M 输出的品牌仍贴右下角，不能沿用 720p 的固定坐标。
    state = NULL;
    cubee_test_video_width = 2560;
    cubee_test_video_height = 1440;
    assert(cubee_test_apply(&state, 2, time) == 0);
    assert(cubee_test_attached[0] && cubee_test_attached[1]);
    cubee_osd_release(state);
    cubee_test_video_width = 1280;
    cubee_test_video_height = 720;

    // 外部已持有句柄零时，失败实例不能在 release 时销毁它。
    state = NULL;
    // 在执行器之外预占句柄，模拟另一个所有者仍在使用该 Region。
    // create 失败实例即使分配了应用状态，也不拥有这个外部句柄。
    cubee_test_created[0] = 1;
    assert(cubee_test_apply(&state, 2, time) == -EIO);
    cubee_osd_release(state);
    assert(cubee_test_created[0] && !cubee_test_created[1]);
    return 0;
}
