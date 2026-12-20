# C 主控。第三方裁剪、模块实现和集成测试分别配置。
# CTest 入口需要 --test-dir，开发机和交叉工具链分别使用独立生成目录。
cmake_minimum_required(VERSION 3.20)
project(cubee_controller LANGUAGES C)
# 所有自有模块共用 C11，禁止无意引入主机默认的编译器扩展。
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
# 第三方示例和测试在各自子工程关闭。
# 这里的开关只控制本项目自有测试。
include(CTest)

# 固定依赖由 prepare-controller 校验，配置过程不自动联网。
set(DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party")
include(cmake/dependencies.cmake)

# 只对项目自有目标启用严格诊断。SDK 头和内部宏都不作为全局搜索路径。
# 可执行文件仍放在各架构构建根目录，保持命令行工具与测试入口兼容。
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
add_compile_options(-Wall -Wextra -Werror -Wpedantic)

# 测试断言中含有实际协议操作，尺寸优化构建也不能移除。
# 测试在所属模块注册，只链接被测模块和必要的测试依赖。
function(cubee_test name source)
    # 可执行目标名仍由各模块显式给出，便于单独构建和调试。
    add_executable(${name} ${source})
    target_compile_options(${name} PRIVATE -UNDEBUG)
    target_link_libraries(${name} PRIVATE ${ARGN})
endfunction()

# 从底层契约向上组装。消息、帧和板端信息之间没有相互依赖。
# 分目录源文件由所属模块显式登记，公共头文件通过目标依赖传播。
add_subdirectory(protocol)
add_subdirectory(device)
add_subdirectory(config)
add_subdirectory(storage)
add_subdirectory(media)
add_subdirectory(recording)
# MQTT 及 RTC 是平行的传输入口。控制日志不使用任何传输 SDK。
# 网络传输与平台接单独立编译，避免 MQTT 库反向依赖硬件。
add_subdirectory(mqtt)
add_subdirectory(control)
add_subdirectory(properties)
add_subdirectory(rtc)
add_subdirectory(audio)
add_subdirectory(playback)
add_subdirectory(export)
# 观看业务组合控制日志、输入流及房间，应用入口按需选取模块。
# 应用层位于依赖栈上方，组装真实运行时及其诊断入口。
add_subdirectory(live)
add_subdirectory(reports)
add_subdirectory(app)
# 关闭测试时，不创建测试专用媒体源或 SFU 客户端。
if(BUILD_TESTING)
    add_subdirectory(tests/integration)
endif()
