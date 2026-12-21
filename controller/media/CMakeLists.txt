# 外层 media 服务拥有硬件，本模块只共享帧布局及档位编号。
# 两端直接编译同一份整数几何和 CCP1 编解码，主控不依赖海思 SDK。
add_library(cubee_zones STATIC ../../media/src/zones.c)
target_include_directories(cubee_zones PUBLIC ../../media/include)
add_library(cubee_frames INTERFACE)
target_link_libraries(cubee_frames INTERFACE cubee_zones)
# 此接口仅提供类型定义，不引入厂商库或 MPP 链接选项。
target_include_directories(cubee_frames INTERFACE ../../media/include)

# Unix 取流线程和 Annex B 检查在此封装，不依赖房间或授权。
add_library(cubee_source STATIC video.c source.c)
target_include_directories(cubee_source PUBLIC include)
# 生产线程留在媒体适配内部。
# 外部调用者只借用已经完整的帧。
target_link_libraries(cubee_source PUBLIC cubee_frames PRIVATE pthread)

# 主流租约、诊断和控制共用一个受监督的媒体服务。
add_library(cubee_capture STATIC process.c queue.c control.c sound.c)
target_include_directories(cubee_capture PUBLIC include)
target_link_libraries(cubee_capture PUBLIC cubee_source cubee_parameters PRIVATE pthread)

if(BUILD_TESTING)
    # 使用本地 socketpair 覆盖协议边界，不启动 MPP。
    cubee_test(cubee-video-test tests/video_test.c cubee_source)
    add_test(NAME controller-video COMMAND cubee-video-test)
    # 读帧超时由固定期限控制，测试本身也需要独立的超时保护。
    set_tests_properties(controller-video PROPERTIES TIMEOUT 5)
endif()

if(BUILD_TESTING)
    # 测试服务是独立进程，使用隔离的临时 Unix socket。
    # 目标平台通过同一命令行验证 fork、exec、停止和回收。
    cubee_test(cubee-capture-test tests/capture_test.c cubee_capture)
    add_test(NAME controller-capture COMMAND cubee-capture-test
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/capture_fixture.py)
    set_tests_properties(controller-capture PROPERTIES TIMEOUT 25)
endif()
