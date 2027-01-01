// LiveKit 信令层只接收平台授权的 WSS 地址，固定关闭自动订阅。
// 身份及房间匹配由业务层根据解码后的 JoinResponse 复核。
#ifndef CUBEE_SIGNAL_H
#define CUBEE_SIGNAL_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

// 单个信令包包括完整的 SDP 和 protobuf 头，超限必须关闭连接。
enum { CUBEE_SIGNAL_LIMIT = 32768 };
struct cubee_signal;

// cubee_signal_open 在发起连接前复核 URL、短期凭据和过期时间。
// ca 为本地可信 CA 文件，NULL 表示使用构建时设置的 CA 路径。
// 调用方独占返回的连接，失败时不发布半初始化的实例。
int cubee_signal_open(struct cubee_signal **out, const char *url, const char *token,
                      time_t expires, const char *ca);

// cubee_signal_send 完整发送一个二进制 SignalRequest，最多等待 750ms。
// 如有错误，调用方必须终止当前会话，不能在半帧后追加新消息。
int cubee_signal_send(struct cubee_signal *s, const uint8_t *buf, size_t size);

// cubee_signal_read 仅接受完整的二进制 SignalResponse，包含分片的总时限。
// buf 至少容纳 CUBEE_SIGNAL_LIMIT 字节。-ETIMEDOUT 允许继续轮询。
// 从首个分片开始限时 750ms，超出总预算则终止连接。
int cubee_signal_read(struct cubee_signal *s, uint8_t *buf, size_t *size, int timeout_ms);

// cubee_signal_close 幂等释放连接及其持有的授权头。
void cubee_signal_close(struct cubee_signal **s);

// 与原入房并行的短时直连信令。传空输出表示在离房时收回握手资源。
struct cubee_early;
struct cubee_early *cubee_early_start(const char *,const char *,time_t,const char *);
void cubee_early_take(struct cubee_early **,struct cubee_signal **);
#endif
