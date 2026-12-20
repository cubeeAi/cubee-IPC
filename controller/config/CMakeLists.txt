# 媒体参数只包含标准类型，媒体实现无需链接录像和文件解析器。
add_library(cubee_parameters INTERFACE)
target_include_directories(cubee_parameters INTERFACE include)

# 本地配置解析与设备连接分离，离线验证不会初始化网络栈。
add_library(cubee_config STATIC config.c)
# 公开头文件内嵌录像与存储选项，调用者需要同时看到它们的类型。
# JSON 解析细节仅在实现内使用。
target_link_libraries(cubee_config PUBLIC cubee_parameters cubee_recording cubee_storage PRIVATE cubee_fields)

if(BUILD_TESTING)
    # 使用同一 CLI，交叉编译时经项目指定的 ARM 用户态模拟器运行。
    # 可选的旧程序对照只供迁移期手工运行，常规回归不依赖旧产物。
    add_test(NAME controller-config COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/config_cases.py
             ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:cubee-ipc-c>)
endif()
