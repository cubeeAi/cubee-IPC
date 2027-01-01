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
#include "device_osd.h"
#include "ss_mpi_region.h"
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
    enum cubee_frame_kind kind;
};

// 高分辨率维持原采集尺寸。1.5 秒 GOP 给录像 1 MiB 分片上限留余量。
static const struct cubee_video_profile cubee_video_profiles[] = {
    {"sensor_mode=1080p30", "video=1280x720@15-h264", SC4336P_MIPI_2M_30FPS_10BIT,
     1920, 1080, 1280, 720, 15, 1200, 30, CUBEE_FRAME_H264},
    {"sensor_mode=1080p30", "video=1280x720@15-h265", SC4336P_MIPI_2M_30FPS_10BIT,
     1920, 1080, 1280, 720, 15, 1200, 30, CUBEE_FRAME_H265},
    {"sensor_mode=1080p30", "video=1280x720@30-h264", SC4336P_MIPI_2M_30FPS_10BIT,
     1920, 1080, 1280, 720, 30, 1200, 57, CUBEE_FRAME_H264},
    {"sensor_mode=1080p30", "video=1280x720@30-h265", SC4336P_MIPI_2M_30FPS_10BIT,
     1920, 1080, 1280, 720, 30, 1200, 57, CUBEE_FRAME_H265},
    {"sensor_mode=1440p30", "video=2560x1440@30-h264", SC4336P_MIPI_4M_30FPS_10BIT,
     2560, 1440, 2560, 1440, 30, 4000, 45, CUBEE_FRAME_H264},
    {"sensor_mode=1440p30", "video=2560x1440@30-h265", SC4336P_MIPI_4M_30FPS_10BIT,
     2560, 1440, 2560, 1440, 30, 4000, 45, CUBEE_FRAME_H265},
};

// cubee_hi3516 保存本实例持有的 SDK 资源和采集线程状态。
// 各初始化标记仅在对应步骤成功后置位，供失败路径逆序回收。
// 上下文在停止并 join 采集线程后才能释放。
struct cubee_hi3516 {
    // 设备控制状态在控制线程退出后，视频通道销毁前释放。
    void *device_control;
    // live_mutex 只串行化副路生命周期、封面通道选择和 OSD；主路取流从不持有。
    pthread_mutex_t live_mutex;
    // 副路时间画布单独持有，属性请求成功后更新与主路一致的显示内容。
    void *live_osd;
    int live_active, live_fault;
    // 同尺寸不同编码可共享主路输入，此时物理通道 1 仍可独立抓图。
    int live_uses_vpss1;
    // 缓存最近成功应用的显示命令，使副路首个 IDR 使用同样的水印。
    // 影像属性控制报文在验证成功后复制到固定长度本地缓存。
    // 连接切档后新 VENC 不借用已返回的控制 socket 输入。
    unsigned display_op;
    size_t display_length;
    unsigned char display[32];
    // 只由设备控制线程取帧，退出清理先于销毁 VPSS 组。
    struct cubee_detector *detector;
    // 隐私在本进程内不可改写。只有串行控制线程能替换侦测选区。
    struct cubee_zones zones; // 按值保存，控制线程不借用调用方的解码缓冲。
    // 记录已创建和已绑定的连续句柄，允许第 N 个失败时逆序回收。
    unsigned covers, attached; // 创建成功但绑定失败时两个计数会相差一。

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
    if (operation == CUBEE_ZONE_OP) {
        // 先校验再切换。热更新只接受相同遮挡，改变隐私必须重建采集链路。
        // 关闭分析通道同时舍弃旧帧和运动基线，新掩码在下次取样时建立。
        struct cubee_zones next; // 候选策略不会覆盖正在使用的掩码。
        int rc = cubee_zones_decode(&next,input,length); // 控制端点独立校验几何和协议版本。
        if (rc) return rc;
        // 即使只是关闭一个矩形，也不能让旧编码器继续提供新画面。
        if (!cubee_privacy_equal(&s->zones,&next)) return -EBUSY;
        rc = cubee_detector_close(&s->detector); // 与取帧同线程，退出时不存在借用中的检测结果。
        if (!rc) s->zones = next; // 释放失败保留旧策略，交给主控回退。
        return rc;
    }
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
        return cubee_detector_read(&s->detector, &s->zones, length ? input : NULL, output, capacity, written); // 空载荷以空指针选择最早的三类目标兼容布局。
    }
    int lock = pthread_mutex_lock(&s->live_mutex);
    if (lock) return -lock;
    // 只有物理通道 1 正在给副路供帧时才从它派生扩展输出。
    // 硬件清理失败时无法确认该通道归属，禁止对残留配置再次抓图。
    if (s->live_fault && operation == CUBEE_DEVICE_SNAPSHOT) {
        pthread_mutex_unlock(&s->live_mutex);
        return -EIO;
    }
    int rc = cubee_device_apply(&s->device_control, s->live_uses_vpss1, operation,
                                input, length, output, capacity, written);
    // 仅保存主路已经接受的有效 OSD 包。
    // 回调失败不把旧水印配置覆盖到下一路。
    if (!rc && (operation == CUBEE_DEVICE_CLOCK || operation == CUBEE_DEVICE_OSD)) {
        s->display_op = operation;
        // 缓存的消息长度由设备控制入口和现有 OSD 验证共同约束。
        s->display_length = length;
        if (length) memcpy(s->display, input, length);
        // 副路显示失败在媒体诊断记录，设备主属性结果沿用主路的实际执行结果。
        if (s->live_active && cubee_osd_apply_channel(&s->live_osd, 2, operation, input, length))
            fprintf(stderr, "cubee live OSD update failed\n");
    }
    pthread_mutex_unlock(&s->live_mutex);
    return rc;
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

