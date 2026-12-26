// 原版 libopus 的小型适配，不链接厂商 Opus 流封装。
// 编码器和解码器各归一个固定工作线程，不并发调用同一 codec。
#include "cubee_audio_codec.h"
#include "opus.h"
#include <errno.h>
#include <stdlib.h>

// cubee_audio_codec 只持有一个方向，关闭兼容部分初始化失败。
// 依赖固定为 Xiph 1.5.2；配置失败不能返回可用执行器。
// 一个实例只拥有编码器或解码器。
// 实例不能跨线程并发使用。
// 关闭必须晚于所属媒体工作者退出。
struct cubee_audio_codec {
    OpusEncoder *encoder;
    OpusDecoder *decoder;
};

// cubee_audio_codec_open 使用与 AI/AO 一致的单声道十六千赫采样。
// 解码器仍能处理码流的声道信息并输出单声道，不解析 SDP 字符串。
// cubee_audio_codec_open 失败返回 NULL。
// 没有采集许可时不应创建编码器。
// 编码复杂度只是本地资源配置。
// 实际 CPU 占用仍要实板测量。
// 不使用来源不明的厂商私有 Opus 包装。
struct cubee_audio_codec *cubee_audio_codec_open(int decoder)
{
    struct cubee_audio_codec *codec = calloc(1, sizeof(*codec));
    int error = OPUS_OK;
    if (!codec) {
        return NULL;
    }
    if (decoder) {
        codec->decoder = opus_decoder_create(CUBEE_AUDIO_RATE, 1, &error);
        if (!codec->decoder || error != OPUS_OK) {
            cubee_audio_codec_close(codec);
            return NULL;
        }
    } else {
        codec->encoder = opus_encoder_create(CUBEE_AUDIO_RATE, 1, OPUS_APPLICATION_VOIP, &error);
        // 限制复杂度和码率，先为当前六十四 MiB Linux 布局控制 CPU/缓冲。
        // 这是编码选择，不是已测得的 CPU 或网络性能结论。
        if (!codec->encoder || error != OPUS_OK ||
            opus_encoder_ctl(codec->encoder, OPUS_SET_COMPLEXITY(3)) != OPUS_OK ||
            opus_encoder_ctl(codec->encoder, OPUS_SET_BITRATE(24000)) != OPUS_OK) {
            cubee_audio_codec_close(codec);
            return NULL;
        }
    }
    return codec;
}

// cubee_audio_enable_fec 仅用于直播采集，不改变本地回放转码的码率分配。
// 实测丢包约 5%，同一 24 kbps 配置按 5% 编码时回归样本没有产生冗余。
// 预留 8% 丢包预算，使后包可携带前帧信息，仍共用原来的总码率。
// 语音模式优先保留可恢复的 SILK 数据，静音等帧仍由编码器自行决定是否冗余。
int cubee_audio_enable_fec(struct cubee_audio_codec *codec)
{
    if (!codec || !codec->encoder) {
        return -EINVAL;
    }
    if (opus_encoder_ctl(codec->encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)) != OPUS_OK ||
        opus_encoder_ctl(codec->encoder, OPUS_SET_INBAND_FEC(1)) != OPUS_OK ||
        opus_encoder_ctl(codec->encoder, OPUS_SET_PACKET_LOSS_PERC(8)) != OPUS_OK) {
        return -EIO;
    }
    return 0;
}

// cubee_audio_encode 只接受完整二十毫秒的 PCM，返回真实标准包长度。
// 失败返回负值，不能把零长度或私有头当作合法 Opus 帧。
// cubee_audio_encode 的 PCM 长度由固定采样数约束。
// 输出容量有明确上界。
// 返回值是完整标准包字节数。
// 不把私有流头直接交给 RTP。
int cubee_audio_encode(struct cubee_audio_codec *codec, const int16_t *pcm, unsigned char *packet,
                       size_t capacity)
{
    if (!codec || !codec->encoder || !pcm || !packet || capacity < 1275 || capacity > 65536) {
        return -EINVAL;
    }
    int count = opus_encode(codec->encoder, pcm, CUBEE_AUDIO_POINTS, packet, (opus_int32)capacity);
    return count > 0 ? count : -EIO;
}

// cubee_audio_decode 先让标准库核对包内样本数，再解码到固定最大缓冲。
// 合法的 2.5～120 ms 分帧均可接收，不只接受发送侧的 20 ms。
// 外层 duration 必须与真实码流一致，不能以报头谎报排队时长。
// cubee_audio_decode 支持标准合法变长包。
// 输出固定为逻辑单声道。
// 包结构由真实 libopus 验证。
// 不能依据报头大小盲目分配 PCM。
// 解码失败不生成伪造静默成功。
int cubee_audio_decode(struct cubee_audio_codec *codec, const unsigned char *packet, size_t size,
                       int16_t *pcm, size_t capacity, uint32_t duration_us)
{
    if (!codec || !codec->decoder || !packet || !size || size > 65536 || !pcm ||
        capacity < CUBEE_AUDIO_DECODE_POINTS) {
        return -EINVAL;
    }
    int samples = opus_packet_get_nb_samples(packet, (opus_int32)size, CUBEE_AUDIO_RATE);
    if (samples < 1 || samples > CUBEE_AUDIO_DECODE_POINTS ||
        (uint64_t)samples * 1000000 / CUBEE_AUDIO_RATE != duration_us) {
        return -EINVAL;
    }
    int decoded =
        opus_decode(codec->decoder, packet, (opus_int32)size, pcm, CUBEE_AUDIO_DECODE_POINTS, 0);
    return decoded == samples ? decoded : -EIO;
}

// cubee_audio_codec_close 销毁实际成功分配的方向，NULL 清理幂等。
// 不保存任何 PCM、Token 或平台身份到文件。
// cubee_audio_codec_close 兼容部分初始化失败。
// 实际存在的对象才调用标准库销毁。
// 本层不持有任何设备句柄。
void cubee_audio_codec_close(struct cubee_audio_codec *codec)
{
    if (!codec) {
        return;
    }
    if (codec->encoder) {
        opus_encoder_destroy(codec->encoder);
    }
    if (codec->decoder) {
        opus_decoder_destroy(codec->decoder);
    }
    free(codec);
}
