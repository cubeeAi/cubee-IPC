// B051 的独立 VPSS 输出与录像共用传感器。模型、数据集和通道按实例配对释放。
// 与硬件相关的调用均在控制线程内完成，VENC 的取流回调不等待推理。
#define _POSIX_C_SOURCE 200809L
#include "detection_hi3516.h"
#include "detection_cpu.h"
#include "ss_mpi_vpss.h"
#include "ss_mpi_sys_mem.h"
#include "svp_acl.h"
#include "svp_acl_mdl.h"
#include "svp_acl_ext.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

// 部署清单验证厂家模型的 SHA-256；此路径由本机管理员提供，控制请求不能给出路径。
#define CUBEE_DETECT_MODEL "/etc/cubee/models/recording-640.om"
// 固定文件长度还用于流式读取，摄像头进程不会在 Linux 堆上先另存一份 OM。
#define CUBEE_MODEL_BYTES 7547906 // Hi3516CV610 原始 CPU 后处理模型的文件字节数。
// cubee_detector 拥有分析路径的全部资源；零初始化状态可交给 close。
struct cubee_detector {
    // model 是 SDK 设备内存。加载后运行时仍借用该地址，必须先卸载再释放。
    void *model; // 由 ACL 分配，文件关闭后仍需存活到 unload。
    // id 由 ACL 分配，是否已取得有效 ID 由 loaded 单独记录。
    uint32_t id; // 零也可能是有效槽号，不能依靠其值判断是否需要卸载。
    // 每秒核对一次两类实时可用内存，压力过高时由调用方回收本分析代际。
    struct cubee_motion motion; // 仅在选择移动类型且采集连续时沿用亮度基线与区域轨迹。
    uint64_t motion_pts;
    unsigned samples; // 仅供串行调用方节流内存检查，溢出不影响帧时间戳。
    // 四个所有权标志分别对应全局运行时、设备、模型和专用 VPSS 输出。
    int acl, device, loaded, channel;
    // 描述符保存本次加载模型的实际布局，构建数据集时逐项核对。
    svp_acl_mdl_desc *desc;
    // sets[0] 接收图像和两块工作区，sets[1] 只收一个检测头。
    svp_acl_mdl_dataset *sets[2];
    // mem 是实际分配，buffers 是指向它们的包装句柄，两者分别释放。
    void *mem[4];
    svp_acl_data_buffer *buffers[4]; // 包装对象的销毁不替代对 mem 的释放。
};
// MMZ 记录系统总余量。装载前后都要能取得可靠的 KiB 数值。
static long cubee_mmz_kib(void)
{
    FILE *stream = fopen("/proc/umap/media-mem", "r");
    char line[512]; // 只需读取汇总计数，避免一次载入整个内核表。
    long value = -1; // 读不到单位匹配的字段时以失败处理，不能默认为富余内存。
    if (!stream)
        return -1;
    while (fgets(line, sizeof(line), stream)) {
        // B051 同一份表中还列出各块地址，只从汇总行读取余量，不解析物理地址。
        const char *pos = strstr(line, "remain=");
        if (pos && sscanf(pos, "remain=%ldKB", &value) == 1)
            break;
    }
    return fclose(stream) == 0 ? value : -1; // 即使已读到值也要检查 proc 流是否正常关闭。
}

// Linux MemAvailable 与 MMZ 分开取值，在已有录像下限制首次装载。
static long cubee_available_kib(void)
{
    FILE *stream = fopen("/proc/meminfo", "r");
    char line[160]; // 按 Linux 的 kB 字段解析，不用空闲页代替可回收余量。
    long value = -1;
    if (!stream)
        return -1;
    while (fgets(line, sizeof(line), stream))
        if (sscanf(line, "MemAvailable: %ld kB", &value) == 1)
            break;
    return fclose(stream) == 0 ? value : -1;
}

