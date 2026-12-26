// 标准 Opus 的主机回归只使用临时合成 PCM，不记录真实人声。
// 验证合法帧长、跨包重组和时长校验，不能作为板端声学验收。
#include "cubee_audio_codec.h"
#include "opus.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

// main 让真实 libopus 生成包，再由生产适配器解码，避免只测伪造 TOC。
// 最大解码输出固定一百二十毫秒，输入和输出方向各自独立释放。
// 本用例直接链接固定版本标准库。
// 编码和解码实例彼此独立。
// 全部 PCM 只在进程内生成。
// 解码结果按真实采样数量检查。
// 不保存任何用户人声素材。
int main(void)
{
    struct cubee_audio_codec *encoder = cubee_audio_codec_open(0);
    struct cubee_audio_codec *decoder = cubee_audio_codec_open(1);
    assert(encoder && decoder);
    int16_t pcm[1920], decoded[1920];
    // 合成方波仅存在本次进程内，用于检测完全空输出和错误采样数量。
    for (unsigned i = 0; i < 1920; i++) {
        pcm[i] = (i % 32 < 16) ? 2000 : -2000;
    }
    unsigned char packet[4096];
    int bytes = cubee_audio_encode(encoder, pcm, packet, sizeof(packet));
    assert(bytes > 0);
    assert(cubee_audio_decode(decoder, packet, (size_t)bytes, decoded, 1920, 20000) == 320);
    // 声称的时间不能与真实码流样本数矛盾。
    assert(cubee_audio_decode(decoder, packet, (size_t)bytes, decoded, 1920, 40000) < 0);
    assert(cubee_audio_decode(decoder, packet, 0, decoded, 1920, 20000) < 0);
    // 回放编码器保持原配置。切入直播模式后，连续的有声帧应实际产生 LBRR。
    // 只检查冗余是否存在，编解码器不保证每个包都能修复前一个包。
    assert(cubee_audio_enable_fec(decoder) < 0);
    assert(!cubee_audio_enable_fec(encoder));
    int redundant = 0;
    for (unsigned i = 0; i < 20; i++) {
        bytes = cubee_audio_encode(encoder, pcm, packet, sizeof(packet));
        assert(bytes > 0);
        redundant += opus_packet_has_lbrr(packet, bytes) == 1;
    }
    assert(redundant > 0);
    int error = 0;
    // 短帧要求 CELT；这些合法时长均由标准库真正编码后再测试。
    OpusEncoder *raw = opus_encoder_create(16000, 1, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
    assert(raw && error == OPUS_OK);
    // 每种合法时长都由真实编码器产生。
    // 短包与长包共用生产解码适配器。
    // 测试不只检查 TOC 算法。
    // 失败必须通过断言暴露。
    // 结果不能冒充板端 AI/AO 验证。
    const int points[] = {40, 80, 160, 320, 640, 960};
    for (unsigned i = 0; i < sizeof(points) / sizeof(points[0]); i++) {
        bytes = opus_encode(raw, pcm, points[i], packet, sizeof(packet));
        assert(bytes > 0);
        assert(cubee_audio_decode(decoder, packet, (size_t)bytes, decoded, 1920,
                                  (uint32_t)points[i] * 1000000 / 16000) == points[i]);
    }
    // 两个同配置六十毫秒包重组为合法一百二十毫秒，不能硬拒绝非二十毫秒输入。
    // 标准重组器产生真实聚合包。
    // 两个输入必须保持相同编码配置。
    // 输出仍是一个完整 Opus 包。
    // 解码时一次给出最大容量。
    // 结束时逐个释放标准库资源。
    OpusRepacketizer *rp = opus_repacketizer_create();
    assert(rp);
    unsigned char a[4096], b[4096];
    int first = opus_encode(raw, pcm, 960, a, sizeof(a));
    int second = opus_encode(raw, pcm, 960, b, sizeof(b));
    assert(first > 0 && second > 0);
    assert(opus_repacketizer_cat(rp, a, first) == OPUS_OK);
    assert(opus_repacketizer_cat(rp, b, second) == OPUS_OK);
    bytes = opus_repacketizer_out(rp, packet, sizeof(packet));
    assert(bytes > 0);
    assert(cubee_audio_decode(decoder, packet, (size_t)bytes, decoded, 1920, 120000) == 1920);
    // 生产编码器只取二十毫秒，解码器则按标准包的真实时长输出。
    opus_repacketizer_destroy(rp);
    opus_encoder_destroy(raw);
    cubee_audio_codec_close(encoder);
    cubee_audio_codec_close(decoder);
    puts("standard Opus encode/decode: 2.5/5/10/20/40/60/120 ms passed");
    return 0;
}