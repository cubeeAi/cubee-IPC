// 配置由 mbedTLS 和所有消费者共用，保证 DTLS 与多线程结构体布局一致。
// 独立会话仍然拥有各自的 TLS 上下文。
#ifndef CUBEE_TLS_H
#define CUBEE_TLS_H

// WebRTC 使用 DTLS 协商 SRTP。设备端为 Linux pthread 环境。
#define MBEDTLS_SSL_DTLS_SRTP
// 多个连接可能并行执行握手，启用库提供的 pthread 同步。
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD

#endif