// cubee_pack 校验 VPSS 图像布局，在两块 SDK 平面均已映射后转换本帧。
static int cubee_pack(const ot_video_frame *v, unsigned char *dst, struct cubee_motion *motion,
                      unsigned sensitivity, int *moved)
{
    if (v->width != 640 || v->height != 360 || // 如果输出尺寸改变，固定的补边和逆坐标换算将失效。
        v->pixel_format != OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420)
        return -1;
    if (v->stride[0] < 640 || v->stride[1] < 640 || v->stride[0] > 4096 || v->stride[1] > 4096 ||
        !v->phys_addr[0] || !v->phys_addr[1])
        return -1;
    // 在确认宽、高与两路步幅上限后计算映射长度，色度平面只有一半行数。
    unsigned yl = v->stride[0] * 360,
             cl = v->stride[1] * 180; // 色度在垂直方向二分采样，但按 SDK 给的独立步幅寻址。
    const unsigned char *yplane = ss_mpi_sys_mmap(v->phys_addr[0], yl); // 只映射 SDK 告知的亮度平面，不假定两个平面物理相邻。
    if (!yplane)
        return -1;
    // 纯移动模式只访问亮度平面，既不装载模型也不映射色度。
    if (motion)
        *moved = cubee_motion_sample(motion, yplane, v->stride[0], sensitivity);
    if (!dst)
        return ss_mpi_sys_munmap(yplane, yl) ? -1 : 0;
    // 两个平面分别映射。第二次映射失败仍要归还第一次成功的映射。
    const unsigned char *cplane = ss_mpi_sys_mmap(v->phys_addr[1], cl);
    int rc = cplane ? 0 : -1; // 后续清理任一映射失败都应丢弃本次分析结果。
    if (cplane) {
        cubee_detection_pack_nv21(yplane, v->stride[0], cplane, v->stride[1], dst);
        if (ss_mpi_sys_munmap(cplane, cl))
            rc = -1;
    }
    if (ss_mpi_sys_munmap(yplane, yl)) // 只有两个映射都释放才允许下一次取帧。
        rc = -1;
    return rc;
}

// 单次装载或单次取帧失败时也走这条清理路径。每个标志只在 SDK 成功后设置。
int cubee_detector_close(struct cubee_detector **owner)
{
    struct cubee_detector *s = *owner; // 所有句柄由这个唯一上下文登记。
    if (!s)
        return 0;
    int rc = 0; // 继续尝试清理其余独立资源，最终返回累计失败。
    // 停止产生分析帧，录像使用的通道 0 和封面使用的通道 1 仍由原所有者管理。
    if (s->channel && ss_mpi_vpss_disable_chn(0, 2)) // 只释放该实例实际启动的低频通道。
        rc = -EIO;
    for (unsigned i = 0; i < 4; i++) {
        if (s->buffers[i] &&
            svp_acl_destroy_data_buffer(s->buffers[i])) // 先移除借用设备地址的描述对象。
            rc = -EIO;
        if (s->mem[i] && svp_acl_rt_free(s->mem[i])) // 即使创建包装对象失败也可能已经分配底层内存。
            rc = -EIO;
    }
    for (unsigned i = 0; i < 2; i++) {
        if (s->sets[i] &&
            svp_acl_mdl_destroy_dataset(s->sets[i])) // 不对模型额外调用未创建的数据集析构。
            rc = -EIO;
    }
    // 描述符不拥有模型本体，销毁描述符之后仍须显式卸载模型。
    if (s->desc && svp_acl_mdl_destroy_desc(s->desc)) // 模型描述信息和模型运行时 ID 具有各自的生命周期。
        rc = -EIO;
    if (s->loaded &&
        svp_acl_mdl_unload(s->id)) // 有描述符创建失败的路径，此时已加载的模型仍要卸载。
        rc = -EIO;
    if (s->model && svp_acl_rt_free(s->model)) // 装载失败同样可能已经取得模型内存。
        rc = -EIO;
    // 本实例不触碰录像侧 SYS/VB，全局 finalize 仅对应这条分析路径的 ACL 初始化。
    if (s->device && svp_acl_rt_reset_device(0)) // 清除本线程设备上下文后才可退出 ACL。
        rc = -EIO;
    if (s->acl && svp_acl_finalize()) // 初始化在首次读取时完成，同一实例只配对一次。
        rc = -EIO;
    free(s);
    *owner = NULL; // 外层兜底清理可以安全地重复调用。
    return rc;
}

