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
    set(BACKEND_SOURCE src/backend_hi3516.c src/detection_hi3516.c src/detection_cpu.c src/device_hi3516.c src/device_osd.c src/audio_capture.c src/audio_device.c src/audio_playback.c src/audio_codec.c
        ${CUBEE_MPP_ROOT}/mpp/sample/common/sample_comm_vi.c
        ${CUBEE_MPP_ROOT}/mpp/sample/common/sample_comm_isp.c
        ${CUBEE_MPP_ROOT}/mpp/sample/common/sample_comm_sys.c)
else()
    message(FATAL_ERROR "Unknown CUBEE_MEDIA_BACKEND")
endif()
# SVG 在开发机构建时离线转换，ARM 不需要 Python、SVG 或字体库。
# 生成文件只放构建目录；输入、脚本、版本与字体摘要都受源码约束。
# 主机测试同样消费真实派生位图，不能以空白 logo 代替实际转换。
include(CTest)
if(CUBEE_MEDIA_BACKEND STREQUAL "hi3516" OR (BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING))
    find_package(Python3 3 REQUIRED COMPONENTS Interpreter)
    set(CUBEE_OSD_HEADER "${CMAKE_CURRENT_BINARY_DIR}/osd/cubee_osd_assets.h")
    add_custom_command(OUTPUT "${CUBEE_OSD_HEADER}"
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate-osd-assets.py"
            --svg "${CMAKE_CURRENT_SOURCE_DIR}/../assets/osd/CubeeIPC_OSD_Editable_v2.svg"
            --output "${CUBEE_OSD_HEADER}"
        DEPENDS ../scripts/generate-osd-assets.py ../assets/osd/CubeeIPC_OSD_Editable_v2.svg
        VERBATIM)
    # 生成目标是显式依赖，避免并行编译在头文件写完前读取它。
    # 不把生成数组复制回源码目录，也不要求目标设备具备渲染环境。
    add_custom_target(cubee-osd-assets DEPENDS "${CUBEE_OSD_HEADER}")
