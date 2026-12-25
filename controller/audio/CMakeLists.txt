# 控制信封在语音工作者中解析，直播按回调选择本机编码档位。
# yyjson 仅出现在私有实现，公共接口不外泄解析器类型。
add_library(cubee_voice STATIC protocol.c service.c)
target_include_directories(cubee_voice PUBLIC include)
target_link_libraries(cubee_voice PUBLIC cubee_capture cubee_rtc PRIVATE cubee_fields)

if(BUILD_TESTING)
    # 回执时序回归用内存桩替代声卡和 LiveKit，不建立真实网络或播放声音。
    # 正式 service.c/protocol.c 直接编入测试；测试文件提供房间与声音边界桩。
    cubee_test(cubee-voice-service-test tests/voice_service_test.c cubee_fields cubee_frames cubee_capture cubee_rtc)
    target_sources(cubee-voice-service-test PRIVATE service.c protocol.c)
    target_include_directories(cubee-voice-service-test PRIVATE include ../media/include ../rtc/include)
    add_test(NAME controller-voice-service COMMAND cubee-voice-service-test)
endif()
