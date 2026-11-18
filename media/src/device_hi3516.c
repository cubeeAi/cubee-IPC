// 该实现只链接与 Hi3516CV610 MPP B051 配套的公开 SDK。
// 所有视频采集和编码通道仍由同一个媒体进程管理。
// 属性服务线程是本文件的唯一调用者。
// 主 H.264 取流线程不会等待 OSD 或图片网络上传。
// OSD Region 只由当前后端创建和释放。
// 创建成功后才登记所有权，部分初始化失败可在关闭时逆序清理。
// 显示采用本 SDK 明确支持的 CLUT2 像素格式。
// 位图大小固定，输入不能控制分配尺寸或任意覆盖位置。
// 字体是自有小点阵，不附带来源不明的字体二进制。
// 允许字符只覆盖时间显示，不提供任意文本绘制入口。
// 十二小时制的 AM/PM 在位图中有独立字符。
// 位图更新成功表示 SDK 接纳该显示内容，实际成像仍待板端检查。
// JPEG 抓图使用本实例 VPSS 组内的独立通道。
// 主视频通道不解绑、不改码率，也不改变观看所有权。
// JPEG 编码通道只在本次抓图期间取得。
// 额外通道创建失败不能销毁原本不属于本次的资源。
// 原始 YUV 帧只借用到 SDK 发送和释放完成。
// 编码流复制到自有响应缓冲后再归还 SDK。
// 所有等待均有显式毫秒上限，不能阻塞直到网络恢复。
// 输出保留实际帧 PTS，封面不能拿下一段画面冒充上一段。
// pack 数量和累计长度都先检查后复制。
// 任何 SDK 失败都产生非零结果，不回假图片。
// 释放失败也必须保留失败结果，不能用后续成功覆盖。
// 两版底板摄像头接口尚未证明红外灯与 IR-CUT 的控制接线。
// 灰度画面不是红外夜视已经切换的证明。
// 因此夜视操作保持明确不支持，不使用猜测 GPIO 或魔法地址。
// 配套 Hi3516 SDK 的 OSD 与 JPEG 执行器；资源只属于本媒体进程。
// 原理图未确认红外灯/IR-CUT 控制，夜视保持明确不支持，禁止猜引脚。
#define _POSIX_C_SOURCE 200809L
#include "cubee_device_control.h"
#include "sample_comm.h"
#include "ss_mpi_region.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 仅属性服务线程访问，销毁发生在该线程 join 之后。
// 每个后端拥有自己的 Region，不能清除其他实例的覆盖层。
struct cubee_device_state {
    // region 表示句柄零由本对象成功创建，失败时不能销毁别人的句柄。
    // attached 表示已经绑定 VENC0，销毁之前必须先解除这个绑定。
    // 部分初始化可保留 region 而尚未 attached，后续调用允许继续尝试。
    int region, attached;
    // CLUT2 每字节四像素，这里只有固定 2560 字节自有图像缓冲。
    // 输入文本不影响宽高、步幅或内存分配，最大绘制位置仍落在此数组内。
    unsigned char bitmap[320 * 32 / 4];
};

// 小字模为本项目直接定义的 5x7 点阵，不依赖额外字体二进制。
// 所有字符宽度固定，最大 25 字符对应 300 像素。
static const unsigned char cubee_digits[10][7] = {
    {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14},  {14, 17, 1, 2, 4, 8, 31},
    {30, 1, 1, 14, 1, 1, 30},     {2, 6, 10, 18, 31, 2, 2}, {31, 16, 16, 30, 1, 1, 30},
    {14, 16, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},   {14, 17, 17, 14, 17, 17, 14},
    {14, 17, 17, 15, 1, 1, 14}};

// 只允许固定时间文本字符，不接受任意位图、路径或布局参数。
static int cubee_glyph(unsigned char c, unsigned char rows[7])
{
    memset(rows, 0, 7);
    if (c >= '0' && c <= '9') {
        memcpy(rows, cubee_digits[c - '0'], 7);
        return 0;
    }
    if (c == ' ') {
        return 0;
    }
    if (c == '-') {
        rows[3] = 14;
        return 0;
    }
    if (c == ':') {
        rows[2] = 4;
        rows[4] = 4;
        return 0;
    }
    if (c == 'A') {
        unsigned char r[7] = {14, 17, 17, 31, 17, 17, 17};
        memcpy(rows, r, 7);
        return 0;
    }
    if (c == 'P') {
        unsigned char r[7] = {30, 17, 17, 30, 16, 16, 16};
        memcpy(rows, r, 7);
        return 0;
    }
    if (c == 'M') {
        unsigned char r[7] = {17, 27, 21, 21, 17, 17, 17};
        memcpy(rows, r, 7);
        return 0;
    }
    return -EINVAL;
}

