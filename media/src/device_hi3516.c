// 该实现只链接与 Hi3516CV610 MPP B051 配套的公开 SDK。
// 所有视频采集和编码通道仍由同一个媒体进程管理。
// 属性服务线程是本文件的唯一调用者。
// 主 H.264 取流线程不会等待 OSD 或图片网络上传。
// OSD Region 只由当前后端创建和释放。
// 创建成功后才登记所有权，部分初始化失败可在关闭时逆序清理。
// 显示由 device_osd 使用本 SDK 的 CLUT4 实现。
// 位图大小固定，输入不能控制分配尺寸或任意覆盖位置。
// 时间字模与品牌图形在构建时从用户 SVG 派生，许可随安装保留。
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
#include "device_osd.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 直播副路占用物理 VPSS 1 时，封面从副路的扩展通道缩小后取帧。
// JPEG 始终使用独立 VENC 1，两个来源保留实际采集 PTS。
// 主 H.264 通道、已有取流线程和所有观看引用保持自己的所有权。
// 每个成功取得的帧/流都先释放，随后才能停止并销毁临时通道。
static int cubee_snapshot(int extended, unsigned char *output, size_t capacity, size_t *written)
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
    int vpss = extended ? OT_VPSS_MAX_PHYS_CHN_NUM : 1;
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
    // 主通道已经使用紧凑分段压缩。扩展输出改从线性副路尾部缩放，
    // 避免 VGS 读取压缩主路。后端持有直播互斥锁直到归还这一帧。
    ot_vpss_ext_chn_attr ext = {.bind_chn = 1, .src_type = OT_EXT_CHN_SRC_TYPE_TAIL,
        .width = attr.width, .height = attr.height, .depth = attr.depth,
        .video_format = attr.video_format, .dynamic_range = attr.dynamic_range,
        .pixel_format = attr.pixel_format, .compress_mode = attr.compress_mode,
        .frame_rate = attr.frame_rate};
    td_s32 configured = extended ? ss_mpi_vpss_set_ext_chn_attr(0, vpss, &ext) :
        ss_mpi_vpss_set_chn_attr(0, vpss, &attr);
    if (configured != TD_SUCCESS) {
        fprintf(stderr, "snapshot channel=%d configure rc=%d\n", vpss, configured);
        goto cleanup;
    }
    td_s32 enabled = ss_mpi_vpss_enable_chn(0, vpss);
    if (enabled != TD_SUCCESS) {
        fprintf(stderr, "snapshot channel=%d enable rc=%d\n", vpss, enabled);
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
    // 手动送入的 VPSS 帧没有硬件抓拍标记，ALL 模式接收普通帧。
    // 本次仍只启动一个接收名额，封面 PTS 来自下方送入的同一帧。
    if (ss_mpi_venc_set_jpeg_enc_mode(1, OT_VENC_JPEG_ENC_ALL) != TD_SUCCESS) {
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
    td_s32 acquired = ss_mpi_vpss_get_chn_frame(0, vpss, &frame, 500);
    if (acquired != TD_SUCCESS) {
        // 仅记录硬件通道及返回码，不输出画面内容。
        fprintf(stderr, "snapshot channel=%d get_frame rc=%d\n", vpss, acquired);
        goto cleanup;
    }
    have_frame = 1;
    // PTS 取实际输入帧，而不是收到 MQTT 请求或发送响应的时间。
    // 该时钟与视频 AU 同域，主控用它核对封面是否属于这段录像。
    // 零值无法建立归属，必须作为失败，不能用当前墙钟填补。
    uint64_t pts = frame.video_frame.pts;
    if (!pts || ss_mpi_venc_send_frame(1, &frame, 500) != TD_SUCCESS) {
        goto cleanup;
    }
    if (ss_mpi_vpss_release_chn_frame(0, vpss, &frame) != TD_SUCCESS) {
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
    if (have_frame && ss_mpi_vpss_release_chn_frame(0, vpss, &frame) != TD_SUCCESS) {
        result = -EIO;
    }
    if (started && ss_mpi_venc_stop_chn(1) != TD_SUCCESS) {
        result = -EIO;
    }
    if (encoder && ss_mpi_venc_destroy_chn(1) != TD_SUCCESS) {
        result = -EIO;
    }
    if (channel && ss_mpi_vpss_disable_chn(0, vpss) != TD_SUCCESS) {
        result = -EIO;
    }
    return result;
}

// 控制状态只归本后端，未实现的红外硬件不以灰度图冒充夜视。
// 抓图输出含真实 PTS 前缀，主控必须剥除后才上传原始 JPEG。
int cubee_device_apply(void **state, int extended, unsigned operation, const unsigned char *input, size_t length,
                       unsigned char *output, size_t capacity, size_t *written)
{
    *written = 0;
    if (operation == CUBEE_DEVICE_SNAPSHOT) {
        return length ? -EINVAL : cubee_snapshot(extended, output, capacity, written);
    }
    if (operation == CUBEE_DEVICE_NIGHT) {
        return -ENOTSUP;
    }
    return cubee_osd_apply(state, operation, input, length);
}

// 释放发生在控制线程退出之后，Region 先解绑再销毁。
// 仅清理本实例实际取得的对象，不尝试占用或重置其他 Region。
void cubee_device_release(void *opaque)
{
    cubee_osd_release(opaque);
}