// 句柄 0～3 留给 VENC 水印。组级 COVER 在通道缩放、抓图和分析分流前生效。
// 创建、绑定、回读逐项检查，任一失败都由 destroy 回收，禁止进入编码与监听。
enum { CUBEE_COVER_BASE = 20 }; // 与时间和 Logo 的句柄空间分离。
// 使用 B051 的组级设备接口；这里的零不表示只遮主路。
static const ot_mpp_chn cubee_cover_group = {OT_ID_VPSS,0,0};

// 坐标使用组输入的完整尺寸，主副路共用，不按当前直播档位重复转换。
// 以读回的实心标志、颜色和矩形确认当前驱动接受了请求。
static int cubee_install_covers(struct cubee_hi3516 *s)
{
    const struct cubee_zone_list *list = &s->zones.privacy; // 侦测多边形只限制事件，不参与硬件画面处理。
    if (!list->enabled) return 0; // 停用时仍可保留矩形，不能据数量启用。
    for (unsigned i = 0; i < list->count; ++i) {
        unsigned x,y,right,bottom; // 右、下边界是排他坐标。
        // 统一在传感器有效像素空间外扩一次。
        // VPSS 后面的通道负责缩放，不能按 VENC 输出分辨率再次取整。
        cubee_zone_pixels(&list->regions[i],s->video->capture_width,s->video->capture_height,
                          &x,&y,&right,&bottom);
        ot_rect rect = {(td_s32)x,(td_s32)y,right-x,bottom-y}; // SDK 使用左上角和正宽高。
        ot_rgn_handle id = CUBEE_COVER_BASE+i; // 连续编号保证部分成功时可逆序释放。
        ot_rgn_attr a = {.type=OT_RGN_COVER}; // 区域创建时只指定类型，几何由绑定决定。
        // 读回对象与期望值分离，防止未返回字段被请求值掩盖。
        ot_rgn_chn_attr target = {.is_show=TD_TRUE,.type=OT_RGN_COVER}, actual = {0};
        ot_rgn_cover_chn_attr *c = &target.attr.cover_chn;
        c->coord = OT_COORD_ABS; // 传入像素坐标，避免 SDK 二次进行比例换算。
        c->layer = i; // 重叠时各层颜色一致。
        c->cover.type = OT_COVER_RECT;
        c->cover.color = 0; // 实心黑色，不依赖透明度或叠加位图。
        // 实心标志负责填充区域，线宽字段按 SDK 下限初始化。
        c->cover.rect_attr = (ot_rect_cover){TD_TRUE,OT_RGN_COVER_MIN_THICK,rect};
        td_s32 rc = ss_mpi_rgn_create(id,&a);
        if (rc != TD_SUCCESS) return cubee_sdk_error("cover_create",rc);
        ++s->covers; // 从这里开始即使绑定失败也必须销毁句柄。
        rc = ss_mpi_rgn_attach_to_dev(id,&cubee_cover_group,&target);
        if (rc != TD_SUCCESS) return cubee_sdk_error("cover_attach",rc);
        ++s->attached; // 回读出错时也必须先解除组绑定。
        rc = ss_mpi_rgn_get_dev_display_attr(id,&cubee_cover_group,&actual);
        if (rc != TD_SUCCESS) return cubee_sdk_error("cover_read",rc);
        // 不能只检查调用返回值，设备还必须报告当前显示状态。
        // 如果实际坐标有裁切或实心标志丢失，则禁止继续创建编码器。
        const ot_rgn_cover_chn_attr *check = &actual.attr.cover_chn;
        const ot_rect *got = &check->cover.rect_attr.rect; // 逐字段比对以避开 SDK 结构体填充。
        if (actual.type != OT_RGN_COVER || !actual.is_show || check->coord != OT_COORD_ABS ||
            check->cover.type != OT_COVER_RECT || !check->cover.rect_attr.is_solid || check->cover.color ||
            got->x != rect.x || got->y != rect.y || got->width != rect.width || got->height != rect.height)
            return -EIO;
    }
    return 0;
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
    // 采集已解绑，最后才解除遮挡。失败只清理本实例取得的句柄。
    // VPSS 组必须活到最后一次解绑完成。
    // 先撤回全部可见区域再销毁句柄，部分初始化时不能解绑未挂载的项。
    while (s->attached) CUBEE_CLEAN(ss_mpi_rgn_detach_from_dev(CUBEE_COVER_BASE+(--s->attached),&cubee_cover_group));
    while (s->covers) CUBEE_CLEAN(ss_mpi_rgn_destroy(CUBEE_COVER_BASE+(--s->covers)));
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
    // 上层已经等待属性及副路线程退出，两者不会再取得此锁。
    pthread_mutex_destroy(&s->live_mutex);
    free(s->access_unit);
    free(s);
}

// cubee_nal_flags 扫描 Annex B 起始码并汇总 IDR 与恢复参数集。
// 低位依次标记 IDR、SPS、PPS 和 HEVC VPS。
// 此函数用于输出标记，完整格式校验仍由主控消费层实施。
static unsigned cubee_nal_flags(const unsigned char *data, size_t size, enum cubee_frame_kind kind)
{
    unsigned flags = 0;
    // 扫描只看边界与类型，不解析图像内容。
    // 起始码前有足够字节才读取 NAL 头。
    for (size_t i = 0; i+3 < size; i++) {
        size_t prefix = 0;
        if (data[i] == 0 && data[i+1] == 0 && data[i+2] == 1) { prefix = 3; }
        else if (i+4 < size && data[i] == 0 && data[i+1] == 0 && data[i+2] == 0 && data[i+3] == 1) { prefix = 4; }
        if (prefix && i+prefix < size) {
            if (kind == CUBEE_FRAME_H265 && i+prefix+1 < size) {
                unsigned type = (data[i+prefix] >> 1) & 63U;
                if (type == 19 || type == 20) { flags |= 1; }
                if (type == 33) { flags |= 2; }
                if (type == 34) { flags |= 4; }
                if (type == 32) { flags |= 8; }
            } else if (kind == CUBEE_FRAME_H264) {
                unsigned type = data[i+prefix] & 31U;
                if (type == 5) { flags |= 1; }
                if (type == 7) { flags |= 2; }
                if (type == 8) { flags |= 4; }
            }
            i += prefix-1;
        }
    }
    return flags;
}