// 这份配套 OM 输入含两块厂商工作内存，不能把另一种检测头当成相同布局解析。
static int cubee_model_open(struct cubee_detector *s)
{
    // 四项字节数来自已核对的 B051 OM 描述符，先核对再提交设备内存申请。
    static const size_t sizes[] = {1228800, 128, 3132928, 2822400}; // 顺序是 BGR、两块工作区、浮点检测头。
    svp_acl_mdl_io_dims dims = {0};
    uint32_t cpu_tasks = 0; // 此实现没有 AI CPU 调度线程，存在这类任务的模型应被拒绝。
    struct stat sb; // 通过已打开的句柄核对文件类型和大小。
    // 1440p30 H.265 并行采音时，实板 AI/AO DMA 和帧缓冲共占 44 KiB。
    // 首次装载留出 64 KiB 并发音频额度；装载后仍必须达到原有的 8 MiB MMZ 余量。
    if (cubee_mmz_kib() < 24 * 1024 - 64 || cubee_available_kib() < 18 * 1024)
        return -ENOMEM;
    // 路径只来自设备安装位置；私有控制包不接收模型名、下载地址或文件内容。
    FILE *f = fopen(CUBEE_DETECT_MODEL, "rb"); // 文件仅在把模型读入 ACL 内存时保持打开。
    if (!f)
        return -errno;
    int result = -EINVAL; // 普通文件和固定长度验证通过前不初始化设备。
    // 使用同一个打开的描述符读取模型，大小与产品已校验的 CPU 后处理 OM 精确匹配。
    if (!fstat(fileno(f), &sb) && S_ISREG(sb.st_mode) && sb.st_size == CUBEE_MODEL_BYTES) {
        result = -EIO;
        if (!svp_acl_init(NULL)) {
            s->acl = 1; // 后续任何步骤失败均须配对 finalize。
            if (!svp_acl_rt_set_device(0)) {
                s->device = 1; // 即使随后分配模型失败，当前线程也已选择 NPU 设备。
                if (!svp_acl_rt_malloc(&s->model, CUBEE_MODEL_BYTES,
                                       SVP_ACL_MEM_MALLOC_NORMAL_ONLY) &&
                    fread(s->model, 1, CUBEE_MODEL_BYTES, f) == CUBEE_MODEL_BYTES)
                    result = 0;
            }
        }
    }
    if (fclose(f)) // 文件错误不能带着未经确认的模型内容继续执行。
        result = -EIO;
    if (result)
        return result;
    // 模型文件已读完并关闭；下面只向 ACL 传递本实例持有的设备缓冲。
    if (svp_acl_mdl_load_from_mem(s->model, CUBEE_MODEL_BYTES, &s->id))
        return -EIO;
    s->loaded = 1; // 从此开始由运行时持有模型引用。
    // 只支持无需额外 AI CPU 任务的 CPU 后处理输出；其他检测头返回明确错误。
    s->desc = svp_acl_mdl_create_desc(); // 从刚加载的模型读取布局，不直接信任文件名。
    if (!s->desc || svp_acl_mdl_get_desc(s->desc, s->id) ||
        svp_acl_ext_get_mdl_aicpu_task_num(s->id, &cpu_tasks) || cpu_tasks ||
        svp_acl_mdl_get_num_inputs(s->desc) != 3 || svp_acl_mdl_get_num_outputs(s->desc) != 1 ||
        svp_acl_mdl_get_output_dims(s->desc, 0, &dims) || dims.dim_count != 3 ||
        dims.dims[0] != 1 || dims.dims[1] != 84 || dims.dims[2] != CUBEE_DETECT_ANCHORS ||
        svp_acl_mdl_get_output_data_type(s->desc, 0) != SVP_ACL_FLOAT)
        return -EINVAL;
    // 输入集或输出集只创建了一半时，也由调用方统一释放。
    s->sets[0] = svp_acl_mdl_create_dataset();
    s->sets[1] = svp_acl_mdl_create_dataset(); // 输出和输入是两套数据集，不能互换绑定顺序。
    if (!s->sets[0] || !s->sets[1])
        return -ENOMEM;
    // 以描述符实际步幅建缓冲，固定布局才允许用 8400 的步长读取张量。
    for (unsigned i = 0; i < 4; i++) {
        size_t size = i == 3 ? svp_acl_mdl_get_output_size_by_index(s->desc, 0)
                             : svp_acl_mdl_get_input_size_by_index(s->desc, i);
        size_t stride = i == 3 ? svp_acl_mdl_get_output_default_stride(s->desc, 0) // 输出行跨越全部候选，不能沿用图像输入的步幅。
                               : svp_acl_mdl_get_input_default_stride(s->desc, i);
        if (size != sizes[i] || !stride || (i == 3 && stride != CUBEE_DETECT_ANCHORS * sizeof(float))) // 布局不匹配必须在绑定缓冲前退出。
            return -EINVAL;
        // 使用模型给出的默认步幅建立各个缓冲描述，禁止把输出当成紧密 HWC 排列。
        if (svp_acl_rt_malloc(&s->mem[i], size, SVP_ACL_MEM_MALLOC_NORMAL_ONLY))
            return -ENOMEM;
        // 图像槽位先填充 114 供 letterbox 使用，工作区及输出在首帧前置零。
        memset(s->mem[i], i == 0 ? 114 : 0, size);
        s->buffers[i] = svp_acl_create_data_buffer(s->mem[i], size, stride); // SDK 包装对象借用设备内存，两个句柄分别登记。
        if (!s->buffers[i] || svp_acl_mdl_add_dataset_buffer(s->sets[i == 3], s->buffers[i]))
            return -EIO;
    }
    // 装载后以实际系统余量检查准入，不能用存储容量代替实时内存。
    if (cubee_mmz_kib() < 8192 || cubee_available_kib() < 12288) // 装载成功后的剩余量决定是否允许持续使用分析通道。
        return -ENOMEM;
    return 0;
}

