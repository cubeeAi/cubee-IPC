// 历史音频子进程独占编解码器，使用匿名管道，不打开 AI、AO 或媒体 socket。
#ifndef CUBEE_PLAYBACK_AUDIO_H
#define CUBEE_PLAYBACK_AUDIO_H
// 输入输出只传有界完整包，干净 EOF 返回零，截断或编码失败返回非零。
int cubee_playback_audio_run(void);
#endif