// cubee_venc_reader 只由对应取流线程访问，SDK 流归还后才交付自有 AU。
// 主路与副路交给各自线程持有读取器，即使其中一路 socket 阻塞也不共享取流缓冲。
// 成帧校验共用逻辑，避免旧主路与新副路对 SPS/PPS、长度或帧尾的判断不一致。
// 每个来源启停时有独立参考链状态，请求一个编码器的 IDR 不影响另一个。
struct cubee_venc_reader {
    // 缓冲为 C 自有空间，主控在 Unix 接收后持有一份新的 AU。
    // 从厂商 API 取回的 pack 指针从不写入 Unix 帧或长久保留。
    unsigned char *data;
    // 调用者预分配固定 pack 表。SDK 报告的 pack 数可以变化，读取前后都校验。
    ot_venc_pack *packs;
    // 使用该读取线程取得的 VENC 通道和编排固定的帧率/尺寸。
    // 禁止从外部报文选择已有其他业务通道。
    int channel;
    unsigned width, height, fps;
    // 每个读取器仅处理其自有通道配置的编码。
    enum cubee_frame_kind kind;
    // 丢失参考后等待含实际 IDR 和全部恢复参数集的 AU。
    int need_idr;
};

// cubee_read_au 在 fd 可读后取一个完整 AU；取流与释放必须在同一线程配对。
// 返回 1 时帧借用 reader 的缓冲，0 表示本轮丢弃或无数据，负值表示不可继续。
// 在对应 VENC 描述符报告可读后调用，最多等待 SDK 取流 100 ms。
// 读取错误以返回值区分暂时无帧、可恢复掉帧及必须停止的流错误。
// 实时线程不保存 SDK 引用等待磁盘或接收端。
static int cubee_read_au(struct cubee_venc_reader *reader, struct cubee_frame *frame)
{
    // 这里重新查询真实 pack 数。
    // 零 pack 是暂时无可交付数据，超过上界则不能继续安全接收。
    ot_venc_chn_status status = {0};
    td_s32 rc = ss_mpi_venc_query_status(reader->channel, &status);
    // query/status 出错后本描述符不再产出可靠的完整媒体帧。
    if (rc != TD_SUCCESS) return cubee_sdk_error("query_status", rc);
    if (!status.cur_packs) return 0;
    if (status.cur_packs > CUBEE_PACK_LIMIT) return -EOVERFLOW;
    // 只允许 SDK 写调用者已预分配的 pack 表，数量以本次查询为容量边界。
    ot_venc_stream stream = {.pack = reader->packs, .pack_cnt = status.cur_packs};
    rc = ss_mpi_venc_get_stream(reader->channel, &stream, 100);
    if (rc != TD_SUCCESS) {
        cubee_sdk_error("get_stream", rc);
        return 0;
    }
    // 一次最多合并一帧进预分配字节区。
    // 每一步检查偏移及剩余空间后才复制，防止负长度被解释成大整数。
    size_t used = 0;
    // 校验 SDK 返回的实际数量、地址、偏移和容量，再复制到自有缓冲。
    int invalid = stream.pack_cnt == 0 || stream.pack_cnt > CUBEE_PACK_LIMIT;
    // 主副路各自使用对应 SDK 取流返回的首 pack PTS。
    // 回放和网络时间不会写回硬件时间。
    td_u64 pts = invalid ? 0 : reader->packs[0].pts;
    for (td_u32 i = 0; !invalid && i < stream.pack_cnt; i++) {
        ot_venc_pack *pack = &reader->packs[i];
        if (!pack->addr || pack->offset > pack->len || pack->len - pack->offset > CUBEE_AU_CAPACITY - used) {
            invalid = 1;
            break;
        }
        // 复制合法的输出区间，不依赖厂商 pack 结构的连续布局。
        size_t bytes = pack->len - pack->offset;
        memcpy(reader->data + used, pack->addr + pack->offset, bytes);
        used += bytes;
    }
    // 帧尾不完整时仍归还 SDK 流，随后重建参考链。
    if (!invalid && !reader->packs[stream.pack_cnt - 1].is_frame_end) invalid = 1;
    // 无论 pack 是否全部合法，SDK 流的归还责任仍在本读取器。
    // 不能继续在归还失败的通道积累新的厂商缓冲。
    rc = ss_mpi_venc_release_stream(reader->channel, &stream);
    if (rc != TD_SUCCESS) return cubee_sdk_error("release_stream", rc);
    // 校验成功后才扫描起始码及恢复参数，损坏帧不允许退出恢复等待。
    unsigned flags = invalid ? 0 : cubee_nal_flags(reader->data, used, reader->kind);
    unsigned recovery = reader->kind == CUBEE_FRAME_H265 ? 15U : 7U;
    // 恢复等待需要新 IDR，而非简单跳过坏帧后继续 P 帧。
    // 这里提示的通道就是损坏来源，不改变其他消费者的编码参考。
    if (invalid || !used || ((flags & 1) && flags != recovery)) {
        reader->need_idr = 1;
        rc = ss_mpi_venc_request_idr(reader->channel, TD_TRUE);
        if (rc != TD_SUCCESS) cubee_sdk_error("recover_idr", rc);
        return 0;
    }
    // 等待时只有自带恢复参数的完整 IDR 可以重新建立参考链。
    // 静态标志与实际数据再次由主控检查。
    if (reader->need_idr && flags != recovery) return 0;
    if (flags == recovery) reader->need_idr = 0;
    // 采集时钟来自实际 VENC PTS，时长来自配置的输出帧率。
    *frame = (struct cubee_frame){.kind = reader->kind,
        .flags = (flags & 1) ? CUBEE_FRAME_FLAG_KEYFRAME : 0, .timestamp_us = pts,
        .duration_us = 1000000U / reader->fps, .width = reader->width, .height = reader->height,
        .payload = reader->data, .payload_size = used};
    return 1;
}

