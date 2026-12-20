# 控制信封在语音工作者中解析，直播按回调选择本机编码档位。
# yyjson 仅出现在私有实现，公共接口不外泄解析器类型。
add_library(cubee_voice STATIC protocol.c service.c)
target_include_directories(cubee_voice PUBLIC include)
target_link_libraries(cubee_voice PUBLIC cubee_capture cubee_rtc PRIVATE cubee_fields)
