// MQTT 3.1.1 控制面。每条连接由独立工作者串行推进。
// 使用已验证的设备身份派生所有主题，外部输入不能直接指定发布地址。
#ifndef CUBEE_MQTT_H
#define CUBEE_MQTT_H

#include "cubee_message.h"

// 设备凭据只在握手时借用。ca 为空时使用系统 CA。
struct cubee_broker {
    // 密钥从本地环境取得。
    // 不能作为用户名的一部分写入日志。
    const char *endpoint, *device, *secret, *ca;
};

// 连接抽象只暴露不透明句柄。
// 协议解析区由连接统一持有。
struct cubee_mqtt;

// 创建者先初始化 libcurl，关闭后不得自动重用会话。
// 订阅两个下行主题并确认 QoS 后才交付连接。
int cubee_mqtt_open(struct cubee_mqtt **out, const struct cubee_broker *options);
void cubee_mqtt_close(struct cubee_mqtt **client);

// 发送时有界复制正文。传输确认和业务响应是两个独立事件。
int cubee_mqtt_publish(struct cubee_mqtt *client, enum cubee_topic topic,
                       const void *payload, size_t size, unsigned qos);

// 可靠发布可关联本连接内的源队列标记。标记绝不写入 MQTT 载荷。
// 收到 packet 为零的本地回执后，才能读取对应的标记。
int cubee_mqtt_send(struct cubee_mqtt *, enum cubee_topic, const void *, size_t, unsigned tag);
unsigned cubee_mqtt_receipt(const struct cubee_mqtt *);
unsigned cubee_mqtt_room(const struct cubee_mqtt *);

// 有界读取下一条消息或 PUBACK。空闲超时返回 -ETIMEDOUT。
// 仅在调用方已经接纳消息后，才能用 packet 确认对应的下行。
int cubee_mqtt_read(struct cubee_mqtt *client, struct cubee_message *msg, int wait_ms);
int cubee_mqtt_accept(struct cubee_mqtt *client, uint16_t packet);

// 返回本次 MQTT 连接的本地地址，仅借用至连接关闭。
const char *cubee_mqtt_local(struct cubee_mqtt *client);
#endif
