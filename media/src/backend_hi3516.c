// Hi3516CV610 + SC4336P 的真实采集与 H.264 硬编码后端。
// 只接受已核对的 MPP V1.0.2.0 B051，不能跨 SDK 假定 ABI 兼容。
// 采集线程独占取流和 SDK 缓冲释放，控制线程只提交原子 IDR 标记。
// 输出由板级配置选择，每次回调传递一个完整 Annex B access unit。
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cubee_media.h"
#include "cubee_device_control.h"
#include "detection_hi3516.h"
#include "sample_comm.h"
#include "ot_buffer.h"

// access unit 与 pack 数量分别设限，禁止按厂商返回数量无界分配。
// 编码通道采用按帧输出，单次取流须以 is_frame_end 结束。
#define CUBEE_AU_CAPACITY (512U * 1024U)
#define CUBEE_PACK_LIMIT 64U

// 固定采集与输出组合随板型验证，禁止用任意文本尺寸配置 SDK。
struct cubee_video_profile {
    const char *sensor_setting;
    const char *video_setting;
    sample_sns_type sensor;
    unsigned capture_width, capture_height;
    unsigned width, height, fps;
    // 码率单位为 kbps，GOP 以输出帧数计。
    unsigned bitrate, gop;
};

// 高分辨率维持原采集尺寸。1.5 秒 GOP 给录像 1 MiB 分片上限留余量。
static const struct cubee_video_profile cubee_video_profiles[] = {
    {"sensor_mode=1080p30", "video=1280x720@15-h264", SC4336P_MIPI_2M_30FPS_10BIT,
     1920, 1080, 1280, 720, 15, 1200, 30},
    {"sensor_mode=1080p30", "video=1280x720@30-h264", SC4336P_MIPI_2M_30FPS_10BIT,
     1920, 1080, 1280, 720, 30, 1200, 57},
    {"sensor_mode=1440p30", "video=2560x1440@30-h264", SC4336P_MIPI_4M_30FPS_10BIT,
     2560, 1440, 2560, 1440, 30, 4000, 45},
};

// cubee_hi3516 保存本实例持有的 SDK 资源和采集线程状态。
// 各初始化标记仅在对应步骤成功后置位，供失败路径逆序回收。
// 上下文在停止并 join 采集线程后才能释放。
struct cubee_hi3516 {
    // 设备控制状态在控制线程退出后，视频通道销毁前释放。
    void *device_control;
    // 只由设备控制线程取帧，退出清理先于销毁 VPSS 组。
    struct cubee_detector *detector;

    // vi 保存传感器的实际采集配置，销毁时交回 sample 停止接口。
    sample_vi_cfg vi;
    // running 与 want_idr 在控制线程和采集线程之间使用原子同步。
    atomic_bool running;
    atomic_bool want_idr;
    pthread_t thread;
    // threaded 只表示线程已创建且尚待 join，不等于仍在运行。
    int threaded;
    // SDK 所有权标志同时覆盖初始化、启动和绑定阶段。
    int vb, sys, vi_started, vpss, vpss_started, venc, venc_started, bound_vi, bound_venc;
    // stream_fd 借用 MPI 通道描述符，不由普通 close 提前释放。
    int stream_fd;
    // lock_fd 的文件锁阻止其他实例同时占用相同 MPP 通道。
    int lock_fd;
    // video 指向校验后的静态配置，采集线程启动后始终借用同一项。
    const struct cubee_video_profile *video;
    // access_unit 为自有拼接缓冲，释放厂商流后仍可安全回调。
    unsigned char *access_unit;
    // packs 固定容量，SDK 写入前先检查返回 pack 数量。
    ot_venc_pack packs[CUBEE_PACK_LIMIT];
    // callback 同步消费当前 access unit，user 的借用期覆盖整个采集线程。
    cubee_frame_callback callback;
    void *user;
};