// SDK 非零错误一律失败，不以位图准备完毕冒充编码链路已更新。
static int cubee_osd(struct cubee_device_state *s, const unsigned char *text, size_t length)
{
    if (length < 19 || length > 25) {
        return -EINVAL;
    }
    memset(s->bitmap, 0, sizeof(s->bitmap));
    for (size_t n = 0; n < length; n++) {
        unsigned char rows[7];
        if (cubee_glyph(text[n], rows)) {
            return -EINVAL;
        }
        for (unsigned y = 0; y < 7; y++)
            for (unsigned x = 0; x < 5; x++) {
                if (!(rows[y] & (1U << (4 - x)))) {
                    continue;
                }
                for (unsigned dy = 0; dy < 2; dy++)
                    for (unsigned dx = 0; dx < 2; dx++) {
                        size_t pixel = (4 + y * 2 + dy) * 320 + 4 + n * 12 + x * 2 + dx;
                        // CLUT2 每像素两位，只有前景索引 1 与背景索引 0。
                        s->bitmap[pixel / 4] |= (unsigned char)(1U << ((3 - (pixel % 4)) * 2));
                    }
            }
    }
    // Region 绑定的是主编码通道，SDK 在后续编码帧应用覆盖层。
    // 不把显示写入 JPEG 载荷或修改已有录像，历史画面不会被重绘。
    // 固定句柄只在当前后端内部使用，其他实例创建冲突将返回错误。
    ot_mpp_chn channel = {OT_ID_VENC, 0, 0};
    if (!s->region) {
        ot_rgn_attr attr = {0};
        attr.type = OT_RGN_OVERLAY;
        attr.attr.overlay.pixel_format = OT_PIXEL_FORMAT_ARGB_CLUT2;
        attr.attr.overlay.size.width = 320;
        attr.attr.overlay.size.height = 32;
        attr.attr.overlay.canvas_num = 2;
        attr.attr.overlay.clut[0] = 0xff000000;
        attr.attr.overlay.clut[1] = 0xffffffff;
        if (ss_mpi_rgn_create(0, &attr) != TD_SUCCESS) {
            return -EIO;
        }
        // 所有权只在 SDK 创建成功后登记。
        // 后续 attach 或 set_bmp 失败仍需保留这一清理责任。
        s->region = 1;
    }
    if (!s->attached) {
        ot_rgn_chn_attr attr = {0};
        attr.is_show = TD_TRUE;
        attr.type = OT_RGN_OVERLAY;
        attr.attr.overlay_chn.point.x = 16;
        attr.attr.overlay_chn.point.y = 16;
        attr.attr.overlay_chn.bg_alpha = 96;
        attr.attr.overlay_chn.fg_alpha = 255;
        if (ss_mpi_rgn_attach_to_chn(0, &channel, &attr) != TD_SUCCESS) {
            return -EIO;
        }
        s->attached = 1;
    }
    // set_bmp 调用同步借用自有位图，不向 SDK 交出可释放的堆对象。
    // 操作只有一个线程，下一次时间更新不会并发改写当前位图。
    // SDK 接纳仍不等于肉眼验收通过，实际编码显示需要实板核查。
    ot_bmp bitmap = {0};
    bitmap.pixel_format = OT_PIXEL_FORMAT_ARGB_CLUT2;
    bitmap.width = 320;
    bitmap.height = 32;
    bitmap.data = s->bitmap;
    return ss_mpi_rgn_set_bmp(0, &bitmap) == TD_SUCCESS ? 0 : -EIO;
}

