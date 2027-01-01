# 上游工程仍有旧版 CMake 兼容声明；设置策略下限以支持 CMake 4。
# 每个依赖使用自己的 binary 目录，不写入下载的源码树。
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
# 只有上游实现需要 GNU 扩展。
# 离开依赖配置前恢复自有代码的严格模式。
set(CMAKE_C_EXTENSIONS ON)
set(BUILD_SHARED_LIBS OFF)
# 静态库按函数和数据段裁剪，避免把不使用的通用 SDK 工具链接进诊断程序。
add_compile_options(-ffunction-sections -fdata-sections)
add_link_options(-Wl,--gc-sections)

# 只使用官方 SDK 的 C 协议描述和匹配的 nanopb，不链接 ESP-IDF。
# 编码端和解码端共享相同的字段尺寸及内存管理约定。
set(LK "${DEPS}/livekit-esp32-0.3.13/components")
set(PB "${LK}/third_party/nanopb")
set(PROTO "${LK}/livekit/protocol")
# 仅编译 RTC、模型及其引用的描述表。
# 运行时不依赖 protoc 或在线生成服务。
add_library(cubee_livekit_protocol STATIC
    ${PB}/src/pb_common.c ${PB}/src/pb_encode.c ${PB}/src/pb_decode.c
    ${PROTO}/timestamp.pb.c ${PROTO}/livekit_metrics.pb.c
    ${PROTO}/livekit_models.pb.c ${PROTO}/livekit_rtc.pb.c)
target_include_directories(cubee_livekit_protocol PUBLIC ${PB}/include ${PROTO})
# 官方绑定将部分字段定义成动态指针。
# 解码方需要配套的释放能力及 UTF-8 检查。
target_compile_definitions(cubee_livekit_protocol PUBLIC PB_ENABLE_MALLOC=1 PB_BUFFER_ONLY=1 PB_VALIDATE_UTF8=1)

# 设备配置与平台报文共用解析库，只使用严格 JSON 语法。
# 单独编译源文件，避免引入上游的性能测试、文档和其他语言目标。
add_library(cubee_json STATIC ${DEPS}/yyjson-0.12.0/src/yyjson.c)
target_include_directories(cubee_json SYSTEM PUBLIC ${DEPS}/yyjson-0.12.0/src)
target_compile_definitions(cubee_json PUBLIC YYJSON_DISABLE_NON_STANDARD=1)

# WebRTC 仅编译传输部分，排除厂商信令、凭据、上传和示例服务。
# 保留 SCTP 数据通道和 RTCP 反馈；DTLS 使用与 WebRTC 一致的头文件配置。
# ARM musl 的 size_t 为 unsigned int。上游回调的 unsigned long 与其函数类型不兼容。
# 在隔离副本上应用固定补丁，保留原始仓库和所有版权声明。
find_package(Git REQUIRED)
# 每个目标架构使用独立副本。
# 并发配置不会修改另一个构建树。
set(WEB "${CMAKE_CURRENT_BINARY_DIR}/webrtc")
set(size_patch "${CMAKE_CURRENT_SOURCE_DIR}/patches/webrtc-size-t.patch")
# SFU 重新订阅后可更换接收 SSRC。每个架构使用相同的接收与缓冲状态修复。
set(receiver_patch "${CMAKE_CURRENT_SOURCE_DIR}/patches/webrtc-receiver.patch")
# 可靠与有损通道分别配置，直到对端确认 DCEP 后才交付可靠通道。
set(channel_patch "${CMAKE_CURRENT_SOURCE_DIR}/patches/webrtc-data-channel.patch")
# 提名必须等待本轮响应。首次选路失败无旧发送对，先到的入站检查不能跳过 TURN 登记。
set(ice_patch "${CMAKE_CURRENT_SOURCE_DIR}/patches/webrtc-initial-ice.patch")
# 补丁发生改变时重新配置，避免旧副本继续参与链接。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${size_patch}" "${receiver_patch}" "${channel_patch}" "${ice_patch}")
file(COPY "${DEPS}/webrtc-c-1.20.2/src" DESTINATION "${WEB}")
# git apply 只检查源码上下文。
# 此处不能读取或者修改外部项目的索引。
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index --unidiff-zero "${size_patch}"
    WORKING_DIRECTORY "${WEB}" RESULT_VARIABLE rc)
# 上游签名变化应停止构建并重新核实。
# 禁止忽略补丁错误使用不兼容的回调。
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "Unable to apply pinned ARM WebRTC callback patch")
endif()
# 补丁仅修改构建副本，保持原始依赖仓和版本标签不变。
# 必须核对上下文，SDK 变动后不能静默跳过重新绑定步骤。
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index "${receiver_patch}"
    WORKING_DIRECTORY "${WEB}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "Unable to apply pinned WebRTC receiver patch")