// cubee_device_dispatch 由独立属性线程调用，不经过采集帧回调。
static int cubee_device_dispatch(void *opaque,unsigned operation,const unsigned char *input,size_t length,
    unsigned char *output,size_t capacity,size_t *written)
{
    struct cubee_hi3516 *s=opaque;
    if (operation == CUBEE_DEVICE_DETECT || operation == CUBEE_DEVICE_DETECT_STOP) {
        if (operation == CUBEE_DEVICE_DETECT_STOP)
            return length ? -EINVAL : cubee_detector_close(&s->detector); // 停止命令没有策略载荷，格式错误时不触碰现有通道。
        // 保留空请求和三字节旧策略。新版本在取帧前校验三个接续下限。
        if (length) {
            if (!((length == 3 && input[0] == 1) || (length == 6 && input[0] == 2)) || // 先配对版本与长度，短报文不能继续读取后续字段。
                !input[1] || input[1] > 15 || input[2] > 100) // 掩码允许三种物体及通用移动，零掩码应使用停止命令。
                return -EINVAL;
            if (length == 6 && (input[3] > 100 || input[4] > 100 || input[5] > 100)) // 每项都是无符号百分制，超过一百即拒绝整个新请求。
                return -EINVAL;
        }
        return cubee_detector_read(&s->detector, length ? input : NULL, output, capacity, written); // 空载荷以空指针选择最早的三类目标兼容布局。
    }
    return cubee_device_apply(&s->device_control,operation,input,length,output,capacity,written);
}

// cubee_board_config 有界解析当前板型的三个固定配置项。
// 最多读取 4 KiB，拒绝内嵌零字节、未知行与重复字段。
// 三项齐全且采集与输出配对时设置 profile，其余情况返回负错误码。
static int cubee_board_config(const char *path, const struct cubee_video_profile **profile)
{
    char data[4097], *save = NULL, *line;
    // 三个必需字段用独立位跟踪。
    // 重复字段即使值相同也拒绝。
    unsigned seen = 0;
    const char *sensor_setting = NULL;
    const struct cubee_video_profile *selected = NULL;
    FILE *file = fopen(path, "rb");
    if (!file) { return -errno; }
    // 固定缓冲额外检查一个字节，区分达到上限与文件真正超限。
    // 关闭文件出错也视作输入失败，不能继续采用不完整配置。
    size_t n = fread(data, 1, sizeof(data)-1, file);
    int invalid = ferror(file) || (n == sizeof(data)-1 && fgetc(file) != EOF) || memchr(data, 0, n) != NULL;
    if (fclose(file) != 0) { invalid = 1; }
    if (invalid) { return -EINVAL; }
    // 确认没有内嵌零后补终止符。
    // 解析不读取缓冲尾部之外的字节。
    data[n] = 0;
    for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        unsigned bit = 0;
        size_t length = strlen(line);
        if (length && line[length-1] == '\r') { line[--length] = 0; }
        if (!length || line[0] == '#') { continue; }
        if (!strcmp(line, "board=itop-hi3516cv610-sc4336p")) { bit = 1; }
        if (!strncmp(line, "sensor_mode=", sizeof("sensor_mode=") - 1)) {
            bit = 2;
            sensor_setting = line;
        }
        for (size_t i = 0; bit == 0 && i < sizeof(cubee_video_profiles) / sizeof(cubee_video_profiles[0]); i++) {
            if (!strcmp(line, cubee_video_profiles[i].video_setting)) {
                bit = 4;
                selected = &cubee_video_profiles[i];
            }
        }
        // 未知项不能被忽略。
        // 配置与本后端不匹配时应明确失败。
        if (!bit || (seen & bit)) { return -EINVAL; }
        seen |= bit;
    }
    // 三项齐全才代表板级配置通过。
    // 不把缺省参数补成硬件事实。
    if (seen != 7 || strcmp(sensor_setting, selected->sensor_setting)) { return -EINVAL; }
    *profile = selected;
    return 0;
}

// cubee_sdk_error 记录 SDK 阶段与原始错误码，并映射为 -EIO。
// 不把厂商非零状态误当成项目约定的成功返回值。
static int cubee_sdk_error(const char *stage, td_s32 code)
{
    fprintf(stderr, "cubee media SDK stage=%s error=0x%08x\n", stage, (unsigned)code);
    return -EIO;
}

// cubee_stop 先取消运行标志，再等待采集线程返回。
// 等待完成后不再发生帧回调，销毁阶段可以安全释放缓冲。
static void cubee_stop(void *opaque)
{
    struct cubee_hi3516 *state = opaque;
    // 先通知线程结束，再等待回调完全退出。
    // 不能先释放 callback 借用的数据。
    atomic_store(&state->running, 0);
    if (state->threaded) {
        int result = pthread_join(state->thread, NULL);
        if (result) { fprintf(stderr, "cubee media join error=%d\n", result); }
        state->threaded = 0;
    }
}

