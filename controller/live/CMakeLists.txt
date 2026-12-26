# 观看协调器负责接单、取消和资源所有权。媒体和 RTC 模块互不管理对方生命周期。
# 授权解析及发布流程保留在本模块内，外部只操作观看槽。
add_library(cubee_live STATIC view.c admission.c publish.c)
# 传输连接由外层应用管理，不把 MQTT/Socket 生命周期引入观看槽。
target_include_directories(cubee_live PUBLIC include)
target_link_libraries(cubee_live PUBLIC cubee_control cubee_frames
    PRIVATE cubee_fields cubee_playback cubee_voice cubee_capture cubee_source cubee_rtc mbedcrypto pthread)

# 时间解析需要 timegm，但不会把该特性宏传递给应用。
target_compile_definitions(cubee_live PRIVATE _DEFAULT_SOURCE)
if(BUILD_TESTING)
    # 无需 Broker 或媒体生产者，验证准备期取消和断线重投。
    cubee_test(cubee-view-test tests/view_test.c cubee_live)
    # 解码断言需要直接检查当前观看持有的独立授权副本。
    target_link_libraries(cubee-view-test PRIVATE cubee_rtc cubee_playback)
    add_test(NAME controller-view COMMAND cubee-view-test)
    set_tests_properties(controller-view PROPERTIES TIMEOUT 5)
endif()
