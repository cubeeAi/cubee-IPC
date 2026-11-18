# 独立诊断构建，不修改正在挂测的主控或媒体程序。
# 头文件和静态库必须来自与板端 B051 驱动配套的 SDK。
cmake_minimum_required(VERSION 3.16)
project(cubee_audio_probe LANGUAGES C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
# 由调用者显式选择 SDK，不在开发机搜索并猜测兼容版本。
set(CUBEE_MPP_ROOT "" CACHE PATH "Matched SDK smp/a7_linux/source")
if(NOT EXISTS "${CUBEE_MPP_ROOT}/out/include/ss_mpi_audio.h")
    message(FATAL_ERROR "Set CUBEE_MPP_ROOT to the matching SDK")
endif()
# 只链接音频与系统接口，不带传感器或视频样例的重置代码。
add_executable(cubee-audio-probe main.c)
target_include_directories(cubee-audio-probe PRIVATE "${CUBEE_MPP_ROOT}/out/include")
target_compile_options(cubee-audio-probe PRIVATE -Wall -Wextra -Werror -ffunction-sections -fdata-sections)
# 显式使用 .a 防止运行时误加载板卡上其他版本的用户库。
set(CUBEE_LIBRARIES)
# SDK 音频入口内部引用 voice/VQE 适配器，链接不代表启用算法。
foreach(name ss_mpi_audio voice_engine upvqe dnvqe ss_mpi ss_mpi_sysbind ss_mpi_sysmem securec)
    list(APPEND CUBEE_LIBRARIES "${CUBEE_MPP_ROOT}/out/lib/lib${name}.a")
endforeach()
target_link_libraries(cubee-audio-probe PRIVATE -Wl,--start-group ${CUBEE_LIBRARIES} -Wl,--end-group pthread m dl)
# 移除未引用节；安装/运行由独立的实际板卡步骤执行。
target_link_options(cubee-audio-probe PRIVATE -Wl,--gc-sections)