// cubee_destroy 兼容完整运行与部分初始化的回收。
// 先停止生产，再解绑、停止及销毁 VENC、VPSS、VI，最后退出 SYS/VB。
// 仅清理本实例已经取得的资源，不重置其他进程的媒体链路。
static void cubee_destroy(void *opaque)
{
    struct cubee_hi3516 *s = opaque;
    ot_mpp_chn vi = {OT_ID_VI, 0, 0}, vpss = {OT_ID_VPSS, 0, 0}, venc = {OT_ID_VENC, 0, 0};
    cubee_stop(s);
    if (cubee_detector_close(&s->detector)) fprintf(stderr, "detector release failed\n");
    cubee_device_release(s->device_control);
    s->device_control=NULL;
#define CUBEE_CLEAN(call) do { td_s32 rc = (call); if (rc != TD_SUCCESS) { cubee_sdk_error(#call, rc); } } while (0)
    // 按获取顺序逆向解绑。
    // 每项只处理本实例成功取得的资源。
    if (s->bound_venc) { CUBEE_CLEAN(ss_mpi_sys_unbind(&vpss, &venc)); }
    if (s->venc_started) { CUBEE_CLEAN(ss_mpi_venc_stop_chn(0)); }
    /* get_fd is borrowed from MPI; channel destruction/process exit owns it. */
    if (s->venc) { CUBEE_CLEAN(ss_mpi_venc_destroy_chn(0)); }
    if (s->bound_vi) { CUBEE_CLEAN(ss_mpi_sys_unbind(&vi, &vpss)); }
    if (s->vpss_started) { CUBEE_CLEAN(ss_mpi_vpss_stop_grp(0)); }
    if (s->vpss) { CUBEE_CLEAN(ss_mpi_vpss_disable_chn(0, 0)); CUBEE_CLEAN(ss_mpi_vpss_destroy_grp(0)); }
    if (s->vi_started) { sample_comm_vi_stop_vi(&s->vi); }
    // 退出 SYS 先于 VB。
    // 仍有模块使用时不得先释放公共缓冲池。
    if (s->sys) { CUBEE_CLEAN(ss_mpi_sys_exit()); }
    if (s->vb) { CUBEE_CLEAN(ss_mpi_vb_exit()); }
#undef CUBEE_CLEAN
    if (s->lock_fd >= 0 && close(s->lock_fd) != 0) { perror("media lock close"); }
    // 硬件生产与回调已停后释放自有帧缓冲。
    // 上下文本身最后释放。
    free(s->access_unit);
    free(s);
}

// cubee_nal_flags 扫描 Annex B 起始码并汇总 IDR、SPS、PPS。
// 位 1、2、4 分别表示三类 NAL，值 7 才满足完整关键帧恢复。
// 此函数用于输出标记，完整格式校验仍由 Go 消费层实施。
static unsigned cubee_nal_flags(const unsigned char *data, size_t size)
{
    unsigned flags = 0;
    // 扫描只看边界与类型，不解析图像内容。
    // 起始码前有足够字节才读取 NAL 头。
    for (size_t i = 0; i+3 < size; i++) {
        size_t prefix = 0;
        if (data[i] == 0 && data[i+1] == 0 && data[i+2] == 1) { prefix = 3; }
        else if (i+4 < size && data[i] == 0 && data[i+1] == 0 && data[i+2] == 0 && data[i+3] == 1) { prefix = 4; }
        if (prefix && i+prefix < size) {
            unsigned type = data[i+prefix] & 31U;
            if (type == 5) { flags |= 1; }
            if (type == 7) { flags |= 2; }
            if (type == 8) { flags |= 4; }
            i += prefix-1;
        }
    }
    return flags;
}

