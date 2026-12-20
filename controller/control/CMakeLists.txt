# 状态事务独立于发送端，私有的 journal_internal.h 只在本目录可见。
# 控制线程取得待发字节，由应用选择投递和确认时机。
add_library(cubee_control STATIC journal.c journal_store.c jobs.c progress.c maintenance.c)
# 磁盘队列与工作者共用日志私有头，不向上层公开事务编辑入口。
target_include_directories(cubee_control PUBLIC include)
# JSON 表示仅用于写入和校验状态，不构成对外 ABI。
target_link_libraries(cubee_control PUBLIC cubee_commands cubee_storage PRIVATE cubee_fields mbedcrypto pthread)

if(BUILD_TESTING)
    # 本地事务覆盖掉电恢复、容量上限和已关闭的相机权限。
    cubee_test(cubee-journal-test tests/journal_test.c cubee_control)
    add_test(NAME controller-journal COMMAND cubee-journal-test)
    set_tests_properties(controller-journal PROPERTIES TIMEOUT 15)
    # 维护测试使用临时日志，覆盖事件重投、格式化中断、权限和单条删除。
    cubee_test(cubee-maintenance-test tests/maintenance_test.c cubee_control cubee_fields)
    add_test(NAME controller-maintenance COMMAND cubee-maintenance-test)
    set_tests_properties(controller-maintenance PROPERTIES TIMEOUT 15)
endif()