endif()
# 复用已修正的 ARM 回调签名，补丁只应用到隔离副本。
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index "${channel_patch}"
    WORKING_DIRECTORY "${WEB}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "Unable to apply pinned WebRTC data channel patch")
endif()
# 与其它传输补丁一样，只处理固定版本的构建副本。
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index "${ice_patch}"
    WORKING_DIRECTORY "${WEB}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "Unable to apply pinned ICE nomination and restart patch")
endif()
set(PIC "${DEPS}/kvs-pic-1.3.2/src")
# 子工程只构建库。
# 自有测试由顶层 BUILD_TESTING 独立控制。
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
# mbedTLS 用户配置也影响公开结构体的布局。
# 所有消费者必须看到同一份定义。
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_LIST_DIR}/cubee_tls.h" CACHE FILEPATH "" FORCE)
add_subdirectory(${DEPS}/mbedtls-3.6.6 mbedtls EXCLUDE_FROM_ALL)
set(TEST_APPS OFF CACHE BOOL "" FORCE)
# 此版 libsrtp 在子目录也读取顶层版本，局部提供其自身声明的版本。
function(cubee_add_srtp)
    set(CMAKE_PROJECT_VERSION 2.4.0)
    add_subdirectory(${DEPS}/libsrtp-2 srtp EXCLUDE_FROM_ALL)
endfunction()
cubee_add_srtp()
# 保留第三方自身告警，避免编译器版本差异导致无关示例构建失败。
set(sctp_werror OFF CACHE BOOL "" FORCE)
set(sctp_build_programs OFF CACHE BOOL "" FORCE)
add_subdirectory(${DEPS}/usrsctp usrsctp EXCLUDE_FROM_ALL)

# 来源与上游 kvsWebrtcClient、kvspicUtils、kvspicState 的源文件集合对齐。
# PIC 只取通用状态机和容器，producer 只提供依赖的类型定义。
# PIC 公共头分散在各个功能目录中。
# 只编译本地基础容器和状态机实现。
file(GLOB PIC_HEADERS "${PIC}/*/include")
file(GLOB PEER_SRC "${PIC}/utils/src/*.c" "${PIC}/state/src/*.c"
    "${WEB}/src/source/Crypto/*.c" "${WEB}/src/source/Ice/*.c"
    "${WEB}/src/source/PeerConnection/*.c" "${WEB}/src/source/Rtcp/*.c"
    "${WEB}/src/source/Rtp/*.c" "${WEB}/src/source/Rtp/Codecs/*.c"
    "${WEB}/src/source/Sdp/*.c" "${WEB}/src/source/Srtp/*.c"
    "${WEB}/src/source/Stun/*.c" "${WEB}/src/source/Metrics/*.c")