// cubee_capture 独占查询、获取和释放编码流。
// 每轮 poll 有界等待，把一次按帧取流拼为自有 access unit。
// SDK 流释放后才回调，避免上层处理延长厂商缓冲借用。
// 拼接非法或交付失败时丢帧并请求 IDR，恢复前不发布增量帧。
static void *cubee_capture(void *opaque)
{
    struct cubee_hi3516 *s = opaque;
    unsigned long frames = 0, drops = 0;
    // 新流从可恢复 IDR 起步。
    // 不能从编码器任意一个 P 帧交付。
    int need_keyframe = 1;
    while (atomic_load(&s->running)) {
        // 取出并清除请求，合并并发关键帧提示。
        // 硬件调用始终留在采集线程。
        if (atomic_exchange(&s->want_idr, 0)) {
            td_s32 rc = ss_mpi_venc_request_idr(0, TD_TRUE);
            if (rc != TD_SUCCESS) { cubee_sdk_error("request_idr", rc); }
        }
        struct pollfd poller = {s->stream_fd, POLLIN, 0};
        // 百毫秒轮询同时给停止标志检查机会。
        // 没有数据不占用 CPU 忙等。
        int ready = poll(&poller, 1, 100);
        if (ready < 0) { if (errno == EINTR) { continue; } break; }
        if (!ready) { continue; }
        if (!(poller.revents & POLLIN)) { break; }
        // 只在描述符可读时查询编码包数，避免无数据忙轮询。
        // 厂商报告超过 pack 容量时停止，不截取成伪造的完整帧。
        ot_venc_chn_status status = {0};
        td_s32 rc = ss_mpi_venc_query_status(0, &status);
        if (rc != TD_SUCCESS) { cubee_sdk_error("query_status", rc); break; }
        // 编码器尚无包就继续等待。
        // 零包不组成空视频帧。
        if (!status.cur_packs) { continue; }
        if (status.cur_packs > CUBEE_PACK_LIMIT) { fprintf(stderr, "cubee media pack count exceeds capacity\n"); break; }
        ot_venc_stream stream = {0};
        // SDK 仅写入已分配的固定 pack 数组。
        // 容量先经过状态返回值检查。
        stream.pack = s->packs;
        stream.pack_cnt = status.cur_packs;
        rc = ss_mpi_venc_get_stream(0, &stream, 100);
        if (rc != TD_SUCCESS) { cubee_sdk_error("get_stream", rc); continue; }
        size_t used = 0;
        // 实际取流数量仍要再次校验。
        // 查询与获取之间不能假定数量绝不变化。
        int invalid = stream.pack_cnt == 0 || stream.pack_cnt > CUBEE_PACK_LIMIT;
        // 帧采集时间取自首个 pack 的 PTS。
        // 拷贝时逐项校验地址、offset 和剩余容量，防止整数越界。
        td_u64 pts = invalid ? 0 : s->packs[0].pts;
        for (td_u32 i = 0; !invalid && i < stream.pack_cnt; i++) {
            ot_venc_pack *pack = &s->packs[i];
            if (!pack->addr || pack->offset > pack->len || pack->len-pack->offset > CUBEE_AU_CAPACITY-used) { invalid = 1; break; }
            size_t bytes = pack->len-pack->offset;
            memcpy(s->access_unit+used, pack->addr+pack->offset, bytes);
            used += bytes;
        }
        // 最后 pack 必须标记帧尾。
        // 不把截断的取流结果当完整 AU。
        if (!invalid && !s->packs[stream.pack_cnt-1].is_frame_end) { invalid = 1; }
        // 不论拼接是否有效，已经取得的 SDK 流都必须释放。
        // 释放失败时停止采集，避免后续继续泄漏有限硬件缓冲。
        rc = ss_mpi_venc_release_stream(0, &stream);
        if (rc != TD_SUCCESS) { cubee_sdk_error("release_stream", rc); break; }
        unsigned flags = invalid ? 0 : cubee_nal_flags(s->access_unit, used);
        // 等待恢复时只放行含 IDR、SPS、PPS 的完整关键帧。
        // 格式损坏触发新的 IDR 请求，普通丢弃不会伪造成功帧。
        if (invalid || !used || (need_keyframe && flags != 7)) {
            drops++;
            if (invalid) { need_keyframe = 1; atomic_store(&s->want_idr, 1); }
            continue;
        }
        // 确认本帧同时含 SPS、PPS 与 IDR 才退出恢复。
        // 恢复参数不从旧帧缓存借用。
        if (flags == 7) { need_keyframe = 0; }
        struct cubee_frame frame = {0};
        frame.kind = CUBEE_FRAME_H264;
        frame.flags = (flags & 1) ? CUBEE_FRAME_FLAG_KEYFRAME : 0;
        // PTS 来自编码器采集链路。
        // 帧时长使用 VPSS 和 VENC 的同一输出帧率，采集 PTS 仍来自编码器。
        frame.timestamp_us = pts;
        frame.duration_us = 1000000U / s->video->fps;
        frame.width = s->video->width;
        frame.height = s->video->height;
        // 回调借用自有缓冲到返回。
        // 下一轮采集会覆盖这段内容。
        frame.payload = s->access_unit; frame.payload_size = used;
        // 同步交付失败表示消费者没有接纳当前帧。
        // 后端重新等待关键帧，不把依赖丢失参考帧的增量帧继续向外送。
        if (s->callback(&frame, s->user) != 0) { need_keyframe = 1; atomic_store(&s->want_idr, 1); drops++; }
        else {
            frames++;
            if (frames == 1) { fprintf(stderr, "cubee media first AnnexB AU bytes=%zu pts_us=%llu idr_sps_pps=%u\n", used, (unsigned long long)pts, flags == 7); }
        }
    }
    fprintf(stderr, "cubee media capture stopped frames=%lu drops=%lu\n", frames, drops);
    atomic_store(&s->running, 0);
    return NULL;
}