// cubee_detector_open 在模型就绪后才启用传感器输出，失败由调用方回收已加载模型。
// 分离模型和通道的所有权，也允许独立测试使用已生成的输入复核正式后处理。
static int cubee_detector_open(struct cubee_detector *s, int objects)
{
    // 仅选择通用移动时，VPSS 输出独立运行，不占用 OM 和 NPU 工作区。
    if (objects) {
        int rc = cubee_model_open(s);
        if (rc)
            return rc;
    }
    ot_vpss_chn_attr a = {0};
    // 输入宽高比为 16:9，模型上下补边各 140 像素，取帧队深固定为 1。
    a.width = 640;
    a.height = 360; // 保持主画面的宽高比，纵向补边在预处理阶段完成。
    a.depth = 1; // 分析端停顿时不积累一串等待推理的旧画面。
    a.chn_mode = OT_VPSS_CHN_MODE_USER; // 固定分析输出尺寸，不让 SDK 跟随主录像宽高。
    a.video_format = OT_VIDEO_FORMAT_LINEAR;
    a.dynamic_range = OT_DYNAMIC_RANGE_SDR8; // 输入转换只处理 8 位 SDR 亮度和色度。
    a.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420; // NV21 的色度顺序与转换循环一致。
    a.compress_mode = OT_COMPRESS_MODE_NONE; // 像素转换只解释线性 NV21 平面。
    // 组输入是 30 fps，由硬件输出控制到 3 fps；检测采样频率独立于主码流帧率。
    a.frame_rate.src_frame_rate = 30;
    a.frame_rate.dst_frame_rate = 3; // 以设备采集节拍限频，不用用户态睡眠模拟帧率。
    if (ss_mpi_vpss_set_chn_attr(0, 2, &a) || ss_mpi_vpss_enable_chn(0, 2))
        return -EIO;
    s->channel = 1; // 只有 enable 成功后才承担 disable 责任。
    return 0;
}

