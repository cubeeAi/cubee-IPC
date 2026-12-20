# 目录和 FAT 实现只通过存储接口供录像和维护线程使用。
# Linux 32 位目标也必须支持 4 GiB 以上的分区偏移。
add_library(cubee_storage STATIC)
target_include_directories(cubee_storage PUBLIC include)
target_compile_definitions(cubee_storage PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
# 卡外修复日志与独立工具复用严格 JSON 编解码。
target_link_libraries(cubee_storage PRIVATE cubee_fields)
target_sources(cubee_storage PRIVATE identity.c directory.c probe.c mount.c)
# 目录权限和分区复查由准备阶段负责，FAT 只能产生有限的元数据修改。
target_sources(cubee_storage PRIVATE prepare.c format.c fat_header.c fat_scan.c fat_repair.c)

# 独立诊断只链接实际引用的只读函数。
# 工具与正式固件共用相同的挂载表解析和卷号检查。
add_executable(cubee-storage-probe cli.c)
target_link_libraries(cubee-storage-probe PRIVATE cubee_storage cubee_json)
if(BUILD_TESTING)
    # 测试只操作临时目录和稀疏镜像，可使用 ARM 用户态模拟器。
    foreach(name storage fat)
        cubee_test(cubee-${name}-test tests/${name}_test.c cubee_storage)
        target_compile_definitions(cubee-${name}-test PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
        add_test(NAME controller-${name} COMMAND cubee-${name}-test)
    endforeach()
endif()
