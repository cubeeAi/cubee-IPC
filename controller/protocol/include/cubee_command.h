// 平台下行中可安全保留的身份字段，独立于日志存储和网络栈。
#ifndef CUBEE_COMMAND_H
#define CUBEE_COMMAND_H

#include "cubee_message.h"

// 用请求身份和原始载荷的紧凑指纹处理重复投递。
// 日志不能持有 LiveKit Token、原始 MQTT 报文或媒体地址。
struct cubee_command {
    // 原始指纹为 32 字节，使用十六进制文本兼容已有控制文件。
    char id[257], kind[65], fingerprint[65];
    // 设备回执时钟不能用来代替平台的命令签发时钟。
    uint64_t issued;
};

// 从已验证设备主题中提取命令身份。执行前仍需按业务解析和授权。
int cubee_command_read(struct cubee_command *cmd, const struct cubee_message *msg);

#endif
