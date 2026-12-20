# 设备证据仅依赖本地系统接口。离线启动检查不加载任何 SDK。
# 旧固件内置的 IANA 归档继续充当时区来源，构建过程不联网。
set(tz_archive "${CMAKE_CURRENT_SOURCE_DIR}/tzdata/zoneinfo.zip")
# 归档或生成器改变时同步更新表项与二进制偏移。
# 生成的头文件由单个编译单元包含，避免重复嵌入时区数据。
add_custom_command(OUTPUT zones.inc
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/generate_zones.py" "${tz_archive}" zones.inc
    DEPENDS generate_zones.py "${tz_archive}" VERBATIM)
add_library(cubee_device STATIC boot.c inventory.c time.c network.c zone.c zones.inc)
# 构建目录仅用于实现内部的只读表，调用方使用公开头文件即可。
target_include_directories(cubee_device PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(cubee_device PRIVATE cubee_fields)
# 外部只获得启动识别结果，复位证据的文件格式由实现解释。
target_include_directories(cubee_device PUBLIC include)

if(BUILD_TESTING)
    # 用临时路径替代系统启动记录，不操作看门狗。
    cubee_test(cubee-boot-test tests/boot_test.c cubee_device)
    add_test(NAME controller-boot COMMAND cubee-boot-test)
    # 附带检查 UTC 时间与回放查询时间的精度和范围。
    cubee_test(cubee-inventory-test tests/inventory_test.c cubee_device cubee_fields)
    add_test(NAME controller-inventory COMMAND cubee-inventory-test)
endif()
