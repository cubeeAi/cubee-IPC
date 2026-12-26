// 标准 Opus 的有界 C 适配，完全不接受 SDK 私有音频头。
// 单声道 PCM 为 16 kHz int16，RTP 的 48 kHz 时钟由 RTC 负责。
#ifndef CUBEE_AUDIO_CODEC_H
#define CUBEE_AUDIO_CODEC_H
#include <stddef.h>
#include <stdint.h>

// 编码固定二十毫秒；解码允许标准 Opus 至多一百二十毫秒的包。
// 输出缓冲由调用方拥有，不在实时路径无限分配。
enum { CUBEE_AUDIO_RATE = 16000, CUBEE_AUDIO_POINTS = 320, CUBEE_AUDIO_DECODE_POINTS = 1920 };
// 标准帧时长与 RTP 时钟分别处理。
// 编码器输出固定二十毫秒。
// 解码器接收标准合法变长包。
struct cubee_audio_codec;
struct cubee_audio_codec *cubee_audio_codec_open(int decoder);
// 直播编码器在首包前启用带内纠错，解码器不接受此操作。
int cubee_audio_enable_fec(struct cubee_audio_codec *codec);
int cubee_audio_encode(struct cubee_audio_codec *codec, const int16_t *pcm, unsigned char *packet,
                       size_t capacity);
int cubee_audio_decode(struct cubee_audio_codec *codec, const unsigned char *packet, size_t size,
                       int16_t *pcm, size_t capacity, uint32_t duration_us);
void cubee_audio_codec_close(struct cubee_audio_codec *codec);
#endif