// 抓图使用本进程 VPSS 组的通道 1 和独立 JPEG 编码通道 1。
// 主 H.264 通道、已有取流线程和所有观看引用保持自己的所有权。
// 每个成功取得的帧/流都先释放，随后才能停止并销毁临时通道。
static int cubee_snapshot(unsigned char *output, size_t capacity, size_t *written)
{
    if (capacity < 65536) {
        return -EINVAL;
    }
    int result = -EIO, channel = 0, encoder = 0, started = 0, have_frame = 0, have_stream = 0;
    // have_frame 与 have_stream 分别追踪 SDK 借用，两者不能互相代替。
    // channel、encoder、started 只记录本次成功的资源步骤。
    // goto cleanup 因此可以逆序释放部分初始化，且不碰主 H.264 所有权。
    ot_video_frame_info frame = {0};
    ot_venc_pack packs[16];
    ot_venc_stream stream = {0};
    ot_vpss_chn_attr attr = {0};
    // 低分辨率只用于封面，主 VPSS 通道零的输出尺寸不改动。
    // depth 一使应用最多借用有限待取帧，不因网络慢积累 YUV。
    // 输出为线性 SDR8 半平面，JPEG 编码器接收的格式与配置对应。
    // 这里不建立第二个 VI 或 Sensor，也不加载另一套 ISP。
    attr.width = 320;
    attr.height = 180;
    attr.depth = 1;
    attr.chn_mode = OT_VPSS_CHN_MODE_USER;
    attr.video_format = OT_VIDEO_FORMAT_LINEAR;
    attr.dynamic_range = OT_DYNAMIC_RANGE_SDR8;
    attr.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    attr.compress_mode = OT_COMPRESS_MODE_NONE;
    attr.frame_rate.src_frame_rate = 30;
    attr.frame_rate.dst_frame_rate = 15;
    if (ss_mpi_vpss_set_chn_attr(0, 1, &attr) != TD_SUCCESS) {
        goto cleanup;
    }
    if (ss_mpi_vpss_enable_chn(0, 1) != TD_SUCCESS) {
        goto cleanup;
    }
    channel = 1;
    ot_venc_chn_attr jpg = {0};
    jpg.venc_attr.type = OT_PT_JPEG;
    jpg.venc_attr.max_pic_width = 320;
    jpg.venc_attr.max_pic_height = 180;
    jpg.venc_attr.pic_width = 320;
    jpg.venc_attr.pic_height = 180;
    // JPEG 码流缓冲属于 SDK 通道；应用响应缓冲在 socket 服务内独立持有。
    // SDK 帧/流借用在响应发送前全部归还，慢客户端不会钉住 MMZ 帧。
    // 固定上限不是实板 MMZ 峰值，组合负载仍需配套测量。
    jpg.venc_attr.buf_size = 256 * 1024;
    jpg.venc_attr.is_by_frame = TD_TRUE;
    jpg.venc_attr.jpeg_attr.recv_mode = OT_VENC_PIC_RECV_SINGLE;
    if (ss_mpi_venc_create_chn(1, &jpg) != TD_SUCCESS) {
        goto cleanup;
    }
    encoder = 1;
    if (ss_mpi_venc_set_jpeg_enc_mode(1, OT_VENC_JPEG_ENC_SNAP) != TD_SUCCESS) {
        goto cleanup;
    }
    ot_venc_start_param start = {.recv_pic_num = 1};
    if (ss_mpi_venc_start_chn(1, &start) != TD_SUCCESS) {
        goto cleanup;
    }
    // 开始收一张图后才获取实际 VPSS 帧，所有等待都给出毫秒预算。
    // 任何一步失败直接结束本次抓图，不回退到旧图片或示例素材。
    started = 1;
    // 三次 SDK 等待各为 500ms，不允许网络调用延长帧的借用期。
    if (ss_mpi_vpss_get_chn_frame(0, 1, &frame, 500) != TD_SUCCESS) {
        goto cleanup;
    }
    have_frame = 1;
    // PTS 取实际输入帧，而不是收到 MQTT 请求或发送响应的时间。
    // 该时钟与视频 AU 同域，Go 用它核对封面是否属于这段录像。
    // 零值无法建立归属，必须作为失败，不能用当前墙钟填补。
    uint64_t pts = frame.video_frame.pts;
    if (!pts || ss_mpi_venc_send_frame(1, &frame, 500) != TD_SUCCESS) {
        goto cleanup;
    }
    if (ss_mpi_vpss_release_chn_frame(0, 1, &frame) != TD_SUCCESS) {
        goto cleanup;
    }
    have_frame = 0;
    ot_venc_chn_status status = {0};
    // get_stream 自己有界等待，pack 数组固定容量，不按 SDK 数量无界分配。
    int fd = ss_mpi_venc_get_fd(1);
    if (fd < 0) {
        goto cleanup;
    }
    struct pollfd wait = {fd, POLLIN, 0};
    if (poll(&wait, 1, 500) <= 0 || !(wait.revents & POLLIN)) {
        goto cleanup;
    }
    if (ss_mpi_venc_query_status(1, &status) != TD_SUCCESS || !status.cur_packs ||
        status.cur_packs > 16) {
        goto cleanup;
    }
    // query_status 报告本张图的真实 pack 数量，不能把数组容量当成结果数量。
    // pack 数在绑定固定数组前检查，编码流不允许触发任意内存分配。
    // get_stream 成功后必须归还这一 stream，即使后续长度校验失败。
    stream.pack = packs;
    stream.pack_cnt = status.cur_packs;
    if (ss_mpi_venc_get_stream(1, &stream, 500) != TD_SUCCESS) {
        goto cleanup;
    }
    have_stream = 1;
    if (!stream.pack_cnt || stream.pack_cnt > 16) {
        result = -EOVERFLOW;
        goto cleanup;
    }
    // 响应前八字节为小端原始 PTS，剩余字节才是标准 JPEG。
    // 每个 pack 的 offset 只在本 pack 长度内有效。
    // 累计长度在每次复制前与剩余容量比较，防止无符号下溢和溢出。
    // 不直接转发厂商 pack 结构体或 SDK 虚拟地址。
    size_t used = 8;
    for (unsigned i = 0; i < stream.pack_cnt; i++) {
        ot_venc_pack *pack = &packs[i];
        if (!pack->addr || pack->offset > pack->len || pack->len - pack->offset > capacity - used) {
            result = -EOVERFLOW;
            goto cleanup;
        }
        size_t n = pack->len - pack->offset;
        memcpy(output + used, pack->addr + pack->offset, n);
        used += n;
    }
    if (!packs[stream.pack_cnt - 1].is_frame_end || used < 12) {
        goto cleanup;
    }
    for (unsigned i = 0; i < 8; i++) {
        output[i] = (unsigned char)(pts >> (8 * i));
    }
    *written = used;
    result = 0;
// 正常成功同样经过清理；任何释放失败都撤销成功结果。
// 先归还 stream 和 frame，再停止编码，最后销毁临时通道。
// 用户态没有保留 SDK 指针，返回后响应缓冲只含复制过的标准图片。
// 主视频和其他观看引用的生命周期仍由原媒体管理器拥有。
cleanup:
    // 后续失败不掩盖已取得引用的释放责任；清理失败也不回成功。
    if (have_stream && ss_mpi_venc_release_stream(1, &stream) != TD_SUCCESS) {
        result = -EIO;
    }
    if (have_frame && ss_mpi_vpss_release_chn_frame(0, 1, &frame) != TD_SUCCESS) {
        result = -EIO;
    }
    if (started && ss_mpi_venc_stop_chn(1) != TD_SUCCESS) {
        result = -EIO;
    }
    if (encoder && ss_mpi_venc_destroy_chn(1) != TD_SUCCESS) {
        result = -EIO;
    }
    if (channel && ss_mpi_vpss_disable_chn(0, 1) != TD_SUCCESS) {
        result = -EIO;
    }
    return result;
}

