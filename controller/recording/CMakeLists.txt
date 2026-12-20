# 录像读写模块只消费采集层帧和已校验的存储目录。
# JSON DOM、摘要实现及线程均限制在库内部。
add_library(cubee_recording STATIC
    common.c settings.c
    # 容器层封装 Annex B 样本和参数，恢复、回放与导出共用解封装。
    container/mp4_write.c container/mp4_read.c container/parameters.c
    # 持久层负责索引、提交顺序、掉电恢复、历史快照和容量回收。
    store/catalog.c store/index.c store/recover.c store/store.c store/history.c
    # 写者管理采集引用和时钟，事件层接收并汇聚检测观察。
    writer/runner.c writer/engine.c
    events/event.c events/detection.c events/report.c
    # 回放与导出共享目录定位，禁止依赖活动写者的可变状态。
    reader/paths.c reader/playback.c reader/export.c
    # 待发消息和封面状态可跨进程重启，网络请求由上层执行。
    delivery/cover.c delivery/outbox.c)
# 仅导出稳定的录像接口，私有头只供本库和离线测试使用。
set(recording_private . container store events reader writer)
target_include_directories(cubee_recording PUBLIC include PRIVATE ${recording_private})
# 固定 64 位文件偏移，ARM 的分片和卷总量不会被截断。
target_compile_definitions(cubee_recording PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_link_libraries(cubee_recording PUBLIC cubee_storage cubee_frames PRIVATE cubee_fields cubee_capture pthread mbedcrypto)

if(BUILD_TESTING)
    # 只在测试目标替换挂载身份，媒体验证和目录写入仍使用正式代码。
    cubee_test(cubee-recording-test tests/recording_test.c cubee_recording cubee_capture cubee_fields)
    target_include_directories(cubee-recording-test PRIVATE ${recording_private})
    # 文件偏移定义和生产目标一致，确保 ARM 文件边界测试有效。
    target_compile_definitions(cubee-recording-test PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
    # 使用链接器包装捕获控制和截图，测试不会读取板载模型或创建真实媒体通道。
    target_link_options(cubee-recording-test PRIVATE -Wl,--wrap=cubee_storage_open -Wl,--wrap=cubee_mount_status
        -Wl,--wrap=cubee_capture_control -Wl,--wrap=cubee_capture_snapshot)
    add_test(NAME controller-recording COMMAND cubee-recording-test)
    set_tests_properties(controller-recording PROPERTIES TIMEOUT 30)
endif()
