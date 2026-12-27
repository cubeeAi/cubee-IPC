// 录像业务公共接口。调用者传入的配置字符串必须在录制期间有效。
// 所有 UTC 参数使用 Unix 微秒。时间范围左闭右开，采集时间独立计时。
// 除删除与回放的业务码接口外，函数以零表示成功，负 errno 表示错误。
#ifndef CUBEE_RECORDING_H
#define CUBEE_RECORDING_H
#include "cubee_storage.h"
#include "cubee_frame.h"
#include "cubee_zones.h"
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

// 规则使用原图万分比坐标，区域与直线复用相同端点结构。
// 规则 ID 持久化进索引，在单次配置内不得重名。
struct cubee_detection_rule {
    char id[65], behavior[20];
    int x1, y1, x2, y2;
};

// 设备的现场配置提供至多四个独立规则槽位。
// 平台未下发检测参数时沿用本机 enabled。
struct cubee_detection_config {
    bool enabled;
    unsigned count;
    struct cubee_detection_rule rules[4];
};

// 通道零的完整属性。present 区分空数组与禁用通道。
// 目标按来报顺序存储，空串表示余下槽位未使用。
struct cubee_detection_settings {
    bool present, enabled, automatic;
    // 保留原始百分比便于回读，运行档由检测工作者另行计算。
    unsigned sensitivity;
    char types[4][8];
};

// 单次存在区间的首次确认。采集线程只复制事实，写者用同源视频换算 UTC。
// policy 是上层返回的生效代际，防止等待视频的旧命中在重新开启后补发。
struct cubee_notice {
    uint64_t pts, policy;
    char detection[65], target[8];
};

// 一个录像任务独占一个写者。检测和音频共享采集媒体的单调时间轴。
// auto_mount 为空时只接受已挂载目录，不主动选择挂载对象。
// segment_seconds 控制物理文件时长，事件可跨越多个这样的文件。
struct cubee_recording_options {
    struct cubee_storage_options storage;
    struct cubee_mount_identity *auto_mount;
    bool enabled;
    // 仅支持连续和事件两种互斥模式。
    const char *mode;
    unsigned segment_seconds, usage_percent, max_segments, sync_seconds;
    // 零配额表示只执行使用百分比和保留余量检查。
    uint64_t max_bytes, reserve_bytes;
    struct cubee_detection_config detection;
    // 事件前录、尾录和重触发间隔均以秒计。
    // cover 由设备侧授权上传主机列表决定，禁用时不触发截图。
    bool audio, stop_when_inactive, cover;
    unsigned pre_record_sec, post_record_sec, retrigger_sec;
    struct cubee_detection_settings policy;
    // 写者持有这一次采集的配置副本，切换时随旧事件和预录队列一起回收。
    struct cubee_zones zones;
    uint64_t privacy_epoch;
    // 自动挂载时借用设备的启动检查入口，保持同一份 FAT 修复状态。
    // 上下文须存活至 stop 返回，重取写者时会在工作线程中同步调用。
    int (*prepare)(void *context);
    void *prepare_context;
    // 上层持有上下文至写者停止。采样时仅查询代际，零表示不订阅。
    // 写者交付时字符串仅借用到回调返回，录像身份尚未分配时为空。
    void *notice_context;
    uint64_t (*notice_policy)(void *);
    void (*notify)(void *,const struct cubee_notice *,const char *occurred,const char *recording);
};

// 校验完整本机配置。平台字段解析函数只覆盖平台有权设置的部分。
// 若属性合法但选择了其他硬件通道，单独返回 -ENOTSUP。
int cubee_recording_validate(const struct cubee_recording_options *options);
int cubee_recording_settings(const char *json, size_t size, struct cubee_recording_options *inout);
int cubee_detection_settings_read(const char *json, size_t size, struct cubee_detection_settings *out);

// 成功启动持有采集引用和写入锁。stop 同步等待资源归还并销毁实例。
// 检测更新只影响后续观察，不改写历史文件。
struct cubee_capture;
struct cubee_recorder;
int cubee_recorder_start(struct cubee_capture *, const struct cubee_recording_options *, struct cubee_recorder **);
// 配置事务在持久化前等首次提交或事件待命，超时后仍由调用者停止候选。
int cubee_recorder_ready(struct cubee_recorder *);
int cubee_recorder_stop(struct cubee_recorder *);
// 录制运行期间需等待真实检测观察或通道释放成功。
int cubee_recorder_detection(struct cubee_recorder *, const struct cubee_detection_settings *);

// 查询仅返回有提交索引的文件，游标为物理段身份，调用者负责释放 JSON。
// 定位返回包含目标时刻的整个可恢复 GOP。
int cubee_recording_query(const struct cubee_storage_options *, int64_t from_us, int64_t to_us,
                          unsigned limit, const char *after, char **json);
int cubee_recording_locate(const struct cubee_storage_options *, int64_t target_us, char **json);

