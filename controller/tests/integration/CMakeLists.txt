# 跨模块测试从外部模拟 Broker 和媒体源，只使用业务模块的公开接口。
# 五秒业务重发和断线观察需要独立时间预算。
add_test(NAME controller-mqtt COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/mqtt_fixture.py
         ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:cubee-ipc-c>)
set_tests_properties(controller-mqtt PROPERTIES TIMEOUT 40)

# SFU 需要隔离网络，由 Makefile 传入开发机官方服务器可执行文件路径。
cubee_test(cubee-sfu-test sfu_test.c cubee_live cubee_rtc cubee_mqtt)

# 常驻入口会随机延迟上线，定时发布还需要至多一分钟。
# 测试传入本地 TLS 证书和临时目录，不启动硬件服务。
add_test(NAME controller-runtime COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/runtime_fixture.py
         ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:cubee-ipc-c>)
set_tests_properties(controller-runtime PROPERTIES TIMEOUT 115)
