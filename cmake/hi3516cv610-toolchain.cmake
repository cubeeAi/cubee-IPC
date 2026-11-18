# Linux ARM 工具来自同一个 SDK 前缀。
# 前缀须包含末尾连字符，禁止回退到系统编译器。
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CUBEE_CROSS_COMPILE "" CACHE STRING "Absolute SDK toolchain prefix, including trailing dash")
# Forward the SDK prefix into CMake compiler/ABI try_compile subprojects.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CUBEE_CROSS_COMPILE)
if(CUBEE_CROSS_COMPILE STREQUAL "")
    message(FATAL_ERROR "Set CUBEE_CROSS_COMPILE to the matching SDK toolchain prefix")
endif()
set(CMAKE_C_COMPILER "${CUBEE_CROSS_COMPILE}gcc")
set(CMAKE_AR "${CUBEE_CROSS_COMPILE}ar")
set(CMAKE_RANLIB "${CUBEE_CROSS_COMPILE}ranlib")
# 探测只生成静态库，不运行 ARM 程序。
# ABI 与 sysroot 由匹配 SDK 提供。
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
# The actual SDK supplies its ABI, sysroot and library choices.
# Do not inject speculative float-ABI flags or mix SDK library versions.