// CCP1 操作 4 的版本化结果头固定 12 字节；单个有效观察也可以包含零个框。
int cubee_detector_read(struct cubee_detector **owner, const struct cubee_zones *zones,
                        const unsigned char *policy, unsigned char *out, size_t cap,
                        size_t *written)
{
    // 入参版本和长度已经过 dispatch 配对校验；旧调用者只需要九字节框。
    int scored = policy && policy[0] == 2;
    if (cap < 12U + 32U * (scored ? 10U : 9U) || !written) // 取 SDK 帧以前先验证最坏输出容量，失败不占用分析资源。
        return -EINVAL;
    *written = 0; // 失败响应的有效载荷始终为空。
    // 在首次有录像分析需求时才取得所有权，空闲或仅直播时不装载模型。
    unsigned mask = policy ? policy[1] : CUBEE_OBJECT_MASK, sensitivity = policy ? policy[2] : 50;
    int objects = (mask & CUBEE_OBJECT_MASK) != 0; // 掩码只有移动位时绕过模型推理和张量后处理。
    // 在 NPU 和纯帧差之间切换时先归还旧资源，避免双开 VPSS 2。
    if (*owner && objects != (*owner)->loaded) {
        int rc = cubee_detector_close(owner); // 切换取帧模式必须先释放持有该通道的旧检测器。
        if (rc)
            return rc;
    }
    if (!*owner) {
        *owner = calloc(1, sizeof(**owner));
        if (!*owner)
            return -ENOMEM;
        // 只有当前实例读取掩码，控制线程更换选区时先释放整个旧实例。
        cubee_motion_zones(&(*owner)->motion,zones);
        int rc = cubee_detector_open(*owner, objects);
        if (rc) {
            int cleanup = cubee_detector_close(owner); // 释放异常比初始装载错误更需优先暴露。
            return cleanup ? cleanup : rc;
        }
    }
    struct cubee_detector *s = *owner;
    // 压力检查频率约为一秒一次；低内存通过错误响应触发释放和有限退避。
    if ((s->samples++ % 3) == 0 && (cubee_mmz_kib() < 8192 || cubee_available_kib() < 12288)) {
        s->motion.ready = 0;
        return -ENOMEM;
    }
    ot_video_frame_info f = {0}; // 帧信息仅在一次取帧和归还之间有效。
    // 取帧有时限，传感器停顿时控制工作者可以退出。失败也会使下一帧重新建立基线。
    if (ss_mpi_vpss_get_chn_frame(0, 2, &f, 650)) {
        s->motion.ready = 0;
        return -ETIMEDOUT;
    }
    // 使用原始 VPSS 采集 PTS，与同组主路录像的采集时钟对齐。
    uint64_t pts = f.video_frame.pts; // 在向 SDK 归还帧前保存本次采集时刻。
    int moved = 0; // 移动强度来自当前亮度网格，不能由目标模型分数代替。
    // 取消移动、两次有效采样间隔超过 750 ms 或 PTS 回退时重新建立基线。
    if (!(mask & CUBEE_MOTION_MASK) || pts <= s->motion_pts || pts - s->motion_pts > 750000)
        s->motion.ready = 0; // 缺少连续基线时首帧只重建亮度参考。
    s->motion_pts = pts;
    int packed = cubee_pack(&f.video_frame, s->mem[0], mask & CUBEE_MOTION_MASK ? &s->motion : NULL,
                            sensitivity, &moved); // 返回前已将有效区域拷入模型持有的内存。
    // 同步执行 NPU 前已归还 SDK 帧，写卡和平台连接不持有此通道的缓冲。
    if (ss_mpi_vpss_release_chn_frame(0, 2, &f) || packed || !pts) {
        s->motion.ready = 0;
        return -EIO;
    }
    // 推理失败时本次结果不会交给 Go，也不能为下一次移动结果提供证据。
    if (objects && svp_acl_mdl_execute(s->id, s->sets[0], s->sets[1])) {
        s->motion.ready = 0;
        return -EIO;
    }
    // 头部保留位显式为零，接收方遇到未知布局会拒绝，以免污染录像时间轴。
    memset(out, 0, 12);
    out[0] = policy ? policy[0] + 1 : 1; // 空请求返回 v1，显式策略版本一和二分别返回 v2 和 v3。
    out[3] = moved == 2 ? CUBEE_MOTION_MASK : 0; // 零框也可能出现强移动，头部命中位由同一张 VPSS 帧产生。
    out[2] = moved != 0; // v2 和 v3 的已确认移动不占用空间框。
    for (unsigned i = 0; i < 8; i++)
        out[4 + i] = (unsigned char)(pts >> (8 * i));
    *written = 12; // 纯移动或零目标回复使用完整时间头，允许录像水位继续推进。
    if (!objects)
        return 0;
    // 同步借用本次检测头和请求内的接续下限，响应失败时废弃本次移动观察。
    int rc = scored ? cubee_detections_scored(s->mem[3], mask & CUBEE_OBJECT_MASK, policy + 3, out, written) :
                      cubee_detections_selected(s->mem[3], mask & CUBEE_OBJECT_MASK, sensitivity, out, written);
    if (rc)
        s->motion.ready = 0;
    return rc;
}
