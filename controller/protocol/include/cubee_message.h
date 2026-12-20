// Cubee 的业务主题与单条消息视图。
// 不携带连接句柄，供 MQTT 传输和上层控制分别使用。
#ifndef CUBEE_MESSAGE_H
#define CUBEE_MESSAGE_H

#include <stddef.h>
#include <stdint.h>

// 发布入口仅允许设备拥有的四类业务主题。
// QoS 0 只用于遥测，其他消息等待异步 PUBACK。
enum cubee_topic {
    CUBEE_COMMAND, CUBEE_RESPONSE, CUBEE_REQUEST, CUBEE_ACK, CUBEE_EVENT, CUBEE_TELEMETRY
};

// 收到的消息交给当前控制工作者处理。payload 只借用到下一次接收。
// packet 为零的下行表示对应上行发布已得到传输层确认。
struct cubee_message {
    // 身份和主题由传输端核对，业务层不能用 JSON 内容改写投递方向。
    enum cubee_topic topic;
    const uint8_t *payload;
    // 长度按正文实际字节计算，接收区不保证结尾存在零字节。
    size_t size;
    uint16_t packet;
};

#endif
