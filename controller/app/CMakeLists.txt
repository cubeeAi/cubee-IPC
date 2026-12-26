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

# 因为首刷包与升级包均只携带两个程序，把公开验签材料直接编入主控。
# 私钥不参与构建，签名在平台生成清单后离线完成。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ota/release.pem)
file(STRINGS ota/release.pem CUBEE_LINES)
# 试启动时必须能把安装清单与主控实际构建版本进行比对。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../../VERSION)
file(STRINGS ../../VERSION CUBEE_BUILD_VERSION LIMIT_COUNT 1)
string(JOIN "\\n" CUBEE_PEM ${CUBEE_LINES})
configure_file(ota/trust.h.in trust.h @ONLY)
target_include_directories(cubee_runtime PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_sources(cubee_runtime PRIVATE ota/boot.c ota/verify.c ota/install.c ota/flow.c)
target_link_libraries(cubee_runtime PRIVATE mbedcrypto)

if(BUILD_TESTING)
    # 离线验证包读取及掉电记录；测试不连接平台，不执行生成的样例文件。
    cubee_test(cubee-ota-test tests/ota_test.c cubee_runtime mbedcrypto)
    target_include_directories(cubee-ota-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME controller-ota COMMAND cubee-ota-test)
endif()
