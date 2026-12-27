# 报告工作者只在实际配置存储时创建，使用已有 TLS 库发送明确授权的封面。
add_library(cubee_reports STATIC upload.c queue.c alerts.c)
target_compile_definitions(cubee_reports PRIVATE _GNU_SOURCE CUBEE_CA_BUNDLE="${CUBEE_CA_BUNDLE}")
target_include_directories(cubee_reports PUBLIC include)
# 平台传输和卡状态经公开接口访问，HTTP 及 JSON 类型保持私有。
target_link_libraries(cubee_reports PUBLIC cubee_config cubee_mqtt cubee_control
                      PRIVATE cubee_device cubee_fields cubee_capture libcurl_static pthread)

if(BUILD_TESTING)
    # 只解析人工授权和构造结果消息，不创建真实上传连接。
    # 目标和会话配置使用正式字段校验逻辑。
    # 复用当前构建的授权和过期时间判断，不要求测试环境有网络。
    # 仅测试目标使用人工输入，不增加生产地址或上传权限。
    cubee_test(cubee-grant-test tests/grant_test.c cubee_reports cubee_device cubee_fields)
    add_test(NAME controller-upload-grant COMMAND cubee-grant-test)
    # 保留真实消息队列、上传校验与线程。包装最后一跳，禁止测试访问设备和网络。
    cubee_test(cubee-alerts-test tests/alerts_test.c cubee_reports cubee_capture cubee_device cubee_fields libcurl_static)
    foreach(api cubee_capture_snapshot cubee_mqtt_room cubee_mqtt_send curl_easy_perform curl_easy_getinfo)
        target_link_options(cubee-alerts-test PRIVATE "-Wl,--wrap=${api}")
    endforeach()
    add_test(NAME controller-alerts COMMAND cubee-alerts-test)
    set_tests_properties(controller-alerts PROPERTIES TIMEOUT 15)
endif()
