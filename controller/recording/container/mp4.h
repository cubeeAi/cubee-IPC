// ISO BMFF 子集限定为无 B 帧 AVC/HEVC 与 16k 单声道 AAC-LC。
// 录制和回看共用时钟、帧大小和轨道边界。
#ifndef CUBEE_MP4_H
#define CUBEE_MP4_H
#include "private.h"

// 参数集依序为 VPS/SPS/PPS，AVC 不使用首槽。
// 只复制参数集，其他媒体仅在 GOP 生命周期内持有。
struct cubee_parameters {
    uint16_t width, height, len[3];
    uint8_t kind, data[3][4096];
};

// 视频 duration 单位为微秒，音频为 16k 刻度。
// 读者借用分片区；写者单独分配并在入盘后释放。
struct cubee_sample { uint8_t *data; unsigned size, duration; bool key; };
struct cubee_gop {
    // 采样数组是上限，只有 count 和 audio_count 以内的元素有效。
    struct cubee_sample video[MAX_SAMPLES], audio[40];
    unsigned count, audio_count, bytes;
    // 写入时 pts 为硬件单调微秒，读取后相对当前物理段。
    uint64_t pts, audio_pts, duration;
    int64_t utc;
};

// 初始化块由调用者释放。读取时拒绝参数集不齐或轨道不符。
int cubee_parameters_check(struct cubee_parameters *);
int cubee_make_init(const struct cubee_parameters *, bool audio, uint8_t **out, unsigned *len);
int cubee_parse_init(const uint8_t *, unsigned, uint8_t kind, bool audio, struct cubee_parameters *);
int cubee_mux(const struct cubee_gop *, unsigned number, uint64_t origin, uint8_t **data, unsigned *size);
int cubee_demux(uint8_t *, unsigned, unsigned number, const struct cubee_part *, bool audio, struct cubee_gop *);
// 导出多个成员时统一调整基准，原文件不被修改。
int cubee_rebase(uint8_t *, unsigned, unsigned number, int64_t delta);
// 读取时校验整个初始化块或指定完整分片的摘要。
int cubee_read_chunk(int fd, uint64_t offset, unsigned length, const char *sha, uint8_t **out);
#endif