// cubee_capture 只取主路，直播副路的启停不参与其线程或缓冲所有权。
// 主路仅使用当前板级录像规格，中途不会按 RTC 请求改尺寸或码率。
// 原有探测、录像、超高清直播都通过这个取流线程得到主路样本。
static void *cubee_capture(void *opaque)
{
    struct cubee_hi3516 *s = opaque;
    unsigned long frames = 0, drops = 0;
    // 每次启动主路重新建立参考链，上一代主控连接不能继承上次 SDK P 帧。
    struct cubee_venc_reader reader = {s->access_unit, s->packs, 0,
        s->video->width, s->video->height, s->video->fps, s->video->kind, 1};
    while (atomic_load(&s->running)) {
        // 合并来自主控的主路 IDR 请求，硬件调用留在取流线程。
        if (atomic_exchange(&s->want_idr, 0)) {
            td_s32 rc = ss_mpi_venc_request_idr(0, TD_TRUE);
            if (rc != TD_SUCCESS) cubee_sdk_error("request_idr", rc);
        }
        // 线程每百毫秒检查停止标志，既避免忙等也限制正常退出延迟。
        struct pollfd poller = {s->stream_fd, POLLIN, 0};
        int ready = poll(&poller, 1, 100);
        if (ready < 0) { if (errno == EINTR) continue; break; }
        if (!ready) continue;
        if (!(poller.revents & POLLIN)) break;
        struct cubee_frame frame;
        // 主路收到 SDK 无法继续安全取流的错误就正常结束本线程。
        // 临时取不到 AU 不移交伪造的零帧。
        int result = cubee_read_au(&reader, &frame);
        if (result < 0) break;
        if (!result) { drops++; continue; }
        // 同步交付失败表示消费者没有接纳当前帧。
        // 后端重新等待关键帧，不把依赖丢失参考帧的增量帧继续向外送。
        if (s->callback(&frame, s->user) != 0) { reader.need_idr = 1; atomic_store(&s->want_idr, 1); drops++; }
        else {
            frames++;
            if (frames == 1) { fprintf(stderr, "cubee media first AnnexB AU bytes=%zu pts_us=%llu idr_sps_pps=%u\n", frame.payload_size, (unsigned long long)frame.timestamp_us, !!(frame.flags & CUBEE_FRAME_FLAG_KEYFRAME)); }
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

// cubee_encoder_attr 为两个 VENC 通道生成同一 SDK 的按帧编码属性。
// H.264 Baseline 和 H.265 Main 使用各自的 CBR 联合体成员。
// 普通 P 帧 GOP 保持 DTS 与 PTS 一致，码率单位为 kbps。
static ot_venc_chn_attr cubee_encoder_attr(enum cubee_frame_kind kind, unsigned width, unsigned height,
                                          unsigned fps, unsigned bitrate, unsigned gop)
{
    // is_by_frame 保证取流单位按帧。0 是两个编码在配套 SDK 中的基础 profile。
    ot_venc_chn_attr encoder = {0};
    encoder.venc_attr.type = kind == CUBEE_FRAME_H265 ? OT_PT_H265 : OT_PT_H264;
    encoder.venc_attr.max_pic_width = width; encoder.venc_attr.max_pic_height = height;
    encoder.venc_attr.pic_width = width; encoder.venc_attr.pic_height = height;
    // 按配套 SDK 的普通编码模式取整码流缓冲，低档维持 1 MiB。
    unsigned stream_buffer = OT_ALIGN_UP(width * height * 3U / 4U, 64U);
    encoder.venc_attr.buf_size = stream_buffer > 1024U * 1024U ? stream_buffer : 1024U * 1024U;
    encoder.venc_attr.profile = 0; encoder.venc_attr.is_by_frame = TD_TRUE;
    // GOP 与 CBR 按板级规格设置，主路受录像分片容量约束。
    if (kind == CUBEE_FRAME_H265) {
        encoder.venc_attr.h265_attr.frame_buf_ratio = SAMPLE_FRAME_BUF_RATIO_DEFAULT;
        encoder.rc_attr.rc_mode = OT_VENC_RC_MODE_H265_CBR;
        encoder.rc_attr.h265_cbr = (ot_venc_h265_cbr){
            .gop = gop, .stats_time = 1, .src_frame_rate = fps, .dst_frame_rate = fps, .bit_rate = bitrate};
    } else {
        encoder.venc_attr.h264_attr.frame_buf_ratio = SAMPLE_FRAME_BUF_RATIO_DEFAULT;
        encoder.rc_attr.rc_mode = OT_VENC_RC_MODE_H264_CBR;
        encoder.rc_attr.h264_cbr = (ot_venc_h264_cbr){
            .gop = gop, .stats_time = 1, .src_frame_rate = fps, .dst_frame_rate = fps, .bit_rate = bitrate};
    }
    encoder.gop_attr.gop_mode = OT_VENC_GOP_MODE_NORMAL_P; encoder.gop_attr.normal_p.ip_qp_delta = 2;
    return encoder;
}

// 1440p 主路的录像与超高清直播共用编码输出。一次超大 AU 会连续占用板端 SRTP 发送。
// 选用 SDK 的超帧重编路径，将关键帧和增量帧的位预算分别设为 192 KiB、96 KiB。
// 通道已创建且未开始取流，当前板级主路使用普通非卷绕模式。
// 出现超帧时画质由硬编重新分配码字。若 SDK 拒绝策略，记录错误并保留原采集能力。
static void cubee_shape_uhd_access_units(int channel)
{
    ot_venc_super_frame_strategy strategy = {0};
    td_s32 rc = ss_mpi_venc_get_super_frame_strategy(channel, &strategy);
    if (rc != TD_SUCCESS) {
        (void)cubee_sdk_error("venc_super_frame_get", rc);
        return;
    }
    strategy.super_frame_mode = OT_VENC_SUPER_FRAME_REENCODE;
    strategy.reencode_priority = OT_VENC_REENCODE_FRAME_BITS_FIRST;
    // SDK 阈值以 bit 计。超帧策略允许正常参考链继续通过。
    strategy.i_frame_bits_threshold = 192U * 1024U * 8U;
    strategy.p_frame_bits_threshold = 96U * 1024U * 8U;
    rc = ss_mpi_venc_set_super_frame_strategy(channel, &strategy);
    if (rc != TD_SUCCESS) {
        (void)cubee_sdk_error("venc_super_frame_set", rc);
        return;
    }
    fprintf(stderr, "cubee UHD super frame reencode i_bits=%u p_bits=%u\n",
        strategy.i_frame_bits_threshold, strategy.p_frame_bits_threshold);
}

// VPSS0 为录像主路，VPSS2 供检测。直播独立使用 VENC2。
// 与录像规格一致时从 VPSS0 扇出，其他档位用 VPSS1 独立缩放。
// 封面使用 VENC1，副路运行期间继续走现有的扩展输出。
enum { CUBEE_LIVE_VPSS = 1, CUBEE_LIVE_VENC = 2 };
static const ot_mpp_chn cubee_primary_vpss = {OT_ID_VPSS, 0, 0};
static const ot_mpp_chn cubee_live_vpss = {OT_ID_VPSS, 0, CUBEE_LIVE_VPSS};
static const ot_mpp_chn cubee_live_venc = {OT_ID_VENC, 0, CUBEE_LIVE_VENC};

// cubee_hi3516_live 按连接持有唯一副路。资源标志允许失败后按逆序回收。
// 每次 C socket 接管时只申请一个输出实例。
// 该状态只归副路 socket 工作者访问，不改变主路后端图。
// 硬件标志保护逐步失败时的清理，对象未完整建立也能回收。
struct cubee_hi3516_live {
    // 父后端活到副路工作线程结束。
    // 从它复用已有 VI/VPSS 组和设备显示配置，不重新初始化 SYS/VB。
    struct cubee_hi3516 *owner;
    // 绑定只拥有 source 到 VENC2 的边。共享 VPSS0 时不拥有它的配置或图像池。
    const ot_mpp_chn *source;
    struct cubee_venc_reader reader;
    ot_venc_pack packs[CUBEE_PACK_LIMIT];
    // 独立池里的块随副路生命周期创建和释放。
    // 已经被绑定模块借出的块要在销毁 VENC/禁用 VPSS 后才能归还。
    ot_vb_pool pool;
    int fd;
    int user_vb, attached, enabled, encoder, started, bound;
    // 首次进入中继时保存该通道的策略，直连恢复无需猜测硬编默认值。
    ot_venc_super_frame_strategy normal;
    unsigned bitrate;
};

// cubee_live_release 在 live_mutex 内执行。清理失败锁存副路故障，防止重用残留通道。
// 只释放这条连接已登记的 SDK 对象，录像 VENC 0 和 NPU 分析各自保有所有权。
// 清理失手时记录实际 SDK 阶段并禁用后续副路，避免新连接接管不明状态。
static void cubee_live_release(struct cubee_hi3516_live *l)
{
    struct cubee_hi3516 *s = l->owner;
    // 副路区域应在视频编码器仍存在时先解绑。
    // 主路 OSD 句柄属于独立的 state，不随副路释放。
    cubee_osd_release(s->live_osd);
    // 清理完成后撤销软件所有权，后续副路重新从最近确认的属性配置构建画布。
    s->live_osd = NULL;
#define CUBEE_LIVE_CLEAN(call) do { td_s32 rc_ = (call); if (rc_ != TD_SUCCESS) { \
        cubee_sdk_error(#call, rc_); s->live_fault = 1; } } while (0)
    // 先解绑并销毁编码器，返还 VB 后才销毁副路专用池。
    // 先停止上游送帧，再停止下游接收并销毁编码器。
    // 这也归还 VENC 已借用的专用池图像。
    if (l->bound) CUBEE_LIVE_CLEAN(ss_mpi_sys_unbind(l->source, &cubee_live_venc));
    if (l->started) CUBEE_LIVE_CLEAN(ss_mpi_venc_stop_chn(CUBEE_LIVE_VENC));
    if (l->encoder) CUBEE_LIVE_CLEAN(ss_mpi_venc_destroy_chn(CUBEE_LIVE_VENC));
    // 禁用输出后再切换 VB 来源。
    // 物理 VPSS1 释放后，封面可以恢复使用原物理通道。
    if (l->enabled) CUBEE_LIVE_CLEAN(ss_mpi_vpss_disable_chn(0, CUBEE_LIVE_VPSS));
    if (l->attached) CUBEE_LIVE_CLEAN(ss_mpi_vpss_detach_chn_vb_pool(0, CUBEE_LIVE_VPSS));
    // 恢复公共 VB 模式才可重新交给物理通道封面路径使用。
    if (l->user_vb) CUBEE_LIVE_CLEAN(ss_mpi_vpss_set_chn_vb_src(0, CUBEE_LIVE_VPSS, OT_VB_SRC_COMMON));
    // 池属于此副路。
    // 归还失败时维持副路故障状态，让主录像继续优先使用自己的池。
    if (l->pool != OT_VB_INVALID_POOL_ID) CUBEE_LIVE_CLEAN(ss_mpi_vb_destroy_pool(l->pool));
#undef CUBEE_LIVE_CLEAN
    s->live_uses_vpss1 = 0;
    s->live_active = 0;
    // 已经退出取流与发帧阶段，外部没有借用此临时 AU 的未完成调用。
    free(l->reader.data);
    free(l);
}

// cubee_live_close 由副路服务独占调用，主路与录像不会等待副路网络。
// 和属性线程串行清理输出和区域，避免封面在旧 VENC 还绑定时配置 VPSS1。
// 该锁不被主录像取流回调取得。
static void cubee_live_close(void *opaque)
{
    struct cubee_hi3516_live *l = opaque;
    struct cubee_hi3516 *s = l->owner;
    // 打开与回收使用相同的所有权门禁，下一条连接须等此路径返回。
    pthread_mutex_lock(&s->live_mutex);
    cubee_live_release(l);
    pthread_mutex_unlock(&s->live_mutex);
}

// cubee_live_next 只在副路 fd 可读时取流，短轮询让本地取消及时生效。
// 副路的短等待读取让外层及时检查本地连接状态，即使没有帧也不会永久占用套接字线程。
static int cubee_live_next(void *opaque, struct cubee_frame *frame)
{
    struct cubee_hi3516_live *l = opaque;
    // MPI 描述符随编码通道管理，由拥有通道的销毁步骤回收。
    struct pollfd wait = {l->fd, POLLIN, 0};
    int ready = poll(&wait, 1, 50);
    if (ready < 0) return errno == EINTR ? 0 : -errno;
    if (!ready) return 0;
    if (!(wait.revents & POLLIN)) return -EIO;
    // 用状态专属的取流器检查底层 pack 上限及 SPS/PPS。
    return cubee_read_au(&l->reader, frame);
}

// 仅由持有 VENC2 的取流线程在两帧之间调用。TCP 重传会阻塞后续 RTP，
// 减少 720p 关键帧尖峰和平均上行负载，分辨率、节拍、GOP 和水印保持不变。
// 分步更新，只记录失败步骤。超帧策略失败时不撤销已设置的平均码率。
static int cubee_live_budget_apply(void *opaque, enum cubee_live_budget budget)
{
    struct cubee_hi3516_live *l = opaque;
    ot_venc_chn_attr attr = {0};
    td_s32 rc = ss_mpi_venc_get_chn_attr(CUBEE_LIVE_VENC, &attr);
    if (rc != TD_SUCCESS) return cubee_sdk_error("live_attr_get", rc);
    if (!l->bitrate) {
        rc = ss_mpi_venc_get_super_frame_strategy(CUBEE_LIVE_VENC, &l->normal);
        if (rc != TD_SUCCESS) return cubee_sdk_error("live_limits_get", rc);
        l->bitrate = attr.rc_attr.h264_cbr.bit_rate;
    }
    ot_venc_super_frame_strategy strategy = l->normal;
    unsigned rate = l->bitrate;
    if (budget == CUBEE_LIVE_TCP) {
        // 单帧阈值以 bit 计，允许硬编重编完整 AU，不能直接丢弃参考帧。
        rate = 640;
        strategy.super_frame_mode = OT_VENC_SUPER_FRAME_REENCODE;
        strategy.reencode_priority = OT_VENC_REENCODE_FRAME_BITS_FIRST;
        strategy.i_frame_bits_threshold = 12U * 1024U * 8U;
        strategy.p_frame_bits_threshold = 8U * 1024U * 8U;
    }
    // 先更新码率，超帧策略若不支持仍保留码率保护。
    attr.rc_attr.h264_cbr.bit_rate = rate;
    rc = ss_mpi_venc_set_chn_attr(CUBEE_LIVE_VENC, &attr);
    if (rc != TD_SUCCESS) return cubee_sdk_error("live_attr_set", rc);
    rc = ss_mpi_venc_set_super_frame_strategy(CUBEE_LIVE_VENC, &strategy);
    if (rc != TD_SUCCESS) return cubee_sdk_error("live_limits_set", rc);
    fprintf(stderr, "cubee live budget kbps=%u\n", rate);
    return 0;
}

// cubee_live_idr 由副路服务在收到本地 PLI 提示时调用。
// 一次失败只影响本路恢复提示，SDK 返回码在媒体诊断记录。
// IDR 是否真的生成以读取的画面为准。
static int cubee_live_idr(void *opaque)
{
    struct cubee_hi3516_live *l = opaque;
    td_s32 rc = ss_mpi_venc_request_idr(l->reader.channel, TD_TRUE);
    return rc == TD_SUCCESS ? 0 : cubee_sdk_error("live_request_idr", rc);
}

// cubee_open_live 为受控档位建立独立的 VENC，成功后才移交给 socket。
// 同尺寸和帧率复用 VPSS0 输出，避免在 64 MiB MMZ 内再分配四块 4M 原图。
// 需要缩放的档位才取得独立的 VPSS 输出及四块对应大小的 YUV 池。
// 旧 720p 采集配置只允许标准档的另一种编码，尺寸和帧率来自主路规格。
// 连接不能提供任意尺寸、GOP 或码率参数。
static int cubee_open_live(void *opaque, enum cubee_live_quality quality,
                           enum cubee_frame_kind kind, struct cubee_live_stream *stream)
{
    // 穷举受控规格，既防 SDK 属性越界，也使 主控与媒体服务能核对实际输出。
    static const struct { unsigned width, height, bitrate; } profiles[] = {
        [CUBEE_LIVE_ECONOMY] = {640, 360, 700},
        [CUBEE_LIVE_STANDARD] = {1280, 720, 2000},
        [CUBEE_LIVE_HD] = {1920, 1080, 3500},
        [CUBEE_LIVE_UHD] = {2560, 1440, 4000},
    };
    struct cubee_hi3516 *s = opaque;
    if (quality < CUBEE_LIVE_ECONOMY || quality > CUBEE_LIVE_UHD ||
        (kind != CUBEE_FRAME_H264 && kind != CUBEE_FRAME_H265)) return -EINVAL;
    const int legacy = s->video->sensor != SC4336P_MIPI_4M_30FPS_10BIT;
    if (legacy && quality != CUBEE_LIVE_STANDARD) return -ENOTSUP;
    unsigned width = profiles[quality].width, height = profiles[quality].height;
    unsigned fps = legacy ? s->video->fps : 30;
    unsigned bitrate = legacy ? s->video->bitrate : profiles[quality].bitrate;
    unsigned gop = legacy ? s->video->gop : 45;
    int lock = pthread_mutex_lock(&s->live_mutex);
    if (lock) return -lock;
    int result = -EBUSY;
    // 活跃状态或不完整清理状态均拒绝重复取得，避免错误复用同一个 SDK 通道号。
    if (s->live_active || s->live_fault) goto unlock;
    result = -ENOMEM;
    // 零初始化便于失败清理，仅已取得的对象具有所有权标志。
    struct cubee_hi3516_live *l = calloc(1, sizeof(*l));
    if (!l) goto unlock;
    l->owner = s;
    l->pool = OT_VB_INVALID_POOL_ID;
    const int share_input = width == s->video->width && height == s->video->height && fps == s->video->fps;
    l->source = share_input ? &cubee_primary_vpss : &cubee_live_vpss;
    // 在开放取流描述符前取得 C 侧的 AU 持有内存。
    // 启动成功后的每帧处理无须按用户输入增大缓冲。
    l->reader = (struct cubee_venc_reader){malloc(CUBEE_AU_CAPACITY), l->packs,
        CUBEE_LIVE_VENC, width, height, fps, kind, 1};
    if (!l->reader.data) goto fail;
    td_s32 rc;
#define CUBEE_LIVE_CALL(call) do { rc = (call); if (rc != TD_SUCCESS) { result = cubee_sdk_error(#call, rc); goto fail; } } while (0)
    if (!share_input) {
        // 图像池按 SDK 同版本 NV21 对齐规则计算。
        // 每次只分配当前档位对应大小的帧块，不在 Linux 堆分配 YUV。
        ot_pic_buf_attr pic = {.width = width, .height = height,
            .pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420, .bit_width = OT_DATA_BIT_WIDTH_8,
            .compress_mode = OT_COMPRESS_MODE_NONE};
        ot_vb_pool_cfg pool = {.blk_size = ot_common_get_pic_buf_size(&pic), .blk_cnt = 4};
        l->pool = ss_mpi_vb_create_pool(&pool);
        if (l->pool == OT_VB_INVALID_POOL_ID) goto fail;
        // 从同一采集源取得独立输出。旧配置按原采集节拍降帧。
        // 该输出直接绑定副路编码器，应用不额外保留用户态取帧队列。
        ot_vpss_chn_attr vpss = {.width = width, .height = height, .chn_mode = OT_VPSS_CHN_MODE_USER,
            .video_format = OT_VIDEO_FORMAT_LINEAR, .dynamic_range = OT_DYNAMIC_RANGE_SDR8,
            .pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420, .compress_mode = OT_COMPRESS_MODE_NONE,
            .frame_rate = {.src_frame_rate = 30, .dst_frame_rate = (td_s32)fps}};
        // 在启用前绑定专用池。
        // 这样副路启动和失败都不会占用用于主路原图或检测输出的公共缓冲。
        CUBEE_LIVE_CALL(ss_mpi_vpss_set_chn_attr(0, CUBEE_LIVE_VPSS, &vpss));
        CUBEE_LIVE_CALL(ss_mpi_vpss_set_chn_vb_src(0, CUBEE_LIVE_VPSS, OT_VB_SRC_USER)); l->user_vb = 1;
        // 用户池固定绑定在该输出上，保护主路的原图和检测小块。
        CUBEE_LIVE_CALL(ss_mpi_vpss_attach_chn_vb_pool(0, CUBEE_LIVE_VPSS, l->pool)); l->attached = 1;
        CUBEE_LIVE_CALL(ss_mpi_vpss_enable_chn(0, CUBEE_LIVE_VPSS)); l->enabled = 1;
    }
    // 录像和直播使用各自的 CBR 参数与取流描述符。
    // 标准档旧配置使用原有节拍，超高清副路同样控制 RTP 发送尖峰。
    ot_venc_chn_attr encoder = cubee_encoder_attr(kind, width, height, fps, bitrate, gop);
    // 4M 板的副路使用普通 P 帧，允许编码器共用重构帧与参考帧。
    // 旧板沿用既定的帧存布局，不能把此模式套给其它 GOP 结构。
    if (!legacy) {
        if (kind == CUBEE_FRAME_H265) encoder.venc_attr.h265_attr.rcn_ref_share_buf_en = TD_TRUE;
        else encoder.venc_attr.h264_attr.rcn_ref_share_buf_en = TD_TRUE;
    }
    CUBEE_LIVE_CALL(ss_mpi_venc_create_chn(CUBEE_LIVE_VENC, &encoder)); l->encoder = 1;
    if (quality == CUBEE_LIVE_UHD) cubee_shape_uhd_access_units(CUBEE_LIVE_VENC);
    // 注册编码通道后才复用已验证的时间及品牌水印命令。
    // 必须在首帧发送前处理 OSD，避免前几帧意外缺水印。
    if (s->display_op && cubee_osd_apply_channel(&s->live_osd, CUBEE_LIVE_VENC,
                                                s->display_op, s->display, s->display_length)) {
        result = -EIO;
        goto fail;
    }
    ot_venc_start_param start = {.recv_pic_num = -1};
    // VENC 接收启动成功后才绑定 VPSS，避免初始化过程中丢失输入帧。
    CUBEE_LIVE_CALL(ss_mpi_venc_start_chn(CUBEE_LIVE_VENC, &start)); l->started = 1;
    // 添加到 VENC2 的独立绑定，不修改原有 VPSS0 到录像 VENC0 的绑定。
    CUBEE_LIVE_CALL(ss_mpi_sys_bind(l->source, &cubee_live_venc)); l->bound = 1;
    // 该 fd 仅用于短时等待，不在校验期间额外创建消费者线程。
    l->fd = ss_mpi_venc_get_fd(CUBEE_LIVE_VENC);
    // 句柄失败同样释放已经成功建立的 VENC 与 VPSS 绑定。
    if (l->fd < 0) { result = cubee_sdk_error("live_venc_fd", l->fd); goto fail; }
    // 尚无输入时 SDK 可能拒绝提示；首帧是否可解码以取流结果为准。
    (void)cubee_live_idr(l);
#undef CUBEE_LIVE_CALL
    // 全部准备成功才把实例通过接口交给 socket 工作者。
    // 失败时留空交付表，由本方法负责逐项撤回。
    *stream = (struct cubee_live_stream){.context = l, .next = cubee_live_next,
        .keyframe = cubee_live_idr, .close = cubee_live_close};
    if (!legacy && quality == CUBEE_LIVE_STANDARD && kind == CUBEE_FRAME_H264)
        stream->budget = cubee_live_budget_apply;
    // 这一位同时控制属性线程的封面来源及副路显示更新。
    // 必须在释放 live_mutex 前把 SDK 副路与属性状态一起提交。
    s->live_uses_vpss1 = !share_input;
    s->live_active = 1;
    pthread_mutex_unlock(&s->live_mutex);
    return 0;
fail:
    cubee_live_release(l);
unlock:
    pthread_mutex_unlock(&s->live_mutex);
    return result;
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
    const struct cubee_video_profile *video = NULL;
    int result = cubee_board_config(options->board_config_path, &video);
    if (result) { return result; }
    ot_mpp_version version = {0};
    td_s32 rc = ss_mpi_sys_get_version(&version);
    if (rc != TD_SUCCESS) { return cubee_sdk_error("version", rc); }
    // 库和驱动的配套版本在此明确检查，不尝试用结构体强转兼容。
    if (!strstr(version.version, "HI3516CV610_MPP_V1.0.2.0 B051")) { return -ENOTSUP; }
    struct cubee_hi3516 *s = calloc(1, sizeof(*s));
    if (!s) { return -ENOMEM; }
    // 创建锁早于取得任何 SDK 资源，失败可直接释放状态。
    result = pthread_mutex_init(&s->live_mutex, NULL);
    if (result) { free(s); return -result; }
    s->stream_fd = -1; s->lock_fd = -1;
    s->video = video;
    if (options->zones) {
        // 除进程通信外也保护直接调用后端的诊断工具。
        if (!cubee_zone_valid(&options->zones->privacy,true) ||
            !cubee_zone_valid(&options->zones->detection,false)) { cubee_destroy(s); return -EINVAL; }
        s->zones = *options->zones; // 后端生命周期可能超过启动参数所在的函数。
    }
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
    // SC4336P 主路由 VPSS 直接送 VENC，沿用配套 SDK 的紧凑分段布局。
    // 保留四块流水缓冲和编码器的超大帧重编，不能把压缩布局交给 CPU 解析。
    const ot_compress_mode main_mode = online ? OT_COMPRESS_MODE_SEG_COMPACT : OT_COMPRESS_MODE_NONE;
    if (online) {
        yuv.compress_mode = main_mode;
        vb.common_pool[0].blk_size = ot_common_get_pic_buf_size(&yuv);
        vb.common_pool[0].blk_cnt = 4;
        // 分析和截图仍需直接读 NV21，专用小块必须按未压缩格式计算。
        yuv.compress_mode = OT_COMPRESS_MODE_NONE;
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
    // 和上面计算主路公共池时使用同一个模式，避免驱动按更大的步长写入。
    channel.compress_mode = main_mode;
    channel.frame_rate.src_frame_rate = 30;
    channel.frame_rate.dst_frame_rate = (td_s32)video->fps;
    CUBEE_CALL("vpss_chn_attr", ss_mpi_vpss_set_chn_attr(0, 0, &channel));
    CUBEE_CALL("vpss_enable", ss_mpi_vpss_enable_chn(0, 0));
    CUBEE_CALL("vpss_start", ss_mpi_vpss_start_grp(0)); s->vpss_started = 1;
    // 编码器还未创建，VI 尚未绑定，首个可读 IDR 不会来自旧策略。
    result = cubee_install_covers(s); // 先确认全部区域，再允许绑定视频源。
    if (result) goto fail;
    ot_venc_chn_attr encoder = cubee_encoder_attr(video->kind, video->width, video->height, video->fps, video->bitrate, video->gop);
    // 仅在本板的在线主路启用帧存复用。发生超大帧重编后硬件可能插入 I 帧，
    // 仍由编码器提供关键帧及参数集，保持原有码率、码流环和取流上限。
    if (online) {
        if (video->kind == CUBEE_FRAME_H265) encoder.venc_attr.h265_attr.rcn_ref_share_buf_en = TD_TRUE;
        else encoder.venc_attr.h264_attr.rcn_ref_share_buf_en = TD_TRUE;
    }
    CUBEE_CALL("venc_create", ss_mpi_venc_create_chn(0, &encoder)); s->venc = 1;
    if (video->width == 2560 && video->height == 1440) cubee_shape_uhd_access_units(0);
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
    // 可选副路接口只安装在真实 SDK 后端。
    // 占位后端的空方法不会启动支持四档的服务。
    backend->open_live = cubee_open_live;
    backend->context = s; backend->start = cubee_start; backend->stop = cubee_stop;
    backend->destroy = cubee_destroy; backend->request_keyframe = cubee_keyframe; backend->play_opus = cubee_audio_unavailable;
    return 0;
fail:
    cubee_destroy(s);
    return result;
}
