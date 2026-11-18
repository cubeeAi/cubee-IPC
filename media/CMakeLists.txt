# 按显式 backend 选择占位或真实海思实现。
# 自有代码使用 C11，SDK 保留原目录和许可。
cmake_minimum_required(VERSION 3.16)
project(cubee_media LANGUAGES C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# 自有代码不依赖默认语言扩展。
set(CMAKE_C_EXTENSIONS OFF)
# 默认 stub 用于主机接口验证。
# 真实后端必须提供相配套的 SDK 根目录。
set(CUBEE_MEDIA_BACKEND "stub" CACHE STRING "Media backend: stub or hi3516")
set_property(CACHE CUBEE_MEDIA_BACKEND PROPERTY STRINGS stub hi3516)
set(CUBEE_MPP_ROOT "" CACHE PATH "Matched SDK smp/a7_linux/source directory")
if(CUBEE_MEDIA_BACKEND STREQUAL "stub")
    set(BACKEND_SOURCE src/backend_stub.c src/audio_stub.c)
elseif(CUBEE_MEDIA_BACKEND STREQUAL "hi3516")
    # 缺少关键 SDK 头文件立即拒绝配置。
    if(NOT EXISTS "${CUBEE_MPP_ROOT}/out/include/ss_mpi_venc.h")
        message(FATAL_ERROR "Set CUBEE_MPP_ROOT to the matched SDK smp/a7_linux/source directory")
    endif()
    # 复用经核对 SDK 的 VI、ISP、系统辅助函数。
    # 不把下载的 SDK 副本加入交付源码。
    set(BACKEND_SOURCE src/backend_hi3516.c src/device_hi3516.c src/audio_device.c src/audio_playback.c src/audio_codec.c
        ${CUBEE_MPP_ROOT}/mpp/sample/common/sample_comm_vi.c
        ${CUBEE_MPP_ROOT}/mpp/sample/common/sample_comm_isp.c
        ${CUBEE_MPP_ROOT}/mpp/sample/common/sample_comm_sys.c)
else()
    message(FATAL_ERROR "Unknown CUBEE_MEDIA_BACKEND")
endif()
# 后端静态库由同一个媒体服务独占。
# 函数与数据分节供最终链接移除未用代码。
add_library(cubee_media_backend STATIC ${BACKEND_SOURCE})
target_include_directories(cubee_media_backend PUBLIC include)
target_compile_options(cubee_media_backend PRIVATE -Wall -Wextra -Wpedantic -ffunction-sections -fdata-sections)
if(CUBEE_MEDIA_BACKEND STREQUAL "hi3516")
    target_include_directories(cubee_media_backend PRIVATE ${CUBEE_MPP_ROOT}/out/include ${CUBEE_MPP_ROOT}/mpp/sample/common)
    # 传感器宏只影响本板后端。
    target_compile_definitions(cubee_media_backend PRIVATE _GNU_SOURCE SENSOR0_TYPE=SC4336P_MIPI_2M_30FPS_10BIT SENSOR1_TYPE=SC4336P_MIPI_2M_30FPS_10BIT SC4336P_MIPI_2M_30FPS_10BIT_SELECT=1)
    # 标准 Opus 从已校验源码构建，不使用 SDK 私有音频封装。
    # 缺少静态依赖立即拒绝配置，不偷偷退回无音频产物。
    set(CUBEE_OPUS_PREFIX "" CACHE PATH "Pinned libopus install prefix")
    if(NOT EXISTS "${CUBEE_OPUS_PREFIX}/lib/libopus.a")
        message(FATAL_ERROR "Build Opus using scripts/build-audio-opus.py and set CUBEE_OPUS_PREFIX")
    endif()
    target_include_directories(cubee_media_backend PRIVATE ${CUBEE_OPUS_PREFIX}/include/opus)
    target_link_libraries(cubee_media_backend PUBLIC ${CUBEE_OPUS_PREFIX}/lib/libopus.a)
    # MPP 与 sensor 库均来自同一 SDK。
    # 链接组解决静态库之间的循环依赖。
    set(CUBEE_MPP_LIBS aac_enc aac_comm ss_mpi_audio voice_engine upvqe dnvqe ss_mpi ss_mpi_sysbind ss_mpi_sysmem ss_mpi_ae ss_mpi_isp ot_mpi_isp ss_mpi_awb dehaze extend_stats drc ldci bnr calcflicker ir_auto acs sns_sc4336p securec)
    set(CUBEE_MPP_ARCHIVES)
    foreach(name IN LISTS CUBEE_MPP_LIBS)
        list(APPEND CUBEE_MPP_ARCHIVES ${CUBEE_MPP_ROOT}/out/lib/lib${name}.a)
    endforeach()
    target_link_libraries(cubee_media_backend PUBLIC -Wl,--start-group ${CUBEE_MPP_ARCHIVES} -Wl,--end-group pthread m dl)
endif()
# 服务与后端共处一个进程，统一管理生命周期。
# install 只声明目录，不操作板卡。
add_executable(cubee-media src/main.c src/audio_socket.c src/device_socket.c)
# 线程库依赖显式链接。
target_link_libraries(cubee-media PRIVATE cubee_media_backend pthread)
# 移除未引用代码段以控制板端体积。
target_link_options(cubee-media PRIVATE -Wl,--gc-sections)
target_compile_options(cubee-media PRIVATE -Wall -Wextra -Wpedantic)
install(TARGETS cubee-media RUNTIME DESTINATION bin)
# 真实音频静态链接 Opus，安装材料保留原版版权与专利声明链接。
if(CUBEE_MEDIA_BACKEND STREQUAL "hi3516")
    install(FILES ../licenses/opus-1.5.2-COPYING.txt DESTINATION share/licenses/opus-1.5.2)
endif()

# 真实硬件后端不在开发机执行；测试只运行主机 stub 和标准 Opus 适配。
# ARM 构建不创建主机测试入口，避免将交叉产物当作已运行。
# 主机测试链接真实标准编解码库，但不链接海思驱动。
# stub 只验证协议和清理，不生成假采集能力。
# 每项测试设置独立有限时限，线程失控会使验证失败。
# 输出目录仍由调用者明确选择。
# 此入口不连接 MQTT 或 LiveKit。
# install 与测试都不会重启设备。
include(CTest)
if(BUILD_TESTING AND CUBEE_MEDIA_BACKEND STREQUAL "stub" AND NOT CMAKE_CROSSCOMPILING)
    # 设备控制测试使用真实 Unix 字节流，空后端必须显式失败。
    # 此测试不会执行 MPP、抓图、GPIO 或外部网络操作。
    add_executable(cubee-device-wire-test tests/device_socket_test.c src/device_socket.c)
    target_include_directories(cubee-device-wire-test PRIVATE include)
    target_compile_options(cubee-device-wire-test PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(cubee-device-wire-test PRIVATE pthread)
    add_test(NAME device-wire COMMAND cubee-device-wire-test)
    set_tests_properties(device-wire PROPERTIES TIMEOUT 5)
    add_executable(cubee-audio-wire-test tests/audio_socket_test.c src/audio_socket.c src/audio_stub.c)
    target_include_directories(cubee-audio-wire-test PRIVATE include)
    target_compile_options(cubee-audio-wire-test PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(cubee-audio-wire-test PRIVATE pthread)
    add_test(NAME audio-wire COMMAND cubee-audio-wire-test)
    set_tests_properties(audio-wire PROPERTIES TIMEOUT 5)
    # 编解码回归必须显式提供固定源码构建的主机库。
    if(EXISTS "${CUBEE_OPUS_PREFIX}/lib/libopus.a")
        add_executable(cubee-audio-codec-test tests/audio_codec_test.c src/audio_codec.c)
        target_include_directories(cubee-audio-codec-test PRIVATE include ${CUBEE_OPUS_PREFIX}/include/opus)
        target_compile_options(cubee-audio-codec-test PRIVATE -Wall -Wextra -Werror)
        target_link_libraries(cubee-audio-codec-test PRIVATE ${CUBEE_OPUS_PREFIX}/lib/libopus.a m)
        add_test(NAME audio-codec COMMAND cubee-audio-codec-test)
        set_tests_properties(audio-codec PROPERTIES TIMEOUT 5)
    endif()
endif()
