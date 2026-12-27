# 持久化与硬件操作分开测试。属性文件不持有平台连接和 RTC 状态。
add_library(cubee_properties STATIC state.c regions.c files.c worker.c controller.c monitor.c)
# 时区文件和目录操作需要 Linux 扩展，仅对本模块开启。
target_compile_definitions(cubee_properties PRIVATE _GNU_SOURCE)
target_include_directories(cubee_properties PUBLIC include)
# 配置、控制与采集接口由公开头文件使用。
# 内部工作线程不对调用者暴露 pthread 状态。
target_link_libraries(cubee_properties PUBLIC cubee_config cubee_control cubee_capture cubee_storage
                      PRIVATE cubee_device cubee_fields cubee_reports pthread)
if(BUILD_TESTING)
    # 所有文件写入私有目录，不修改开发机系统时区。
    cubee_test(cubee-properties-test tests/state_test.c cubee_properties cubee_fields)
    add_test(NAME controller-properties COMMAND cubee-properties-test)
    # 通过真实控制日志验证断电恢复及业务回执，设备边界在测试目标内替换。
    # 只有模拟的探测结果和录像租约，测试不会启动媒体进程或触碰存储卡。
    cubee_test(cubee-settings-test tests/controller_test.c cubee_properties cubee_fields)
    foreach(api storage_probe capture_acquire capture_release recorder_start recorder_ready recorder_stop journal_finish)
        target_link_options(cubee-settings-test PRIVATE "-Wl,--wrap=cubee_${api}")
    endforeach()
    add_test(NAME controller-settings COMMAND cubee-settings-test)
    set_tests_properties(controller-settings PROPERTIES TIMEOUT 15)
endif()
