# 诊断程序只链接实际使用的模块，独立于设备上的常驻服务。
# 配置查询组合平台字段和 MQTT 传输，TLS 初始化由调用进程负责。
add_executable(cubee-ipc-c main.c)
# 常驻会话独立编译，诊断和服务共用平台字段及设备校验。
add_library(cubee_runtime STATIC session.c dispatch.c telemetry.c config_probe.c)
target_compile_definitions(cubee_runtime PRIVATE _GNU_SOURCE)
target_link_libraries(cubee_runtime PUBLIC cubee_reports cubee_properties cubee_live cubee_device cubee_rtc cubee_fields
                      # 主程序只通过运行库使用其它模块，测试共享同一份链接依赖。
                      PRIVATE libcurl_static cubee_export)
target_link_libraries(cubee-ipc-c PRIVATE cubee_runtime)

if(BUILD_TESTING)
    # 离线建轨使用与设备相同的命令行入口。
    add_test(NAME controller-protocol COMMAND cubee-ipc-c --probe-rtc)
    set_tests_properties(controller-protocol PROPERTIES TIMEOUT 10)
endif()
