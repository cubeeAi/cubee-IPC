// 回放控制线程持有全部状态和网络对象，录像帧只借用到下一次读取。
#ifndef CUBEE_PLAYER_H
#define CUBEE_PLAYER_H
#include "cubee_playback.h"
#include "cubee_recording.h"
#include "json_fields.h"
#define CUBEE_PLAY_TOPIC "cubee.ipc.playback.v1"

// 初始选择、打开及拖动共用同一套窗口参数。
struct cubee_selection {
    // 身份最大为六十四个 UTF-8 字符。
    // 预留每个字符四字节和终止符。
    char id[257];
    // play 控制是否定位后立即播放。
    // 间隙策略在当前窗口内沿用，拖动不更换策略。
    bool play,audio,stop_gap;
    int64_t at,end;
};

// 已终结请求缓存 60 秒。同一 ID 冲突时只回复拒绝码。
struct cubee_saved {
    // id 只在当前观看会话有效。
    // wire 在下一次终态变更时被替换。
    char id[40],*wire;
    uint8_t digest[32];
    int64_t completed;
    // 被替换的请求需在新状态快照中携带原操作代号。
    // 保存独立数值，避免用当前播放器代号替代历史事实。
    uint64_t generation;
};

// 音频编码子进程通过单个全双工 Unix 流与主控通信。
// 每次输入 64ms AAC，最多得到四个 20ms Opus 包。
struct cubee_decoded {
    int64_t at;
    size_t size;
    uint8_t data[1275];
};

struct cubee_decoder {
    int pid,fd;
    // expected 跟踪 AAC 的下一采样时刻。
    // next 是解码后下一个二十毫秒 Opus 包的起点。
    int64_t expected,next;
    // 按需分配，未启用声音的播放不占用此队列。
    // 队列长度受单批最大 AAC 样本数约束。
    struct cubee_decoded *pending;
    unsigned count;
};

// 控制线程只保留最近一次尚未完成的意图。
// 文件工作者即使仍在访问卡片，也不能覆盖这里记录的代次。
enum cubee_play_action {
    CUBEE_PLAY_NONE, CUBEE_PLAY_OPEN, CUBEE_PLAY_SEEK,
    CUBEE_PLAY_RESUME, CUBEE_PLAY_PAUSE, CUBEE_PLAY_STOP
};
struct cubee_prepare_job;
struct cubee_pending {
    enum cubee_play_action action;
    // 初始录像没有 DataChannel 请求号，此时 reply 为空。
    struct cubee_saved *reply;
    // 旧读取者清理与新目标准备共用同一份时间预算。
    int64_t until;
};

// 只保存一个当前读取者，切换之前必须关闭旧句柄。
// 媒体时钟跨操作单调递增，录像时间则允许任意跳转。
struct cubee_player {
    struct cubee_room *room;
    const struct cubee_playback_scope *scope;
    const struct cubee_storage_options *storage;
    const char *device,*session,*executable;
    struct cubee_selection selection;
    // job 可晚于上一代取消才返回，只有 join 后才能接收工作者的结果。
    // 所有房间、消息缓存和播放状态仍只由会话线程读写。
    struct cubee_prepare_job *job;
    struct cubee_pending pending;
    const atomic_bool *cancel;
    // 由工作线程单独持有。
    // 关闭后 frame 内任何指针均不可继续使用。
    struct cubee_playback_reader *reader;
    struct cubee_playback_frame frame;
    struct cubee_playback_info info;
    struct cubee_decoder audio;
    const char *phase,*error,*reason;
    // 请求时间、实际位置和下一段起点都是 UTC 微秒。
    // 心跳和发送调度使用单调时钟。
    int64_t requested,position,next,heartbeat,progress,deadline,previous_end;
    // 输出序号按消息递增，代号只随窗口变更。
    // 高水位独立于历史回执缓存保留。
    uint64_t outgoing,watermark,generation,pts;
    // 完成首个索引检查后才允许声明文件中是否存在音频。
    // 丢帧后必须等待能独立解码的关键帧。
    bool known,need_key;
    // 首片建轨后读者仍持有恢复帧，首次读下一帧前可响应一次订阅端 PLI。
    // 使用单调微秒，零表示窗口已关闭。
    int64_t first_at;
    // 62 份回复按每份 4096+128 字节计，总预算不超过 256 KiB。
    struct cubee_saved cache[62];
    struct cubee_user_data input;
};

int64_t cubee_play_time(clockid_t clock);
// 控制回执和事实快照共享状态渲染逻辑。
int cubee_play_emit(struct cubee_player *,const char *kind,const char *id,
                    const char *code,bool caps,struct cubee_saved *save);
// 请求和每轮媒体推进均只在观看线程执行。
int cubee_play_control(struct cubee_player *);
int cubee_play_select(struct cubee_player *,const char *kind,const char *id,
                      struct cubee_saved *save,struct cubee_selection target);
int cubee_play_tick(struct cubee_player *);

// 录像准备只在控制线程推进，文件线程不持有房间。
int cubee_prepare_next(struct cubee_player *);
int cubee_prepare_close(struct cubee_player *);
// 调用者已确认本次操作仍有效，帧及句柄始终由控制线程持有。
int cubee_release_reader(struct cubee_player *);
const char *cubee_write_frame(struct cubee_player *);

// 终止音频进程时同时清空未发送样本。
int cubee_decode_aac(struct cubee_player *);
int cubee_play_opus(struct cubee_player *,int64_t now);
void cubee_decoder_stop(struct cubee_decoder *);
#endif