// cubee_start 注册回调并创建唯一采集线程。
// 拒绝空回调与重复启动，pthread 错误转为负错误码。
// 首轮要求 IDR，确保新消费者从可恢复帧开始。
static int cubee_start(void *opaque, cubee_frame_callback callback, void *user)
{
    struct cubee_hi3516 *s = opaque;
    if (!callback || s->threaded) { return -EINVAL; }
    // 线程启动前完成回调数据发布。
    // pthread_create 后不能随意替换 user。
    s->callback = callback; s->user = user;
    atomic_store(&s->running, 1); atomic_store(&s->want_idr, 1);
    int rc = pthread_create(&s->thread, NULL, cubee_capture, s);
    if (rc) { atomic_store(&s->running, 0); return -rc; }
    s->threaded = 1;
    return 0;
}

// cubee_keyframe 只设置原子 IDR 请求标志。
// 真正 SDK 调用由采集线程执行，停止状态返回 -EPIPE。
static int cubee_keyframe(void *opaque)
{
    struct cubee_hi3516 *s = opaque;
    // 停止后的 IDR 请求无效，返回管道错误。
    // 不能静默接受不会执行的请求。
    if (!atomic_load(&s->running)) { return -EPIPE; }
    atomic_store(&s->want_idr, 1);
    return 0;
}

// cubee_audio_unavailable 明确拒绝尚未实现的 Opus 播放。
// 不把视频后端成功描述成音频或 AEC 已通过。
static int cubee_audio_unavailable(void *opaque, const struct cubee_frame *frame)
{
    (void)opaque; (void)frame;
    return -ENOSYS;
}

