// 应用诊断自行读取本地配置。MQTT 传输库不依赖应用配置文件。
#ifndef CUBEE_CONFIG_PROBE_H
#define CUBEE_CONFIG_PROBE_H

struct cubee_config;
struct cubee_broker;
// 只借用配置里的连接参数，调用方负责保持原配置有效。
// 密钥环境变量名和实际凭据分别处理。
int cubee_broker_config(const struct cubee_config *cfg, struct cubee_broker *out);

// 连接诊断执行实际 TLS、订阅和 getConfig。仅成功时交付遥测周期。
// hold_ms 从成功取得配置后开始计算，最长十分钟。观察期只处理已有连接。
// 失败时不把默认周期冒充平台响应。
int cubee_probe_mqtt(const struct cubee_config *cfg, unsigned hold_ms, unsigned *interval);

#endif