// 删除返回静态结果码，空串表示已删除或已确认不存在。
// 在录制时须传入当前写者，停录时传 NULL，操作逐条完成。
const char *cubee_recording_check_deletion(const struct cubee_storage_options *, const char *volume);
const char *cubee_recording_delete(const struct cubee_recording_options *, struct cubee_recorder *,
                                   const char *volume, const char *id);

// 回放只读一个分片，切换物理文件时重新确认参数集和摘要。
// 起播位置为覆盖请求时刻的关键帧，可能早于请求时间。
struct cubee_playback_reader;
struct cubee_recording_range { int64_t start_us, end_us; };
struct cubee_playback_info {
    int64_t end_us, position_us;
    // range 仅代表起播点所在的连续范围，可短于用户请求窗口。
    struct cubee_recording_range range;
    bool has_audio;
};

// 音视频数据均借用到下次读取或关闭，异步使用必须另存。
// AAC 时间戳独立于视频采样时钟，每帧对应 1024 个采样点。
struct cubee_playback_aac { int64_t at_us; const uint8_t *payload; size_t size; };
struct cubee_playback_frame {
    struct cubee_frame frame;
    // 音频块不补静音，缺音的 GOP 只返回视频。
    struct cubee_playback_aac audio[40];
    unsigned audio_count;
    int64_t at_us;
    struct cubee_recording_range range;
};

// 成功返回 NULL，读完返回 "EOF"，其他失败返回业务错误字面量。
// 每个 reader 只允许单线程进入，结束后必须调用 close。
const char *cubee_recording_open_playback(const struct cubee_storage_options *, const char *id,
    int64_t at_us, int64_t end_us, struct cubee_playback_reader **out, struct cubee_playback_info *info);
const char *cubee_recording_next(struct cubee_playback_reader *, struct cubee_playback_frame *);
int cubee_recording_close_playback(struct cubee_playback_reader *);

// 只允许导出卷号、时间窗和修订号完全匹配的已完成录像。
// 不可用返回 -ENOENT，超限返回 -EFBIG，不支持的结构返回 -ENOTSUP。
// read 类似 POSIX read，失败直接返回负 errno。上传完毕仍应复核 check。
struct cubee_export_reader;
struct cubee_export_scope {
    // id 为平台录像身份。
    // 卷号不为空时必须与真实 FAT 卷号相同。
    const char *id, *volume;
    int64_t start_us, end_us;
    // 原始媒体修订为零。
    // max_bytes 包含初始化块和每个分片头。
    uint64_t revision, max_bytes;
};
int cubee_recording_export(const struct cubee_storage_options *, const struct cubee_export_scope *,
                           struct cubee_export_reader **out, uint64_t *size);
ssize_t cubee_export_read(struct cubee_export_reader *, void *data, size_t size);
int cubee_export_check(struct cubee_export_reader *);
int cubee_export_close(struct cubee_export_reader *);

// 每次只借出一条待发消息的副本，成功返回后由调用者 free(*json)。
// -ENOENT 表示当前无待发项。part 为本包成功后传给 mark 的序号。
int cubee_recording_report(const struct cubee_storage_options *, char file_id[65], unsigned *part, char **json);
int cubee_recording_report_mark(const struct cubee_storage_options *, const char *file_id, unsigned part);

// 封面状态与原本地持久字段一一对应。只保存资源引用，不保存上传地址。
// request_ts 与 next_at 按 Unix 秒计，pts 为采集单调微秒。
// result 为完整 JSON 正文，无结果时首字符为零。
struct cubee_cover {
    char file_id[65], recording_id[65];
    uint64_t pts;
    // 旧封面缺省为零，隐私策略改变后不得再上传旧图片。
    uint64_t privacy_epoch;
    size_t size;
    char sha256[65], request_id[65], media_ref[257], expires_at[65];
    // 重试保留原始请求时间，下一次调度只比较 next_at。
    int64_t request_ts, next_at;
    unsigned attempts;
    // 完成上传后仍可能需要单独发送结果，两个状态分别持久化。
    bool done, result_sent;
    char result[2049];
};

// 隐私代际与有界上传互斥。更新者用 end 提交，上传者只读检查后用 release 解锁。
// 已完成的上报结果仍可重投，历史本地封面不被改写。
void cubee_cover_policy_begin(void);
// 两种图片复用同一 JPEG 尺寸和帧头检查，不解码或转存图像。
bool cubee_jpeg(const uint8_t *, size_t);
void cubee_cover_policy_end(uint64_t epoch);
bool cubee_cover_current(const struct cubee_cover *cover);
void cubee_cover_policy_release(void);

// next 仅交付已到重试时间或尚未确认结果的记录。
// 调用者负责释放读取的 JPEG，修改状态后显式调用 update 原子提交。
int cubee_cover_next(const struct cubee_storage_options *, struct cubee_cover *out);
int cubee_cover_image(const struct cubee_storage_options *, const struct cubee_cover *, uint8_t **jpeg);
int cubee_cover_update(const struct cubee_storage_options *, const struct cubee_cover *);

#endif