// cubee_media_backend_open 核对板级配置和 SDK 版本后获取真实资源。
// 用非阻塞文件锁保护同一 MPP 管线的唯一所有权。
// 按 VB、SYS、VI、VPSS、VENC 和绑定的顺序初始化。
// 全部成功后才发布操作表；任一步失败经统一 destroy 回收。
int cubee_media_backend_open(const struct cubee_media_options *options, struct cubee_media_backend *backend)
{
    if (!options || !backend || !options->board_config_path || !options->socket_path) { return -EINVAL; }
    // 输出接口先清空，失败时不留半套可用操作。
    memset(backend, 0, sizeof(*backend));
    const struct cubee_video_profile *video;
    int result = cubee_board_config(options->board_config_path, &video);
    if (result) { return result; }
    ot_mpp_version version = {0};
    td_s32 rc = ss_mpi_sys_get_version(&version);
    if (rc != TD_SUCCESS) { return cubee_sdk_error("version", rc); }
    // 库和驱动的配套版本在此明确检查，不尝试用结构体强转兼容。
    if (!strstr(version.version, "HI3516CV610_MPP_V1.0.2.0 B051")) { return -ENOTSUP; }
    struct cubee_hi3516 *s = calloc(1, sizeof(*s));
    if (!s) { return -ENOMEM; }
    s->stream_fd = -1; s->lock_fd = -1;
    s->video = video;
    // 所有原子状态在创建线程前初始化。
    atomic_init(&s->running, 0); atomic_init(&s->want_idr, 0);
    // 锁文件禁止跟随符号链接且不等待已有所有者。
    // 冲突明确返回 -EBUSY，不用无条件 SYS/VB reset 抢占资源。
    s->lock_fd = open("/run/cubee-media.lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (s->lock_fd < 0 || flock(s->lock_fd, LOCK_EX | LOCK_NB) != 0) { cubee_destroy(s); return -EBUSY; }
    s->access_unit = malloc(CUBEE_AU_CAPACITY);
    if (!s->access_unit) { cubee_destroy(s); return -ENOMEM; }
    // 1440p 用 VI/VPSS 在线路径省掉 Bayer 中转池，给录像检测留出 MMZ。
    // 720p 仍使用原离线分配。VB 块大小均由同版 SDK 的对齐规则计算。
    int online = video->sensor == SC4336P_MIPI_4M_30FPS_10BIT;
    ot_vb_cfg vb = {0};
    vb.max_pool_cnt = 16;
    ot_pic_buf_attr yuv = {0};
    yuv.width = video->capture_width; yuv.height = video->capture_height;
    yuv.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    yuv.bit_width = OT_DATA_BIT_WIDTH_8; yuv.compress_mode = OT_COMPRESS_MODE_NONE;
    if (online) {
        vb.common_pool[0].blk_size = ot_common_get_pic_buf_size(&yuv);
        vb.common_pool[0].blk_cnt = 4;
        // 检测和封面优先借用小块，避免短时抓图占用 4M 编码输入块。
        yuv.width = 640;
        yuv.height = 640;
        vb.common_pool[1].blk_size = ot_common_get_pic_buf_size(&yuv);
        vb.common_pool[1].blk_cnt = 3;
    } else {
        ot_pic_buf_attr raw = {0};
        raw.width = video->capture_width; raw.height = video->capture_height;
        raw.pixel_format = OT_PIXEL_FORMAT_RGB_BAYER_16BPP;
        raw.bit_width = OT_DATA_BIT_WIDTH_16; raw.compress_mode = OT_COMPRESS_MODE_NONE;
        vb.common_pool[0].blk_size = ot_common_get_pic_buf_size(&raw);
        vb.common_pool[0].blk_cnt = 3;
        vb.common_pool[1].blk_size = ot_common_get_pic_buf_size(&yuv);
        vb.common_pool[1].blk_cnt = 4;
        yuv.width = video->width;
        yuv.height = video->height;
        vb.common_pool[2].blk_size = ot_common_get_pic_buf_size(&yuv);
        vb.common_pool[2].blk_cnt = 4;
    }
#define CUBEE_CALL(stage, call) do { rc = (call); if (rc != TD_SUCCESS) { result = cubee_sdk_error(stage, rc); goto fail; } } while (0)
    /* Do not call the sample's unconditional SYS/VB reset: an existing owner
     * must cause set_cfg/init to fail instead of being silently dismantled. */
    CUBEE_CALL("vb_set_cfg", ss_mpi_vb_set_cfg(&vb));
    CUBEE_CALL("vb_init", ss_mpi_vb_init()); s->vb = 1;
    CUBEE_CALL("sys_init", ss_mpi_sys_init()); s->sys = 1;
    ot_vi_vpss_mode_type mode = online ? OT_VI_ONLINE_VPSS_ONLINE : OT_VI_OFFLINE_VPSS_OFFLINE;
    CUBEE_CALL("vi_vpss_mode", sample_comm_vi_set_vi_vpss_mode(mode, OT_VI_AIISP_MODE_DEFAULT));
    sample_comm_vi_get_default_vi_cfg(video->sensor, &s->vi);
    CUBEE_CALL("vi_start", sample_comm_vi_start_vi(&s->vi)); s->vi_started = 1;
    // VI 按板级模式以 30 fps 采集，VPSS 输出配置给出的尺寸和帧率。
    // depth 为零，输出直接绑定编码通道，不建立额外用户帧队列。
    ot_vpss_grp_attr group = {0};
    group.max_width = video->capture_width; group.max_height = video->capture_height;
    group.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    group.dynamic_range = OT_DYNAMIC_RANGE_SDR8;
    group.dei_mode = OT_VPSS_DEI_MODE_OFF;
    group.frame_rate.src_frame_rate = -1; group.frame_rate.dst_frame_rate = -1;
    CUBEE_CALL("vpss_create", ss_mpi_vpss_create_grp(0, &group)); s->vpss = 1;
    ot_vpss_chn_attr channel = {0};
    channel.width = video->width; channel.height = video->height; channel.depth = 0;
    channel.chn_mode = OT_VPSS_CHN_MODE_USER; channel.video_format = OT_VIDEO_FORMAT_LINEAR;
    channel.dynamic_range = OT_DYNAMIC_RANGE_SDR8; channel.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    channel.compress_mode = OT_COMPRESS_MODE_NONE;
    channel.frame_rate.src_frame_rate = 30;
    channel.frame_rate.dst_frame_rate = (td_s32)video->fps;
    CUBEE_CALL("vpss_chn_attr", ss_mpi_vpss_set_chn_attr(0, 0, &channel));
    CUBEE_CALL("vpss_enable", ss_mpi_vpss_enable_chn(0, 0));
    CUBEE_CALL("vpss_start", ss_mpi_vpss_start_grp(0)); s->vpss_started = 1;
    // H.264 使用 Baseline、CBR 与普通 P 帧 GOP。
    // is_by_frame 保证取流单位按帧，编码缓冲满足 SDK 的普通模式尺寸下限。
    // 这些参数只适用于本板适配，不改动上游共享默认值。
    ot_venc_chn_attr encoder = {0};
    encoder.venc_attr.type = OT_PT_H264;
    encoder.venc_attr.max_pic_width = video->width; encoder.venc_attr.max_pic_height = video->height;
    encoder.venc_attr.pic_width = video->width; encoder.venc_attr.pic_height = video->height;
    // 普通 H.264 模式至少需要最大编码宽×高的 3/4，720p 沿用原 1 MiB。
    unsigned stream_buffer = video->width * video->height * 3U / 4U;
    encoder.venc_attr.buf_size = stream_buffer > 1024U * 1024U ? stream_buffer : 1024U * 1024U;
    encoder.venc_attr.profile = 0; encoder.venc_attr.is_by_frame = TD_TRUE;
    encoder.venc_attr.h264_attr.frame_buf_ratio = SAMPLE_FRAME_BUF_RATIO_DEFAULT;
    encoder.rc_attr.rc_mode = OT_VENC_RC_MODE_H264_CBR;
    // GOP 长度与码率随已核对的板型档位传入，并受录像分片容量约束。
    encoder.rc_attr.h264_cbr.gop = video->gop;
    encoder.rc_attr.h264_cbr.stats_time = 1;
    encoder.rc_attr.h264_cbr.src_frame_rate = video->fps;
    encoder.rc_attr.h264_cbr.dst_frame_rate = video->fps;
    encoder.rc_attr.h264_cbr.bit_rate = video->bitrate;
    encoder.gop_attr.gop_mode = OT_VENC_GOP_MODE_NORMAL_P; encoder.gop_attr.normal_p.ip_qp_delta = 2;
    CUBEE_CALL("venc_create", ss_mpi_venc_create_chn(0, &encoder)); s->venc = 1;
    ot_venc_start_param start = {.recv_pic_num = -1};
    CUBEE_CALL("venc_start", ss_mpi_venc_start_chn(0, &start)); s->venc_started = 1;
    ot_mpp_chn vi = {OT_ID_VI, 0, 0}, vpss = {OT_ID_VPSS, 0, 0}, venc = {OT_ID_VENC, 0, 0};
    CUBEE_CALL("bind_vi", ss_mpi_sys_bind(&vi, &vpss)); s->bound_vi = 1;
    CUBEE_CALL("bind_venc", ss_mpi_sys_bind(&vpss, &venc)); s->bound_venc = 1;
    // 只借用 SDK 的取流描述符用于 poll。
    // 其寿命跟随编码通道，不单独销毁。
    s->stream_fd = ss_mpi_venc_get_fd(0);
    if (s->stream_fd < 0) { result = cubee_sdk_error("venc_fd", s->stream_fd); goto fail; }
#undef CUBEE_CALL
    // 所有资源取得成功后一次性交付接口，调用者负责停止和销毁。
    backend->control=cubee_device_dispatch;
    backend->context = s; backend->start = cubee_start; backend->stop = cubee_stop;
    backend->destroy = cubee_destroy; backend->request_keyframe = cubee_keyframe; backend->play_opus = cubee_audio_unavailable;
    return 0;
fail:
    cubee_destroy(s);
    return result;
}