endif()
# 日常 ARM 构建通常未指定配置。只给逐帧 CPU 算法启用优化，保留显式配置和用户的 -O 选择。
# 固定点颜色和浮点分数的边界均参与协议结果，不能启用 fast-math。
if(CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang)$" AND NOT CMAKE_C_FLAGS MATCHES "(^|[ \t])-O")
    set_source_files_properties(src/detection_cpu.c PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:>:-O3>")
endif()
# 后端静态库由同一个媒体服务独占。
# 函数与数据分节供最终链接移除未用代码。
add_library(cubee_media_backend STATIC ${BACKEND_SOURCE} src/zones.c)
target_include_directories(cubee_media_backend PUBLIC include)
target_compile_options(cubee_media_backend PRIVATE -Wall -Wextra -Wpedantic -ffunction-sections -fdata-sections)
if(CUBEE_MEDIA_BACKEND STREQUAL "hi3516")
    # 真实后端和主机测试读取同一派生素材，SDK 头文件仍使用真实目录。
    # 仅给消费 OSD 的目标增加生成目录，不污染第三方或全局 include 路径。
    add_dependencies(cubee_media_backend cubee-osd-assets)
    target_include_directories(cubee_media_backend PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/osd")
    target_include_directories(cubee_media_backend PRIVATE ${CUBEE_MPP_ROOT}/out/include ${CUBEE_MPP_ROOT}/mpp/sample/common)
    # SDK 用编译开关为同一个 SC4336P 驱动注册 1080p 和 1440p 采集模式。
    target_compile_definitions(cubee_media_backend PRIVATE _GNU_SOURCE SENSOR0_TYPE=SC4336P_MIPI_2M_30FPS_10BIT SENSOR1_TYPE=SC4336P_MIPI_2M_30FPS_10BIT SC4336P_MIPI_2M_30FPS_10BIT_SELECT=1 SC4336P_MIPI_4M_30FPS_10BIT_SELECT=1)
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
    # TalkVQE 通过注册表获取 AEC 实现，不能仅链接语音引擎。
    # 使用本板 SDK 的静态模块，避免目标机额外加载不同版本的动态库。
    set(CUBEE_MPP_LIBS svp_acl protobuf-c aac_enc aac_comm ss_mpi_audio voice_engine upvqe dnvqe vqe_aec ss_mpi ss_mpi_sysbind ss_mpi_sysmem ss_mpi_ae ss_mpi_isp ot_mpi_isp ss_mpi_awb dehaze extend_stats drc ldci bnr calcflicker ir_auto acs sns_sc4336p securec)
    set(CUBEE_MPP_ARCHIVES)
    foreach(name IN LISTS CUBEE_MPP_LIBS)
        list(APPEND CUBEE_MPP_ARCHIVES ${CUBEE_MPP_ROOT}/out/lib/lib${name}.a)
    endforeach()
    target_link_libraries(cubee_media_backend PUBLIC -Wl,--start-group ${CUBEE_MPP_ARCHIVES} -Wl,--end-group pthread m dl)
endif()
# 服务与后端共处一个进程，统一管理生命周期。
# install 只声明目录，不操作板卡。
add_executable(cubee-media src/main.c src/audio_socket.c src/device_socket.c)
if(CUBEE_MEDIA_BACKEND STREQUAL "hi3516")
    target_sources(cubee-media PRIVATE src/playback_audio.c)
    set(CUBEE_PLAYBACK_AAC_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/../build/playback-aac/armv7/install" CACHE PATH "Pinned FFmpeg AAC decoder prefix")
    if(NOT EXISTS "${CUBEE_PLAYBACK_AAC_PREFIX}/lib/libavcodec.a")
        message(FATAL_ERROR "Run bash scripts/build-playback-aac.sh armv7 before building cubee-media")
    endif()
    target_include_directories(cubee-media PRIVATE ${CUBEE_PLAYBACK_AAC_PREFIX}/include)
    target_link_libraries(cubee-media PRIVATE ${CUBEE_PLAYBACK_AAC_PREFIX}/lib/libavcodec.a ${CUBEE_PLAYBACK_AAC_PREFIX}/lib/libavutil.a m)
    # SDK 的 AEC 汇编缺少 GNU-stack 标记，保持媒体进程的栈不可执行。
    # 只在真实板端的最终链接阶段设置，主机桩无需依赖厂商汇编。
    target_link_options(cubee-media PRIVATE -Wl,-z,noexecstack)
    target_compile_definitions(cubee-media PRIVATE CUBEE_PLAYBACK_AUDIO=1)
endif()
# 线程库依赖显式链接。
target_link_libraries(cubee-media PRIVATE cubee_media_backend pthread)
# 移除未引用代码段以控制板端体积。
target_link_options(cubee-media PRIVATE -Wl,--gc-sections)
target_compile_options(cubee-media PRIVATE -Wall -Wextra -Wpedantic)
install(TARGETS cubee-media RUNTIME DESTINATION bin)
# 真实音频静态链接 Opus，安装材料保留原版版权与专利声明链接。
if(CUBEE_MEDIA_BACKEND STREQUAL "hi3516")
    install(FILES ../licenses/ffmpeg-6.1.2-LGPL-2.1.txt DESTINATION share/licenses/ffmpeg-6.1.2)
    install(FILES ../licenses/opus-1.5.2-COPYING.txt DESTINATION share/licenses/opus-1.5.2)
    # 固件包含字体派生字模，随安装保留原版字体声明；不安装字体二进制。
    install(FILES ../licenses/dejavu-fonts-copyright.txt DESTINATION share/licenses/dejavu-fonts)
endif()

# 真实硬件后端不在开发机执行；测试只运行主机 stub 和标准 Opus 适配。
# ARM 构建不创建主机测试入口，避免将交叉产物当作已运行。
# 主机测试链接真实标准编解码库，但不链接海思驱动。
# stub 只验证协议和清理，不生成假采集能力。
# 每项测试设置独立有限时限，线程失控会使验证失败。
# 输出目录仍由调用者明确选择。
# 此入口不连接 MQTT 或 LiveKit。
# install 与测试都不会重启设备。
if(BUILD_TESTING AND CUBEE_MEDIA_BACKEND STREQUAL "stub" AND NOT CMAKE_CROSSCOMPILING)
    # 与海思后端共用实际 PCM 拼块器，覆盖硬件抖动、序号中断和累计漂移。
    add_executable(cubee-audio-capture-test tests/audio_capture_test.c src/audio_capture.c)
    target_include_directories(cubee-audio-capture-test PRIVATE include src)
    target_compile_options(cubee-audio-capture-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME audio-capture COMMAND cubee-audio-capture-test)
    set_tests_properties(audio-capture PROPERTIES TIMEOUT 5)
    # 使用生产 CPU 核核对像素、类别竞争和候选上限，合成输入无需摄像头或 NPU。
    add_executable(cubee-detection-cpu-test tests/detection_cpu_test.c src/detection_cpu.c src/zones.c)
    target_include_directories(cubee-detection-cpu-test PRIVATE src include)
    target_compile_options(cubee-detection-cpu-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(cubee-detection-cpu-test PRIVATE m)
    add_test(NAME detection-cpu COMMAND cubee-detection-cpu-test)
    set_tests_properties(detection-cpu PROPERTIES TIMEOUT 5)
    # 用窄 SDK 替身验证真实 Region 执行器的模式、布局和失败清理。
    # 替身仅捕获 MPI 调用，ARM 构建仍使用完整配套 SDK 头文件。
    add_executable(cubee-osd-test tests/osd_test.c src/device_osd.c)
    add_dependencies(cubee-osd-test cubee-osd-assets)
    target_include_directories(cubee-osd-test PRIVATE include src tests/osd-sdk "${CMAKE_CURRENT_BINARY_DIR}/osd")
    # 测试断言包含实际调用，Release 也不能因 NDEBUG 而跳过回归。
    target_compile_options(cubee-osd-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    # 故障注入没有线程或硬件，五秒总期限仍可发现意外无限循环。
    # 其他 CTest 保留原执行入口，OSD 验证不会替代音频/协议回归。
    add_test(NAME osd COMMAND cubee-osd-test)
    set_tests_properties(osd PROPERTIES TIMEOUT 5)
    # 设备控制测试使用真实 Unix 字节流，空后端必须显式失败。
    # 此测试不会执行 MPP、抓图、GPIO 或外部网络操作。
    add_executable(cubee-device-wire-test tests/device_socket_test.c src/device_socket.c src/zones.c)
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
        # 用固定版本的公开 LBRR 检查接口验证直播编码确实产生冗余。
        add_executable(cubee-audio-codec-test tests/audio_codec_test.c src/audio_codec.c)
        target_include_directories(cubee-audio-codec-test PRIVATE include ${CUBEE_OPUS_PREFIX}/include/opus)
        target_compile_options(cubee-audio-codec-test PRIVATE -Wall -Wextra -Werror)
        target_link_libraries(cubee-audio-codec-test PRIVATE ${CUBEE_OPUS_PREFIX}/lib/libopus.a m)
        add_test(NAME audio-codec COMMAND cubee-audio-codec-test)
        set_tests_properties(audio-codec PROPERTIES TIMEOUT 5)
    endif()
endif()

# 仅在显式选择的板端测试构建中编译合成输入工具，安装目标仍只有 cubee-media。
option(CUBEE_BUILD_DETECTION_FIXTURE "Build standalone B051 synthetic inference validation" OFF)
if(CUBEE_BUILD_DETECTION_FIXTURE AND CUBEE_MEDIA_BACKEND STREQUAL "hi3516")
    add_executable(cubee-detection-fixture tests/detection_om_fixture.c)
    target_include_directories(cubee-detection-fixture PRIVATE ${CUBEE_MPP_ROOT}/out/include)
    target_link_libraries(cubee-detection-fixture PRIVATE cubee_media_backend)
endif()
