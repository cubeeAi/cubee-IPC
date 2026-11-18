// 将录像的 AAC-LC 单声道样本转为标准 20 ms Opus。进程退出即释放全部状态。
#include "cubee_playback_audio.h"
#include "cubee_audio_codec.h"
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// 每条请求是大端双字节长度和一个 raw AAC 样本。应答给出包数及每个 Opus 包的长度。
// 解码器只接受文件初始化已验证过的 LC、16 kHz、mono，不探测文件格式。
static int cubee_transcode_samples(AVCodecContext *decoder, AVPacket *input, AVFrame *decoded,
                                   struct cubee_audio_codec *encoder)
{
    int16_t pcm[CUBEE_AUDIO_POINTS + 1024];
    size_t carry = 0;
    for (;;) {
        unsigned char size[2], packet[1275];
        size_t got = fread(size, 1, sizeof(size), stdin);
        if (got == 0 && feof(stdin) && !ferror(stdin)) {
            return 0;
        }
        if (got != sizeof(size)) {
            return 1;
        }
        size_t bytes = ((size_t)size[0] << 8) | size[1];
        if (bytes == 0 || bytes > 768 || av_new_packet(input, (int)bytes) < 0 ||
            fread(input->data, 1, bytes, stdin) != bytes) {
            return 1;
        }
        // AVPacket 分配器补足 libavcodec 要求的零填充，解码结束后即可释放输入。
        if (avcodec_send_packet(decoder, input) < 0 || avcodec_receive_frame(decoder, decoded) < 0 ||
            decoded->ch_layout.nb_channels != 1 || decoded->sample_rate != CUBEE_AUDIO_RATE ||
            decoded->format != AV_SAMPLE_FMT_S32P || decoded->nb_samples != 1024) {
            return 1;
        }
        av_packet_unref(input);
        const int32_t *plane = (const int32_t *)decoded->extended_data[0];
        for (size_t i = 0; i < 1024; ++i) {
            pcm[carry + i] = (int16_t)(plane[i] / 65536);
        }
        av_frame_unref(decoded);
        // 1024 点不能整除 320。保留不足一帧的余数，仅完整包进入应答。
        size_t samples = carry + 1024;
        size_t count = samples / CUBEE_AUDIO_POINTS;
        if (fputc((int)count, stdout) == EOF) {
            return 1;
        }
        for (size_t i = 0; i < count; ++i) {
            int n = cubee_audio_encode(encoder, pcm + i * CUBEE_AUDIO_POINTS, packet, sizeof(packet));
            if (n <= 0 || n > (int)sizeof(packet)) {
                return 1;
            }
            size[0] = (unsigned char)(n >> 8);
            size[1] = (unsigned char)n;
            if (fwrite(size, 1, 2, stdout) != 2 || fwrite(packet, 1, (size_t)n, stdout) != (size_t)n) {
                return 1;
            }
        }
        carry = samples % CUBEE_AUDIO_POINTS;
        memmove(pcm, pcm + samples - carry, carry * sizeof(*pcm));
        // 每个应答独立刷新，调用者无需填满管道或关闭输入才取得首包。
        if (fflush(stdout) != 0) {
            return 1;
        }
    }
}

// cubee_playback_audio_run 不依赖媒体服务的 MPP 初始化；暂停后再次启动即重置 AAC 滤波和 Opus 状态。
int cubee_playback_audio_run(void)
{
    const AVCodec *codec = avcodec_find_decoder_by_name("aac_fixed");
    AVCodecContext *decoder = avcodec_alloc_context3(codec);
    AVFrame *decoded = av_frame_alloc();
    AVPacket *input = av_packet_alloc();
    struct cubee_audio_codec *encoder = cubee_audio_codec_open(0);
    int result = 1;
    // AudioSpecificConfig 对应 MP4 头已经校验的 AAC-LC、16 kHz、单声道。
    // 解码器拥有 extradata，失败与正常退出统一通过 free_context 归还。
    if (codec && decoder && decoded && input && encoder) {
        decoder->extradata = av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE);
        if (decoder->extradata) {
            decoder->extradata[0] = 0x14;
            decoder->extradata[1] = 0x08;
            decoder->extradata_size = 2;
            decoder->thread_count = 1;
            if (avcodec_open2(decoder, codec, NULL) == 0) {
                result = cubee_transcode_samples(decoder, input, decoded, encoder);
            }
        }
    }
    av_packet_free(&input);
    av_frame_free(&decoded);
    avcodec_free_context(&decoder);
    cubee_audio_codec_close(encoder);
    return result;
}
