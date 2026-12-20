# 录像回放只读取已固定的存储目录，不启动新的采集服务。
# 音频转码使用媒体可执行文件的显式离线模式。
add_library(cubee_playback STATIC player.c prepare.c audio.c protocol.c output.c)
target_include_directories(cubee_playback PUBLIC include)
target_link_libraries(cubee_playback PUBLIC cubee_rtc PRIVATE cubee_recording cubee_capture cubee_fields mbedcrypto pthread)

if(BUILD_TESTING)
    # 用受控阻塞模拟无法抢占的 TF 卡打开，不访问真实录像。
    # 对照正式控制器核对代次、缓存重放、取消顺序和首帧门禁。
    cubee_test(cubee-playback-test tests/prepare_test.c cubee_playback cubee_recording cubee_capture cubee_fields)
    # 只在测试可执行文件的链接阶段替换阻塞边界，库的对外接口保持不变。
    # 控制器和序列化模块依旧直接使用正式符号。
    # 房间开启、名册更新和关闭由同一个测试会话驱动。
    # 首次入房与后续选片共享控制循环，避免依赖外部 SFU 的消息到达顺序。
    foreach(boundary IN ITEMS recording_open_playback recording_next recording_close_playback
            room_open room_close room_service room_restrict room_active
            room_receive room_data room_present room_tracks room_pause room_idr room_video_sid room_frame)
        target_link_options(cubee-playback-test PRIVATE "-Wl,--wrap=cubee_${boundary}")
    endforeach()
    add_test(NAME controller-playback COMMAND cubee-playback-test)
    # 若准备线程阻塞了控制或遗漏退出信号，测试应失败而非永久等待。
    set_tests_properties(controller-playback PROPERTIES TIMEOUT 10)
endif()