// 控制状态只归本后端，未实现的红外硬件不以灰度图冒充夜视。
// 抓图输出含真实 PTS 前缀，Go 必须剥除后才上传原始 JPEG。
int cubee_device_apply(void **state, unsigned operation, const unsigned char *input, size_t length,
                       unsigned char *output, size_t capacity, size_t *written)
{
    *written = 0;
    if (operation == CUBEE_DEVICE_SNAPSHOT) {
        return length ? -EINVAL : cubee_snapshot(output, capacity, written);
    }
    if (operation == CUBEE_DEVICE_NIGHT) {
        return -ENOTSUP;
    }
    if (operation != CUBEE_DEVICE_CLOCK) {
        return -EINVAL;
    }
    if (!length) {
        struct cubee_device_state *s = *state;
        if (!s) {
            return 0;
        }
        ot_mpp_chn channel = {OT_ID_VENC, 0, 0};
        if (s->attached && ss_mpi_rgn_detach_from_chn(0, &channel) != TD_SUCCESS) {
            return -EIO;
        }
        s->attached = 0;
        if (s->region && ss_mpi_rgn_destroy(0) != TD_SUCCESS) {
            return -EIO;
        }
        s->region = 0;
        return 0;
    }
    if (!*state) {
        *state = calloc(1, sizeof(struct cubee_device_state));
        if (!*state) {
            return -ENOMEM;
        }
    }
    return cubee_osd(*state, input, length);
}

// 释放发生在控制线程退出之后，Region 先解绑再销毁。
// 仅清理本实例实际取得的对象，不尝试占用或重置其他 Region。
void cubee_device_release(void *opaque)
{
    struct cubee_device_state *s = opaque;
    if (!s) {
        return;
    }
    ot_mpp_chn channel = {OT_ID_VENC, 0, 0};
    if (s->attached && ss_mpi_rgn_detach_from_chn(0, &channel) != TD_SUCCESS) {
        fprintf(stderr, "OSD detach failed\n");
    }
    if (s->region && ss_mpi_rgn_destroy(0) != TD_SUCCESS) {
        fprintf(stderr, "OSD destroy failed\n");
    }
    free(s);
}
