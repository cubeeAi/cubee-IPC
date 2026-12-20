# 纯消息头独立提供给传输层。读取主题不需要引入 JSON 或摘要库。
add_library(cubee_messages INTERFACE)
target_include_directories(cubee_messages INTERFACE include)

# JSON 字段约束在使用者中内联，禁止向业务公共头暴露 yyjson 的 DOM。
add_library(cubee_fields INTERFACE)
target_include_directories(cubee_fields INTERFACE json)
target_link_libraries(cubee_fields INTERFACE cubee_json)

# 控制和观看共用同一命令解码器。仅实现文件使用指纹算法。
# 消息结构不会向外携带摘要库或解析器的内部对象。
add_library(cubee_commands STATIC command.c)
target_link_libraries(cubee_commands PUBLIC cubee_messages PRIVATE cubee_fields mbedcrypto)