# 仅保留 mbedTLS 后端。
# 链接两个 TLS 后端会产生重复实现并扩大依赖。
list(FILTER PEER_SRC EXCLUDE REGEX "_openssl[.]c$")
add_library(cubee_peer STATIC ${PEER_SRC} ${WEB}/src/source/Sctp/Sctp.c)
# SRTP 源码目录和安装目录的头文件层级不同，按安装布局复制公开头。
configure_file(${DEPS}/libsrtp-2/include/srtp.h srtp2/srtp.h COPYONLY)
target_include_directories(cubee_peer PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
# 公共 SDK 头按系统依赖处理。
# 自有实现的严格诊断不受影响。
target_include_directories(cubee_peer SYSTEM PUBLIC ${PIC_HEADERS}
    ${DEPS}/kvs-producer-1.6.4/src/include ${WEB}/src/include)
# 指向部署提供的信任根，缺失时由 TLS 层拒绝连接。
set(CUBEE_CA_BUNDLE "/etc/ssl/certs/ca-certificates.crt" CACHE STRING "Device CA bundle path")
target_compile_definitions(cubee_peer PRIVATE KVS_CA_CERT_PATH="${CUBEE_CA_BUNDLE}")
# 数据通道与加密后端宏会改变公开声明。
# 链接方必须继承对应特性开关。
target_compile_definitions(cubee_peer PUBLIC ENABLE_DATA_CHANNEL KVS_USE_MBEDTLS
    PRIVATE _GNU_SOURCE HAVE_IFADDRS_H=1 HAVE_POLL_H=1 HAVE_SOCKETPAIR=1
    SDK_VERSION="daa6be1e" VERSION_STRING="1.20.2" LWS_WITH_MBEDTLS)
# ARM 的回调 ABI 由编译器检查，不能用强制函数指针转换掩盖。
target_compile_options(cubee_peer PRIVATE -Werror=incompatible-pointer-types)
target_link_libraries(cubee_peer PRIVATE mbedtls srtp2 usrsctp pthread m)
# 信令只需要 WSS。使用同一份 mbedTLS，交叉编译时不探测主机第三方库。
# 函数隔离 curl 的测试、示例与协议开关，保留本项目的 BUILD_TESTING。
function(cubee_add_wss)
    # 避免上游示例和主机程序出现在固件构建中。
    set(BUILD_TESTING OFF)
    set(BUILD_STATIC_LIBS ON)
    set(CURL_USE_MBEDTLS ON)
    # 禁止生成面向开发机系统路径的安装目标。
    # 工程只消费内部静态库。
    set(CURL_DISABLE_INSTALL ON)
    # 直接绑定已构建的 TLS 目标。
    # FindMbedTLS 无须到主机目录查找其他版本。
    set(MBEDTLS_INCLUDE_DIR "${DEPS}/mbedtls-3.6.6/include")
    set(MBEDTLS_LIBRARY mbedtls)
    set(MBEDX509_LIBRARY mbedx509)
    set(MBEDCRYPTO_LIBRARY mbedcrypto)
    # 上游通过删除缓存变量表示不搜索证书目录。普通变量会在重新配置时
    # 遮蔽缓存，让字符串 none 进入生成头，导致 mbedTLS 尝试读取同名目录。
    # 清除上次自动发现的目录标记，明确使用镜像的 CA 文件。
    unset(CURL_CA_PATH_SET CACHE)
    set(CURL_CA_BUNDLE "${CUBEE_CA_BUNDLE}" CACHE STRING "" FORCE)
    set(CURL_CA_PATH none CACHE STRING "" FORCE)
    # curl 的三态开关读取缓存；禁止主机压缩库进入交叉链接。
    foreach(lib CURL_ZLIB CURL_BROTLI CURL_ZSTD)
        set(${lib} OFF CACHE STRING "" FORCE)
    endforeach()
    # 禁止自动选用 OpenSSL 或系统 HTTP 扩展库。
    # 只使用经过同一工具链编译的依赖。
    foreach(flag BUILD_CURL_EXE BUILD_EXAMPLES BUILD_LIBCURL_DOCS ENABLE_CURL_MANUAL
            CURL_USE_PKGCONFIG CURL_USE_CMAKECONFIG CURL_USE_OPENSSL CURL_ENABLE_EXPORT_TARGET
            CURL_USE_LIBPSL CURL_USE_LIBSSH2 USE_NGHTTP2 USE_LIBIDN2)
        set(${flag} OFF)
    endforeach()
    # 媒体信令只使用 HTTP 升级后的 WebSocket。
    # 禁用不参与该路径的文件及代理协议。
    foreach(proto DICT FILE FTP GOPHER IMAP IPFS LDAP LDAPS MQTT POP3 PROXY RTSP SMB
            SMTP TELNET TFTP ALTSVC HSTS COOKIES NTLM NEGOTIATE)
        set(CURL_DISABLE_${proto} ON)
    endforeach()
    add_subdirectory(${DEPS}/curl-8.24.0 curl EXCLUDE_FROM_ALL)
endfunction()
cubee_add_wss()
# CMake 子工程可能使用自己的编译模式。
# 后续自有源码恢复严格 C11。
set(CMAKE_C_EXTENSIONS OFF)

# 在构建目录集中保留实际组件的许可和 NOTICE，不修改上游仓库。
# 每个组件使用独立目录，避免不同组件的同名许可证互相覆盖。
# 生成目录随对应架构的产物交付，不能把静态链接理解为不需要保留声明。
foreach(notice
        livekit-esp32-0.3.13/LICENSE.txt
        livekit-esp32-0.3.13/components/livekit/LICENSE.txt
        livekit-esp32-0.3.13/components/third_party/nanopb/LICENSE.txt
        webrtc-c-1.20.2/LICENSE webrtc-c-1.20.2/NOTICE
        kvs-pic-1.3.2/LICENSE kvs-pic-1.3.2/NOTICE
        kvs-producer-1.6.4/LICENSE kvs-producer-1.6.4/NOTICE
        mbedtls-3.6.6/LICENSE mbedtls-3.6.6/framework/LICENSE
        mbedtls-3.6.6/3rdparty/everest/README.md mbedtls-3.6.6/3rdparty/p256-m/README.md
        libsrtp-2/LICENSE usrsctp/LICENSE.md curl-8.24.0/COPYING yyjson-0.12.0/LICENSE)
    configure_file("${DEPS}/${notice}" "licenses/${notice}" COPYONLY)
endforeach()
# jsmn 的 MIT 声明位于源码头部，按原文保留至首个注释结束符。
# 缺少该声明时停止生成，避免产物没有相应来源说明。
file(READ "${DEPS}/webrtc-c-1.20.2/src/source/PeerConnection/jsmn.h" jsmn)
string(FIND "${jsmn}" "*/" notice_end)
if(notice_end LESS 1)
    message(FATAL_ERROR "Missing jsmn notice")
endif()
math(EXPR notice_end "${notice_end} + 2")
string(SUBSTRING "${jsmn}" 0 ${notice_end} jsmn_notice)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/licenses/webrtc-c-1.20.2/jsmn-LICENSE" "${jsmn_notice}\n")
