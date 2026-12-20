# 导出只依赖录像读取者和 LiveKit 可靠通道，不直接打开任何媒体路径。
# 对外 API 与控制线程共享日志、消息和设备存储配置。
add_library(cubee_export STATIC session.c control.c transfer.c stream.c)
target_include_directories(cubee_export PUBLIC include)
# 文件系统偏移和录像读取层保持一致，ARMv7 也不截断文件范围。
target_compile_definitions(cubee_export PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
# nanopb 仅在导出私有编码器中使用，保持调用方不感知 SDK 细节。
target_link_libraries(cubee_export PUBLIC cubee_control PRIVATE cubee_recording cubee_rtc
    cubee_fields cubee_livekit_protocol mbedcrypto pthread m)

if(BUILD_TESTING)
    # 只在测试二进制替换网络和录像读取边界，编码解码使用正式协议库。
    cubee_test(cubee-export-test tests/export_test.c cubee_export cubee_livekit_protocol
               cubee_recording cubee_rtc cubee_fields)
    target_compile_definitions(cubee-export-test PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
    # 链接替换只作用于这一测试目标。
    # 正式固件的读取者必须完整核验本地索引与挂载身份。
    foreach(api recording_export export_read export_close export_check room_sequence room_packet room_data)
        target_link_options(cubee-export-test PRIVATE "-Wl,--wrap=cubee_${api}")
    endforeach()
    add_test(NAME controller-export COMMAND cubee-export-test)
    set_tests_properties(controller-export PROPERTIES TIMEOUT 15)
endif()
